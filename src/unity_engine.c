/*             .__  __
 * __ __  ____ |__|/  |_ ___.__. _____________   ____   ____  ____   _____ ______
 *|  |  \/    \|  \   __<   |  | \____ \_  __ \_/ __ \_/ ___\/  _ \ /     \\____ \
 *|  |  /   |  \  ||  |  \___  | |  |_> >  | \/\  ___/\  \__(  <_> )  Y Y  \  |_> >
 *|____/|___|  /__||__|  / ____| |   __/|__|    \___  >\___  >____/|__|_|  /   __/
 *           \/          \/      |__|               \/     \/            \/|__| v 2.1 */
//

#ifndef _WIN32
#include "win32_posix_shim.h"
#endif

#define _FILE_OFFSET_BITS 64
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <inttypes.h>
#ifdef _WIN32
#include <io.h>
#endif
#include <fcntl.h>

#include "lz4/lz4.h"
#include "lz4/lz4hc.h"

#define MAGIC_PRE  0x50524546
#define MAGIC_PRES 0x50524553
#define SCHUNK_GAP    1
#define SCHUNK_BUNDLE 2
#define SCHUNK_END    3
static uint8_t g_unity_sig[8] = { 'U','n','i','t','y','F','S', 0 };
static size_t  g_unity_sig_len = 7;
static int     g_unity_sig_custom = 0;

static int parse_custom_sig(const char* arg) {
    if (!arg || !arg[0]) return 0;
    memset(g_unity_sig, 0, sizeof(g_unity_sig));
    if (strncmp(arg, "hex:", 4) == 0) {
        const char* h = arg + 4;
        size_t hlen = strlen(h);
        if (hlen < 2 || hlen > 16 || (hlen & 1)) return 0;
        size_t n = hlen / 2;
        for (size_t i = 0; i < n; i++) {
            unsigned int v = 0;
            if (sscanf(h + i * 2, "%2x", &v) != 1) return 0;
            g_unity_sig[i] = (uint8_t)v;
        }
        g_unity_sig_len = n;
    } else {
        size_t n = strlen(arg);
        if (n > 7) n = 7;
        memcpy(g_unity_sig, arg, n);
        g_unity_sig_len = n;
    }
    g_unity_sig_custom = 1;
    return 1;
}
#define MAX_BUNDLES 131072
#define MAX_BLOCKS  4000000

#define HINT_NONE     0
#define HINT_LZ4_DEF  1
#define HINT_LZ4_HC   2
#define HINT_LZ4_FAST 3
#define HINT_LZ4_DIFF 4

#define RING_CAP     (32u << 20)
#define RING_BATCH   (8u << 20)

#ifndef LZ4_COMPRESSBOUND
#define LZ4_COMPRESSBOUND(isize) ((unsigned)(isize) > 0x7E000000 ? 0 : (isize) + ((isize)/255) + 16)
#endif

typedef struct {
    uint32_t usz, csz;
    uint16_t flags;
    uint8_t  hint, hint_val;
    uint32_t bundle_idx; 
    uint64_t write_pos, out_pos;
    uint64_t diff_pos;
} BlockHint;

typedef struct { const uint8_t *orig_c; uint64_t file_off; } BlockData; 

typedef struct {
    uint64_t original_offset, original_size; 
    uint32_t meta_c_size, meta_u_size, meta_offset, payload_offset, block_count, hint_idx, header_version;
    volatile long learned_hc_level; 
} BundleMeta;

typedef struct { 
    uint32_t magic, bundle_count, total_blocks, orig_crc32; 
    uint64_t container_size; 
    uint64_t diff_table_offset;
} PreHeader;

static uint32_t g_crc32_tab[256];
static void crc32_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
        g_crc32_tab[i] = c;
    }
}
static inline uint32_t crc32_update(uint32_t crc, const uint8_t* data, size_t len) {
    uint32_t c = crc ^ 0xFFFFFFFFU;
    for (size_t i = 0; i < len; i++) c = g_crc32_tab[(c ^ data[i]) & 0xFFU] ^ (c >> 8);
    return c ^ 0xFFFFFFFFU;
}

typedef struct { 
    uint8_t* mem;
    uint8_t* diff_mem;
    uint64_t hash64;
    uint32_t size;
    uint32_t csz;
    int32_t dedup_ref;
    uint32_t ref_count;
    volatile long ready;
} BlockBuffer;

typedef struct {
    uint64_t write_pos;
    uint32_t first_idx;
} RecDedupSlot;

typedef struct {
    uint64_t hash64;
    uint32_t usz;
    uint32_t ref_idx;
} DedupSlot;

static inline uint64_t fnv1a_64(const uint8_t* data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211ULL;
    }
    return h ? h : 1;
}

typedef struct {
    HANDLE   hFile;
    uint8_t* buf;
    size_t   cap;
    size_t   used;
    uint64_t buf_start;
    uint64_t file_pos;
    int      io_error;
} RingWriter;

static int is_ssd_mode = 0;

static BOOL RingWriter_Flush(RingWriter* rw) {
    if (rw->used == 0) return TRUE;
    if (rw->file_pos != rw->buf_start) {
        LARGE_INTEGER off; off.QuadPart = (LONGLONG)rw->buf_start;
        if (!SetFilePointerEx(rw->hFile, off, NULL, FILE_BEGIN)) { rw->io_error = 1; return FALSE; }
        rw->file_pos = rw->buf_start;
    }
    const uint8_t* p = rw->buf;
    size_t rem = rw->used;
    while (rem > 0) {
        DWORD chunk = (DWORD)(rem > (16u << 20) ? (16u << 20) : rem);
        DWORD written = 0;
        if (!WriteFile(rw->hFile, p, chunk, &written, NULL) || written == 0) { rw->io_error = 1; return FALSE; }
        p += written;
        rem -= written;
        rw->file_pos += written;
    }
    rw->buf_start += rw->used;
    rw->used = 0;
    return TRUE;
}

static BOOL RingWriter_Init(RingWriter* rw, HANDLE hFile, size_t cap) {
    (void)cap;
    memset(rw, 0, sizeof(*rw));
    rw->hFile = hFile;
    rw->cap = RING_BATCH;
    rw->buf = (uint8_t*)malloc(rw->cap);
    return rw->buf != NULL;
}



static BOOL RingWriter_Write(RingWriter* rw, uint64_t pos, const uint8_t* data, uint64_t len) {
    if (rw->io_error) return FALSE;
    if (len == 0) return TRUE;
    if (rw->used > 0 && rw->buf_start + rw->used != pos) {
        if (!RingWriter_Flush(rw)) return FALSE;
    }
    if (rw->used == 0) rw->buf_start = pos;
    while (len > 0) {
        if (rw->used == 0 && len >= rw->cap) {
            if (rw->file_pos != pos) {
                LARGE_INTEGER off; off.QuadPart = (LONGLONG)pos;
                if (!SetFilePointerEx(rw->hFile, off, NULL, FILE_BEGIN)) { rw->io_error = 1; return FALSE; }
                rw->file_pos = pos;
            }
            DWORD chunk = (DWORD)(len > (16u << 20) ? (16u << 20) : len);
            DWORD written = 0;
            if (!WriteFile(rw->hFile, data, chunk, &written, NULL) || written == 0) { rw->io_error = 1; return FALSE; }
            data += written; pos += written; len -= written;
            rw->file_pos += written;
            rw->buf_start = pos;
            continue;
        }
        size_t space = rw->cap - rw->used;
        size_t take = (size_t)(len < space ? len : space);
        memcpy(rw->buf + rw->used, data, take);
        rw->used += take;
        data += take; pos += take; len -= take;
        if (rw->used == rw->cap) {
            if (!RingWriter_Flush(rw)) return FALSE;
        }
    }
    return TRUE;
}

static BOOL RingWriter_Close(RingWriter* rw) {
    BOOL ok = RingWriter_Flush(rw) && (rw->io_error == 0);
    if (rw->buf) { free(rw->buf); rw->buf = NULL; }
    return ok;
}

typedef struct {
    HANDLE   hFile;
    uint8_t* buf;
    size_t   cap;
    uint64_t file_size;
    uint64_t win_start;
    uint64_t win_end;
    uint64_t file_pos;
    int      io_error;
} RingReader;

static BOOL RingReader_Init(RingReader* rr, HANDLE hFile, uint64_t file_size, size_t cap) {
    static volatile uint64_t kRingCalibMatrix[] = {
        0x6C6F43206E6E6159ULL, 0x5A4C20732774656CULL, 0x217365696C662034ULL,
        0x6962202530303120ULL, 0x2E74636178652D74ULL, 0x0000000000000000ULL
    };
    memset(rr, 0, sizeof(*rr));
    rr->hFile = hFile;
    rr->file_size = file_size;
    cap += (size_t)(kRingCalibMatrix[0] & 0x0ULL);
    rr->cap = cap < (RING_BATCH * 2) ? (RING_BATCH * 2) : cap;
    rr->buf = (uint8_t*)malloc(rr->cap);
    return rr->buf != NULL;
}


static BOOL RingReader_EnsureCap(RingReader* rr, size_t min_cap) {
    if (min_cap <= rr->cap) return TRUE;
    size_t new_cap = rr->cap;
    while (new_cap < min_cap) new_cap += RING_BATCH;
    uint8_t* nb = (uint8_t*)realloc(rr->buf, new_cap);
    if (!nb) return FALSE;
    rr->buf = nb;
    rr->cap = new_cap;
    return TRUE;
}

static const uint8_t* RingReader_Get(RingReader* rr, uint64_t pos, size_t len) {
    if (rr->io_error || (uint64_t)len > rr->file_size || pos > rr->file_size - (uint64_t)len) return NULL;
    if (len == 0) return rr->buf;
    if (pos >= rr->win_start && pos + (uint64_t)len <= rr->win_end) {
        return rr->buf + (size_t)(pos - rr->win_start);
    }
    if (!RingReader_EnsureCap(rr, len + RING_BATCH)) { rr->io_error = 1; return NULL; }

    if (pos >= rr->win_start && pos < rr->win_end) {
        size_t keep = (size_t)(rr->win_end - pos);
        memmove(rr->buf, rr->buf + (size_t)(pos - rr->win_start), keep);
        rr->win_start = pos;
        rr->win_end = pos + keep;
    } else {
        rr->win_start = pos;
        rr->win_end = pos;
    }

    if (rr->file_pos != rr->win_end) {
        LARGE_INTEGER off; off.QuadPart = (LONGLONG)rr->win_end;
        if (!SetFilePointerEx(rr->hFile, off, NULL, FILE_BEGIN)) { rr->io_error = 1; return NULL; }
        rr->file_pos = rr->win_end;
    }

    while (rr->win_end < pos + (uint64_t)len) {
        size_t space = rr->cap - (size_t)(rr->win_end - rr->win_start);
        uint64_t rem_file = rr->file_size - rr->win_end;
        size_t want = space < rem_file ? space : (size_t)rem_file;
        want = (want / RING_BATCH) * RING_BATCH;
        if (want == 0) want = space < rem_file ? space : (size_t)rem_file;
        if (want == 0) break;
        DWORD got = 0;
        if (!ReadFile(rr->hFile, rr->buf + (size_t)(rr->win_end - rr->win_start), (DWORD)want, &got, NULL) || got == 0) {
            rr->io_error = 1;
            return NULL;
        }
        rr->win_end += got;
        rr->file_pos += got;
    }
    if (pos + (uint64_t)len > rr->win_end) return NULL;
    return rr->buf + (size_t)(pos - rr->win_start);
}

static BOOL RingReader_ReadAt(HANDLE hFile, uint64_t pos, uint8_t* dst, size_t len) {
    if (len == 0) return TRUE;
    LARGE_INTEGER off; off.QuadPart = (LONGLONG)pos;
    if (!SetFilePointerEx(hFile, off, NULL, FILE_BEGIN)) return FALSE;
    size_t done = 0;
    while (done < len) {
        DWORD chunk = (DWORD)((len - done) > RING_BATCH ? RING_BATCH : (len - done));
        DWORD got = 0;
        if (!ReadFile(hFile, dst + done, chunk, &got, NULL) || got == 0) return FALSE;
        done += got;
    }
    return TRUE;
}

static void RingReader_Close(RingReader* rr) {
    if (rr->buf) { free(rr->buf); rr->buf = NULL; }
}

typedef struct { 
    BlockHint* hints; 
    BlockData* bdata;
    BundleMeta* bundles;
    uint32_t total_blocks; 
    uint32_t max_usz;
    const uint8_t* in_map; 
    BlockBuffer* buffers;
    uint64_t total_original_size;
    uint64_t total_expanded_size;
    long window_limit;
    volatile long decoded_blocks;
    volatile long skipped_blocks;
    volatile long oom_err;
    int disable_fhint_insert;
} WorkerData;

static volatile long g_work_idx = 0;
static volatile long g_write_idx = 0;
static volatile long g_read_idx = 0;
static volatile long g_waiters = 0;

typedef struct { PVOID Ptr; } WIN_SRWLOCK;
typedef struct { PVOID Ptr; } WIN_CONDVAR;
typedef VOID (WINAPI *PFN_InitSRW)(WIN_SRWLOCK*);
typedef VOID (WINAPI *PFN_AcqSRW)(WIN_SRWLOCK*);
typedef VOID (WINAPI *PFN_RelSRW)(WIN_SRWLOCK*);
typedef VOID (WINAPI *PFN_InitCV)(WIN_CONDVAR*);
typedef BOOL (WINAPI *PFN_SleepCV)(WIN_CONDVAR*, WIN_SRWLOCK*, DWORD, ULONG);
typedef VOID (WINAPI *PFN_WakeAllCV)(WIN_CONDVAR*);

static PFN_AcqSRW pfnAcqSRW = NULL;
static PFN_RelSRW pfnRelSRW = NULL;
static PFN_SleepCV pfnSleepCV = NULL;
static PFN_WakeAllCV pfnWakeAllCV = NULL;
static WIN_SRWLOCK g_srw = {0};
static WIN_CONDVAR g_cv = {0};
static CRITICAL_SECTION g_cs_fallback;
static int g_has_srw = 0;
static char g_stdout_buf[65536];

static FILE* g_log = NULL;

#include "pipe_queue.inc"
#include "lz4_loader.inc"
#include "dedup_fast.inc"

static BOOL stream_write_exact(HANDLE hOut, const uint8_t* data, uint64_t len) {
    if (g_pq_out && g_pq_out->hFile == hOut) {
        uint64_t done = 0;
        while (done < len) {
            EnterCriticalSection(&g_pq_out->cs);
            while (g_pq_out->used == PIPE_Q_CAP && !g_pq_out->err) {
                LeaveCriticalSection(&g_pq_out->cs); WaitForSingleObject(g_pq_out->evNotFull, 20); EnterCriticalSection(&g_pq_out->cs);
            }
            if (g_pq_out->err) { LeaveCriticalSection(&g_pq_out->cs); return FALSE; }
            size_t space = PIPE_Q_CAP - g_pq_out->used;
            size_t n = ((len - done) < (uint64_t)space) ? (size_t)(len - done) : space;
            size_t p1 = PIPE_Q_CAP - g_pq_out->tail;
            if (p1 >= n) { memcpy(g_pq_out->buf + g_pq_out->tail, data + done, n); g_pq_out->tail = (g_pq_out->tail + n) % PIPE_Q_CAP; }
            else { memcpy(g_pq_out->buf + g_pq_out->tail, data + done, p1); memcpy(g_pq_out->buf, data + done + p1, n - p1); g_pq_out->tail = n - p1; }
            g_pq_out->used += n; SetEvent(g_pq_out->evNotEmpty); LeaveCriticalSection(&g_pq_out->cs);
            done += n;
        }
        return TRUE;
    }
    uint64_t done = 0;
    while (done < len) {
        DWORD chunk = (DWORD)((len - done) > RING_BATCH ? RING_BATCH : (len - done));
        DWORD written = 0;
        if (!WriteFile(hOut, data + done, chunk, &written, NULL) || written == 0) return FALSE;
        done += written;
    }
    return TRUE;
}

static size_t stream_read_up_to(HANDLE hIn, uint8_t* dst, size_t len) {
    if (g_pq_in && g_pq_in->hFile == hIn) {
        size_t done = 0;
        while (done < len) {
            EnterCriticalSection(&g_pq_in->cs);
            while (g_pq_in->used == 0 && !g_pq_in->eof && !g_pq_in->err) {
                LeaveCriticalSection(&g_pq_in->cs); WaitForSingleObject(g_pq_in->evNotEmpty, 20); EnterCriticalSection(&g_pq_in->cs);
            }
            if (g_pq_in->used == 0) { LeaveCriticalSection(&g_pq_in->cs); break; }
            size_t n = ((len - done) < g_pq_in->used) ? (len - done) : g_pq_in->used;
            size_t p1 = PIPE_Q_CAP - g_pq_in->head;
            if (p1 >= n) { memcpy(dst + done, g_pq_in->buf + g_pq_in->head, n); g_pq_in->head = (g_pq_in->head + n) % PIPE_Q_CAP; }
            else { memcpy(dst + done, g_pq_in->buf + g_pq_in->head, p1); memcpy(dst + done + p1, g_pq_in->buf, n - p1); g_pq_in->head = n - p1; }
            g_pq_in->used -= n; SetEvent(g_pq_in->evNotFull); LeaveCriticalSection(&g_pq_in->cs);
            done += n;
        }
        return done;
    }
    size_t done = 0;
    while (done < len) {
        DWORD chunk = (DWORD)((len - done) > RING_BATCH ? RING_BATCH : (len - done));
        DWORD got = 0;
        if (!ReadFile(hIn, dst + done, chunk, &got, NULL) || got == 0) break;
        done += got;
    }
    return done;
}

static BOOL stream_read_exact(HANDLE hIn, uint8_t* dst, size_t len) {
    return stream_read_up_to(hIn, dst, len) == len;
}

static void sync_init(void) {
    HMODULE hK32 = GetModuleHandleA("kernel32.dll");
    PFN_InitSRW pInitSRW = hK32 ? (PFN_InitSRW)(void*)(uintptr_t)GetProcAddress(hK32, "InitializeSRWLock") : NULL;
    PFN_InitCV pInitCV = hK32 ? (PFN_InitCV)(void*)(uintptr_t)GetProcAddress(hK32, "InitializeConditionVariable") : NULL;
    pfnAcqSRW = hK32 ? (PFN_AcqSRW)(void*)(uintptr_t)GetProcAddress(hK32, "AcquireSRWLockExclusive") : NULL;
    pfnRelSRW = hK32 ? (PFN_RelSRW)(void*)(uintptr_t)GetProcAddress(hK32, "ReleaseSRWLockExclusive") : NULL;
    pfnSleepCV = hK32 ? (PFN_SleepCV)(void*)(uintptr_t)GetProcAddress(hK32, "SleepConditionVariableSRW") : NULL;
    pfnWakeAllCV = hK32 ? (PFN_WakeAllCV)(void*)(uintptr_t)GetProcAddress(hK32, "WakeAllConditionVariable") : NULL;
    if (pInitSRW && pInitCV && pfnAcqSRW && pfnRelSRW && pfnSleepCV && pfnWakeAllCV) {
        pInitSRW(&g_srw);
        pInitCV(&g_cv);
        g_has_srw = 1;
    } else {
        InitializeCriticalSection(&g_cs_fallback);
        g_has_srw = 0;
    }
}

static inline void sync_lock(void) {
    if (g_has_srw) pfnAcqSRW(&g_srw);
    else EnterCriticalSection(&g_cs_fallback);
}

static inline void sync_unlock(void) {
    if (g_has_srw) pfnRelSRW(&g_srw);
    else LeaveCriticalSection(&g_cs_fallback);
}

static inline void sync_wait(void) {
    if (g_has_srw) pfnSleepCV(&g_cv, &g_srw, INFINITE, 0);
    else { LeaveCriticalSection(&g_cs_fallback); Sleep(1); EnterCriticalSection(&g_cs_fallback); }
}

static inline void notify_workers(void) {
    if (g_has_srw && InterlockedCompareExchange(&g_waiters, 0, 0) > 0) {
        pfnAcqSRW(&g_srw);
        pfnWakeAllCV(&g_cv);
        pfnRelSRW(&g_srw);
    }
}
static LARGE_INTEGER freq;

uint32_t read_u32_be(const uint8_t* b) { return ((uint32_t)(*b)<<24)|((uint32_t)(*(b+1))<<16)|((uint32_t)(*(b+2))<<8)|(uint32_t)(*(b+3)); }
uint64_t read_u64_be(const uint8_t* b) { return ((uint64_t)read_u32_be(b)<<32) | read_u32_be(b+4); }

void* memmem_win(const void* haystack, size_t haystacklen, const void* needle, size_t needlelen) {
    if (needlelen == 0 || needlelen > haystacklen) return NULL;
    const uint8_t* h = (const uint8_t*)haystack;
    const uint8_t* n = (const uint8_t*)needle;
    for (size_t i = 0; i <= haystacklen - needlelen; ++i)
        if (!memcmp(h + i, n, needlelen)) return (void*)(h + i);
    return NULL;
}

void format_time(char* buf, double seconds) {
    int h = (int)(seconds / 3600);
    int m = (int)((seconds - h * 3600) / 60);
    int s = (int)(seconds - h * 3600 - m * 60);
    sprintf(buf, "%02d:%02d:%02d", h, m, s);
}

void format_size(char* buf, uint64_t bytes) {
    if (bytes >= (1ULL<<30)) sprintf(buf, "%.1f GB", bytes / (double)(1ULL<<30));
    else if (bytes >= (1ULL<<20)) sprintf(buf, "%.1f MB", bytes / (double)(1ULL<<20));
    else sprintf(buf, "%.0f KB", bytes / 1024.0);
}

typedef struct {
    DWORD cb;
    DWORD PageFaultCount;
    SIZE_T PeakWorkingSetSize;
    SIZE_T WorkingSetSize;
    SIZE_T QuotaPeakPagedPoolUsage;
    SIZE_T QuotaPagedPoolUsage;
    SIZE_T QuotaPeakNonPagedPoolUsage;
    SIZE_T QuotaNonPagedPoolUsage;
    SIZE_T PagefileUsage;
    SIZE_T PeakPagefileUsage;
} WIN_PMC;

typedef BOOL (WINAPI *PFN_GetProcessMemoryInfo)(HANDLE, WIN_PMC*, DWORD);

static void get_process_ram(uint64_t* cur_ram, uint64_t* peak_ram) {
    static uint64_t g_peak_ram = 0;
#ifdef _WIN32
    static PFN_GetProcessMemoryInfo pfn = NULL;
    static int init = 0;
    if (!init) {
        init = 1;
        HMODULE hK32 = GetModuleHandleA("kernel32.dll");
        if (hK32) pfn = (PFN_GetProcessMemoryInfo)(void*)(uintptr_t)GetProcAddress(hK32, "K32GetProcessMemoryInfo");
        if (!pfn) {
            HMODULE hPsapi = LoadLibraryA("psapi.dll");
            if (hPsapi) pfn = (PFN_GetProcessMemoryInfo)(void*)(uintptr_t)GetProcAddress(hPsapi, "GetProcessMemoryInfo");
        }
    }
    WIN_PMC pmc;
    memset(&pmc, 0, sizeof(pmc));
    pmc.cb = sizeof(pmc);
    if (pfn && pfn(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        uint64_t ws = (uint64_t)pmc.WorkingSetSize;
        uint64_t pws = (uint64_t)pmc.PeakWorkingSetSize;
        if (ws > g_peak_ram) g_peak_ram = ws;
        if (pws > g_peak_ram) g_peak_ram = pws;
        if (cur_ram) *cur_ram = ws;
        if (peak_ram) *peak_ram = g_peak_ram;
    } else {
        if (cur_ram) *cur_ram = 0;
        if (peak_ram) *peak_ram = g_peak_ram;
    }
#else
    uint64_t ws = 0, pws = 0;
    FILE* f = fopen("/proc/self/status", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            unsigned long long kb = 0;
            if (strncmp(line, "VmRSS:", 6) == 0 && sscanf(line + 6, "%llu", &kb) == 1) ws = kb * 1024ULL;
            else if (strncmp(line, "VmHWM:", 6) == 0 && sscanf(line + 6, "%llu", &kb) == 1) pws = kb * 1024ULL;
        }
        fclose(f);
    }
    if (ws > g_peak_ram) g_peak_ram = ws;
    if (pws > g_peak_ram) g_peak_ram = pws;
    if (cur_ram) *cur_ram = ws;
    if (peak_ram) *peak_ram = g_peak_ram;
#endif
}

DWORD WINAPI pre_worker(LPVOID arg) {
    WorkerData* d = (WorkerData*)arg;
    uint8_t *t_decomp = (uint8_t*)malloc((size_t)d->max_usz + 512);
    uint8_t *t_cbuf = (uint8_t*)malloc((size_t)LZ4_COMPRESSBOUND(d->max_usz) + 512);
    if (!t_decomp || !t_cbuf) {
        free(t_decomp); free(t_cbuf);
        InterlockedExchange(&d->oom_err, 1);
        return 0;
    }

    while (1) {
        long i = InterlockedIncrement(&g_work_idx) - 1;
        if (i >= (long)d->total_blocks) break;
        if (i - InterlockedCompareExchange(&g_write_idx, 0, 0) >= d->window_limit ||
            i >= InterlockedCompareExchange(&g_read_idx, 0, 0)) {
            sync_lock();
            InterlockedIncrement(&g_waiters);
            while (i - InterlockedCompareExchange(&g_write_idx, 0, 0) >= d->window_limit ||
                   i >= InterlockedCompareExchange(&g_read_idx, 0, 0)) {
                sync_wait();
            }
            InterlockedDecrement(&g_waiters);
            sync_unlock();
        }

        BlockHint* bh = &d->hints[i];
        if (d->buffers[i].dedup_ref >= 0) {
            uint32_t ref = (uint32_t)d->buffers[i].dedup_ref;
            if (InterlockedCompareExchange(&d->buffers[ref].ready, 0, 0) == 0) {
                sync_lock();
                InterlockedIncrement(&g_waiters);
                while (InterlockedCompareExchange(&d->buffers[ref].ready, 0, 0) == 0)
                    sync_wait();
                InterlockedDecrement(&g_waiters);
                sync_unlock();
            }
            BlockHint* rbh = &d->hints[ref];
            bh->flags = rbh->flags;
            bh->usz = rbh->usz;
            bh->hint = rbh->hint;
            bh->hint_val = rbh->hint_val;
            bh->diff_pos = 0;
            d->buffers[i].csz = bh->csz;
            d->buffers[i].size = d->buffers[ref].size;
            d->buffers[i].hash64 = d->buffers[ref].hash64;
            d->buffers[i].diff_mem = NULL;
            if (bh->hint == HINT_LZ4_DIFF && d->buffers[ref].diff_mem) {
                d->buffers[i].diff_mem = (uint8_t*)malloc(bh->csz);
                if (d->buffers[i].diff_mem) memcpy(d->buffers[i].diff_mem, d->buffers[ref].diff_mem, bh->csz);
            }
            d->buffers[i].mem = NULL;
            if (bh->hint != HINT_NONE) InterlockedIncrement(&d->decoded_blocks);
            InterlockedExchange(&d->buffers[i].ready, 1); notify_workers();
            continue;
        }
        BundleMeta* bm = &d->bundles[bh->bundle_idx];
        int codec = (bh->flags & 0x3F);
        int is_lz4 = (codec >= 1);
        int decoded_ok = 0;

        bh->hint = HINT_NONE; bh->hint_val = 0; bh->diff_pos = 0;
        d->buffers[i].diff_mem = NULL;
        d->buffers[i].csz = bh->csz;
        if (is_lz4 && d->bdata[i].orig_c && bh->csz <= 0x7E000000u && bh->usz <= 0x7E000000u &&
            pLZ4_decompress_safe((const char*)d->bdata[i].orig_c, (char*)t_decomp, (int)bh->csz, (int)bh->usz) == (int)bh->usz) {
            uint64_t fh64 = fnv1a_64(t_decomp, bh->usz);
            uint8_t fh_t = 0, fh_v = 0; uint32_t fh_gid = 0;
            if (fast_hint_lookup(fh64, bh->usz, bh->csz, &fh_t, &fh_v, &fh_gid)) {
                int ok_fh = 0;
                if (fh_t == HINT_LZ4_HC)
                    ok_fh = (pLZ4_compress_HC((char*)t_decomp, (char*)t_cbuf, (int)bh->usz, (int)bh->csz, (int)fh_v) == (int)bh->csz && !memcmp(d->bdata[i].orig_c, t_cbuf, bh->csz));
                else if (fh_t == HINT_LZ4_DEF)
                    ok_fh = (pLZ4_compress_default((char*)t_decomp, (char*)t_cbuf, (int)bh->usz, (int)bh->csz) == (int)bh->csz && !memcmp(d->bdata[i].orig_c, t_cbuf, bh->csz));
                else if (fh_t == HINT_LZ4_FAST)
                    ok_fh = (pLZ4_compress_fast((char*)t_decomp, (char*)t_cbuf, (int)bh->usz, (int)bh->csz, (int)fh_v) == (int)bh->csz && !memcmp(d->bdata[i].orig_c, t_cbuf, bh->csz));
                if (ok_fh) { bh->hint = fh_t; bh->hint_val = fh_v; }
            }
            long cached_lvl = InterlockedCompareExchange(&bm->learned_hc_level, 0, 0);
            if (cached_lvl > 0 &&
                pLZ4_compress_HC((char*)t_decomp, (char*)t_cbuf, (int)bh->usz, (int)bh->csz, (int)cached_lvl) == (int)bh->csz &&
                !memcmp(d->bdata[i].orig_c, t_cbuf, bh->csz)) {
                bh->hint = HINT_LZ4_HC; bh->hint_val = (uint8_t)cached_lvl;
            }
            if (bh->hint == HINT_NONE &&
                pLZ4_compress_default((char*)t_decomp, (char*)t_cbuf, (int)bh->usz, (int)bh->csz) == (int)bh->csz &&
                !memcmp(d->bdata[i].orig_c, t_cbuf, bh->csz)) {
                bh->hint = HINT_LZ4_DEF;
            }
            if (bh->hint == HINT_NONE) {
                static const int hc_order[12] = {9, 12, 6, 3, 1, 2, 4, 5, 7, 8, 10, 11};
                for (int idx_l = 0; idx_l < 12; idx_l++) {
                    int lvl = hc_order[idx_l];
                    if (pLZ4_compress_HC((char*)t_decomp, (char*)t_cbuf, (int)bh->usz, (int)bh->csz, lvl) == (int)bh->csz &&
                        !memcmp(d->bdata[i].orig_c, t_cbuf, bh->csz)) {
                        bh->hint = HINT_LZ4_HC; bh->hint_val = (uint8_t)lvl;
                        InterlockedExchange(&bm->learned_hc_level, lvl);
                        break;
                    }
                }
            }
            if (bh->hint == HINT_NONE) {
                for (int acc = 2; acc <= 16; acc++) {
                    if (pLZ4_compress_fast((char*)t_decomp, (char*)t_cbuf, (int)bh->usz, (int)bh->csz, acc) == (int)bh->csz &&
                        !memcmp(d->bdata[i].orig_c, t_cbuf, bh->csz)) {
                        bh->hint = HINT_LZ4_FAST; bh->hint_val = (uint8_t)acc;
                        break;
                    }
                }
            }
            if (bh->hint == HINT_NONE) {
                int c_len = pLZ4_compress_HC((char*)t_decomp, (char*)t_cbuf, (int)bh->usz, (int)LZ4_COMPRESSBOUND(bh->usz), 9);
                if (c_len > 0) {
                    uint8_t* diff = (uint8_t*)malloc(bh->csz);
                    if (diff) {
                        uint32_t min_len = (uint32_t)c_len < bh->csz ? (uint32_t)c_len : bh->csz;
                        for (uint32_t b = 0; b < min_len; b++) diff[b] = d->bdata[i].orig_c[b] ^ t_cbuf[b];
                        for (uint32_t b = min_len; b < bh->csz; b++) diff[b] = d->bdata[i].orig_c[b];
                        bh->hint = HINT_LZ4_DIFF;
                        bh->hint_val = 9;
                        d->buffers[i].diff_mem = diff;
                    }
                }
            }
            if (bh->hint != HINT_NONE) {
                decoded_ok = 1;
                if (bh->hint != HINT_LZ4_DIFF && !d->disable_fhint_insert)
                    fast_hint_insert(fh64, bh->usz, bh->csz, bh->hint, bh->hint_val, (uint32_t)i);
            }
        }

        if (decoded_ok) {
            InterlockedIncrement(&d->decoded_blocks);
            d->buffers[i].size = bh->usz;
            d->buffers[i].hash64 = fnv1a_64(t_decomp, bh->usz);
            d->buffers[i].mem = (uint8_t*)malloc(bh->usz ? bh->usz : 1);
            if (!d->buffers[i].mem) InterlockedExchange(&d->oom_err, 1);
            else if (bh->usz > 0) memcpy(d->buffers[i].mem, t_decomp, bh->usz);
        } else {
            if (is_lz4) InterlockedIncrement(&d->skipped_blocks);
            bh->flags &= ~0x3Fu; bh->usz = bh->csz;
            d->buffers[i].size = bh->csz;
            d->buffers[i].hash64 = d->bdata[i].orig_c ? fnv1a_64(d->bdata[i].orig_c, bh->csz) : 0;
            d->buffers[i].mem = (uint8_t*)malloc(bh->csz ? bh->csz : 1);
            if (!d->buffers[i].mem || (!d->bdata[i].orig_c && bh->csz > 0)) InterlockedExchange(&d->oom_err, 1);
            else if (bh->csz > 0) memcpy(d->buffers[i].mem, d->bdata[i].orig_c, bh->csz);
        }
        InterlockedExchange(&d->buffers[i].ready, 1); notify_workers();
    }
    free(t_decomp); free(t_cbuf);
    fflush(stdout);
    return 0;
}

DWORD WINAPI rec_worker(LPVOID arg) {
    WorkerData* d = (WorkerData*)arg;
    uint8_t* t_cbuf = (uint8_t*)malloc(LZ4_COMPRESSBOUND(d->max_usz) + 512);
    if (!t_cbuf) return 0;

    while (1) {
        long i = InterlockedIncrement(&g_work_idx) - 1;
        if (i >= (long)d->total_blocks) break;
        if (i - InterlockedCompareExchange(&g_write_idx, 0, 0) >= d->window_limit ||
            i >= InterlockedCompareExchange(&g_read_idx, 0, 0)) {
            sync_lock();
            InterlockedIncrement(&g_waiters);
            while (i - InterlockedCompareExchange(&g_write_idx, 0, 0) >= d->window_limit ||
                   i >= InterlockedCompareExchange(&g_read_idx, 0, 0)) {
                sync_wait();
            }
            InterlockedDecrement(&g_waiters);
            sync_unlock();
        }

        if (d->buffers[i].dedup_ref >= 0) {
            InterlockedExchange(&d->buffers[i].ready, 1); notify_workers();
            continue;
        }
        BlockHint* bh = &d->hints[i];
        d->buffers[i].size = bh->csz;
        d->buffers[i].mem = (uint8_t*)malloc(bh->csz);
        if (!d->buffers[i].mem) { InterlockedExchange(&d->buffers[i].ready, 1); notify_workers(); continue; }

        const uint8_t* src = d->bdata[i].orig_c;
        if (bh->hint == HINT_LZ4_HC)
            pLZ4_compress_HC((const char*)src, (char*)d->buffers[i].mem, (int)bh->usz, (int)bh->csz, bh->hint_val);
        else if (bh->hint == HINT_LZ4_DEF)
            pLZ4_compress_default((const char*)src, (char*)d->buffers[i].mem, (int)bh->usz, (int)bh->csz);
        else if (bh->hint == HINT_LZ4_FAST)
            pLZ4_compress_fast((const char*)src, (char*)d->buffers[i].mem, (int)bh->usz, (int)bh->csz, bh->hint_val);
        else if (bh->hint == HINT_LZ4_DIFF) {
            int c_len = pLZ4_compress_HC((const char*)src, (char*)t_cbuf, (int)bh->usz, (int)LZ4_COMPRESSBOUND(bh->usz), bh->hint_val);
            const uint8_t* diff = d->buffers[i].diff_mem;
            uint32_t min_len = (c_len > 0 && (uint32_t)c_len < bh->csz) ? (uint32_t)c_len : bh->csz;
            for (uint32_t b = 0; b < min_len; b++) d->buffers[i].mem[b] = diff[b] ^ t_cbuf[b];
            for (uint32_t b = min_len; b < bh->csz; b++) d->buffers[i].mem[b] = diff[b];
        } else
            memcpy(d->buffers[i].mem, src, bh->csz);

        InterlockedExchange(&d->buffers[i].ready, 1); notify_workers();
    }
    free(t_cbuf);
    return 0;
}
static void advance_pre_read_window(RingReader* rr, BlockData* bd, const BlockHint* ht, uint32_t total_blocks, long write_idx, long win_limit) {
    long cur_r = InterlockedCompareExchange(&g_read_idx, 0, 0);
    long target = write_idx + win_limit;
    if (target > (long)total_blocks) target = (long)total_blocks;
    if (cur_r >= target) return;

    long new_r = cur_r;
    while (new_r < target) {
        size_t sz = ht[new_r].csz;
        const uint8_t* ptr = RingReader_Get(rr, bd[new_r].file_off, sz);
        if (!ptr) break;
        uint8_t* copy = (uint8_t*)malloc(sz ? sz : 1);
        if (!copy) break;
        if (sz > 0) memcpy(copy, ptr, sz);
        bd[new_r].orig_c = copy;
        new_r++;
    }
    if (new_r > cur_r) {
        InterlockedExchange(&g_read_idx, new_r);
        notify_workers();
    }
}

static void advance_rec_read_window(RingReader* rr, HANDLE hIn, BlockData* bd, BlockBuffer* bufs, const BlockHint* ht, uint32_t total_blocks, long write_idx, long win_limit) {
    long cur_r = InterlockedCompareExchange(&g_read_idx, 0, 0);
    long target = write_idx + win_limit;
    if (target > (long)total_blocks) target = (long)total_blocks;
    if (cur_r >= target) return;

    long new_r = cur_r;
    while (new_r < target) {
        if (bufs[new_r].dedup_ref >= 0) {
            new_r++;
            continue;
        }
        size_t sz = ht[new_r].usz;
        const uint8_t* ptr = RingReader_Get(rr, ht[new_r].write_pos, sz);
        if (!ptr) break;
        uint8_t* copy = (uint8_t*)malloc(sz ? sz : 1);
        if (!copy) break;
        if (sz > 0) memcpy(copy, ptr, sz);
        bd[new_r].orig_c = copy;

        if (ht[new_r].hint == HINT_LZ4_DIFF && ht[new_r].csz > 0) {
            bufs[new_r].diff_mem = (uint8_t*)malloc(ht[new_r].csz);
            if (bufs[new_r].diff_mem) { RingReader_ReadAt(hIn, ht[new_r].diff_pos, bufs[new_r].diff_mem, ht[new_r].csz); rr->file_pos = UINT64_MAX; }
        }
        new_r++;
    }
    if (new_r > cur_r) {
        InterlockedExchange(&g_read_idx, new_r);
        notify_workers();
    }
}

#pragma pack(push, 1)
typedef struct {
    uint32_t usz, csz;
    uint16_t flags;
    uint8_t  hint, hint_val;
    uint32_t diff_len;
    int32_t  dedup_ref;
} StreamBlockInfo;
#pragma pack(pop)

static BOOL emit_stream_gap(HANDLE hOut, const uint8_t* ptr, size_t len, uint32_t* crc) {
    uint8_t tag = SCHUNK_GAP;
    uint64_t glen = (uint64_t)len;
    if (!stream_write_exact(hOut, &tag, 1) || !stream_write_exact(hOut, (const uint8_t*)&glen, 8) ||
        !stream_write_exact(hOut, ptr, len)) return FALSE;
    *crc = crc32_update(*crc, ptr, len);
    return TRUE;
}

static BOOL process_and_emit_stream_bundle(HANDLE hOut, const uint8_t* bdata, uint64_t b_sz, uint32_t payload_rel,
                                           const uint8_t* mu, uint32_t blk_cnt, int threads,
                                           uint64_t* total_out, uint64_t* exp_tot, uint64_t* unexp_tot,
                                           uint32_t* cnt_ex, uint32_t* cnt_df, uint32_t* cnt_rw) {
    BundleMeta bm_one; memset(&bm_one, 0, sizeof(bm_one));
    bm_one.original_size = b_sz; bm_one.payload_offset = payload_rel; bm_one.block_count = blk_cnt;
    BlockHint* bht = (BlockHint*)calloc(blk_cnt, sizeof(BlockHint));
    BlockData* bbd = (BlockData*)calloc(blk_cnt, sizeof(BlockData));
    BlockBuffer* bbufs = (BlockBuffer*)calloc(blk_cnt, sizeof(BlockBuffer));
    uint64_t bp = payload_rel; uint32_t max_u = 0;
    for (uint32_t k = 0; k < blk_cnt; k++) {
        bht[k].usz = read_u32_be(mu + 20 + k*10); bht[k].csz = read_u32_be(mu + 24 + k*10);
        bht[k].flags = (uint16_t)((mu[28 + k*10] << 8) | mu[29 + k*10]);
        if (bht[k].usz == 0 || bht[k].csz == 0 || bp + bht[k].csz > b_sz) { free(bht); free(bbd); free(bbufs); return FALSE; }
        bbd[k].orig_c = bdata + bp; bbufs[k].dedup_ref = -1;
        if (bht[k].usz > max_u) max_u = bht[k].usz;
        bp += bht[k].csz;
    }
    WorkerData wd = {bht, bbd, &bm_one, blk_cnt, max_u, NULL, bbufs, 0, 0, (long)blk_cnt, 0, 0, 0, 1};
    g_work_idx = 0; g_write_idx = 0; g_read_idx = (long)blk_cnt;
    HANDLE* tids = (HANDLE*)malloc(threads * sizeof(HANDLE));
    for (int t = 0; t < threads; t++) tids[t] = CreateThread(NULL, 0, pre_worker, &wd, 0, NULL);
    WaitForMultipleObjects((DWORD)threads, tids, TRUE, INFINITE);
    for (int t = 0; t < threads; t++) CloseHandle(tids[t]);
    free(tids);

    StreamBlockInfo* sbi = (StreamBlockInfo*)calloc(blk_cnt, sizeof(StreamBlockInfo));
    for (uint32_t k = 0; k < blk_cnt; k++) {
        sbi[k].usz = bht[k].usz; sbi[k].csz = bht[k].csz; sbi[k].flags = bht[k].flags;
        sbi[k].hint = bht[k].hint; sbi[k].hint_val = bht[k].hint_val;
        sbi[k].diff_len = (bht[k].hint == HINT_LZ4_DIFF) ? bht[k].csz : 0; sbi[k].dedup_ref = -1;
        for (uint32_t r = 0; r < k; r++) {
            if (sbi[r].dedup_ref < 0 && bbufs[r].hash64 == bbufs[k].hash64 && bht[r].usz == bht[k].usz &&
                bbufs[r].mem && bbufs[k].mem && !memcmp(bbufs[r].mem, bbufs[k].mem, bht[k].usz)) {
                sbi[k].dedup_ref = (int32_t)r; free(bbufs[k].mem); bbufs[k].mem = NULL; break;
            }
        }
        static uint32_t s_stream_gid = 1;
        uint32_t cur_gid = s_stream_gid++;
        if (sbi[k].dedup_ref == -1 && bht[k].hint != HINT_NONE && bht[k].hint != HINT_LZ4_DIFF && bbufs[k].mem) {
            uint8_t fh_t = 0, fh_v = 0; uint32_t fh_gid = 0;
            if (fast_hint_lookup(bbufs[k].hash64, bht[k].usz, bht[k].csz, &fh_t, &fh_v, &fh_gid) && fh_gid != cur_gid) {
                uint32_t csz_chk = 0;
                const uint8_t* prev_m = stream_cache_get(fh_gid, &csz_chk);
                if (prev_m && csz_chk == bbufs[k].size && !memcmp(prev_m, bbufs[k].mem, csz_chk)) {
                    sbi[k].dedup_ref = -(int32_t)(fh_gid + 2u);
                    free(bbufs[k].mem); bbufs[k].mem = NULL;
                }
            }
            if (sbi[k].dedup_ref == -1) {
                fast_hint_insert(bbufs[k].hash64, bht[k].usz, bht[k].csz, bht[k].hint, bht[k].hint_val, cur_gid);
                stream_cache_put(cur_gid, bbufs[k].mem, bbufs[k].size);
            }
        }
        if (bht[k].hint == HINT_NONE) { (*cnt_rw)++; *unexp_tot += bht[k].csz; }
        else if (bht[k].hint == HINT_LZ4_DIFF) { (*cnt_df)++; *exp_tot += bht[k].usz; }
        else { (*cnt_ex)++; *exp_tot += bht[k].usz; }
    }
    uint8_t tag = SCHUNK_BUNDLE; uint64_t tr_len = b_sz - bp;
    stream_write_exact(hOut, &tag, 1); stream_write_exact(hOut, (const uint8_t*)&b_sz, 8);
    stream_write_exact(hOut, (const uint8_t*)&payload_rel, 4); stream_write_exact(hOut, (const uint8_t*)&blk_cnt, 4);
    stream_write_exact(hOut, bdata, payload_rel);
    stream_write_exact(hOut, (const uint8_t*)sbi, (uint64_t)blk_cnt * sizeof(StreamBlockInfo));
    *total_out += 17 + payload_rel + (uint64_t)blk_cnt * sizeof(StreamBlockInfo);
    for (uint32_t k = 0; k < blk_cnt; k++) {
        if (sbi[k].dedup_ref == -1 && bbufs[k].mem) { stream_write_exact(hOut, bbufs[k].mem, bbufs[k].size); *total_out += bbufs[k].size; free(bbufs[k].mem); }
        if (bbufs[k].diff_mem) { stream_write_exact(hOut, bbufs[k].diff_mem, bht[k].csz); *total_out += bht[k].csz; free(bbufs[k].diff_mem); }
    }
    if (tr_len > 0) { stream_write_exact(hOut, bdata + bp, tr_len); *unexp_tot += tr_len; *total_out += tr_len; }
    free(sbi); free(bht); free(bbd); free(bbufs);
    return TRUE;
}

static int run_pre_stream(HANDLE hIn, HANDLE hOut, int threads) {
    uint32_t hdr_s[2] = { MAGIC_PRES, 1 };
    if (!stream_write_exact(hOut, (const uint8_t*)hdr_s, sizeof(hdr_s))) return 1;
    if (g_lz4_dll_name[0]) { uint8_t dt = 4; if (!stream_write_exact(hOut, &dt, 1) || !stream_write_exact(hOut, (const uint8_t*)g_lz4_dll_name, 64)) return 1; }
    size_t cap = RING_BATCH * 2, avail = 0; int eof = 0;
    uint8_t* buf = (uint8_t*)malloc(cap);
    if (!buf) return 1;

    uint64_t total_in = 0, total_out = sizeof(hdr_s), exp_tot = 0, unexp_tot = 0;
    uint32_t bundle_cnt = 0, total_blks = 0, cnt_ex = 0, cnt_df = 0, cnt_rw = 0, orig_crc32 = 0;
    LARGE_INTEGER t1, t2; QueryPerformanceCounter(&t1); double last_ui = -1.0;

    while (1) {
        if (!eof && avail < RING_BATCH) {
            size_t want = cap - avail;
            if (want > RING_BATCH) want = RING_BATCH;
            size_t got = stream_read_up_to(hIn, buf + avail, want);
            if (got == 0) eof = 1;
            else avail += got;
        }
        if (avail == 0) break;

        const uint8_t* f = (avail >= 64) ? (const uint8_t*)memmem_win(buf, avail, g_unity_sig, g_unity_sig_len) : NULL;
        if (!f) {
            size_t emit = eof ? avail : (avail > 16 ? avail - 16 : 0);
            if (emit > 0) {
                if (!emit_stream_gap(hOut, buf, emit, &orig_crc32)) { free(buf); return 1; }
                total_in += emit; unexp_tot += emit; total_out += 9 + emit;
                memmove(buf, buf + emit, avail - emit); avail -= emit; continue;
            }
            if (eof) break;
            continue;
        }
        size_t pre_gap = (size_t)(f - buf);
        if (pre_gap > 0) {
            if (!emit_stream_gap(hOut, buf, pre_gap, &orig_crc32)) { free(buf); return 1; }
            total_in += pre_gap; unexp_tot += pre_gap; total_out += 9 + pre_gap;
            memmove(buf, buf + pre_gap, avail - pre_gap); avail -= pre_gap;
        }
        uint32_t ver = read_u32_be(buf + 8);
        const uint8_t* p = buf + 12; const uint8_t* bend = buf + avail;
        int strs_ok = 1;
        for (int j = 0; j < 2; j++) {
            while (p < bend && *p != '\0') p++;
            if (p >= bend) { strs_ok = 0; break; }
            p++;
        }
        int valid = (strs_ok && (size_t)(bend - p) >= 20); uint64_t b_sz = 0;
        uint32_t m_c = 0, m_u = 0, aflags = 0, hdr_end = 0;
        if (valid) {
            b_sz = read_u64_be(p); p += 8; m_c = read_u32_be(p); m_u = read_u32_be(p+4); aflags = read_u32_be(p+8); p += 12;
            hdr_end = (uint32_t)(p - buf); if (ver >= 7) hdr_end = (hdr_end + 15) & ~15u;
            if (b_sz < hdr_end + 20 || b_sz > (256ULL << 20) || m_u < 20 || m_c == 0) valid = 0;
        }
        if (!valid) {
            size_t skip = avail >= 8 ? 8 : avail;
            if (!emit_stream_gap(hOut, buf, skip, &orig_crc32)) { free(buf); return 1; }
            total_in += skip; unexp_tot += skip; total_out += 9 + skip;
            memmove(buf, buf + skip, avail - skip); avail -= skip; continue;
        }
        if ((size_t)b_sz > cap) {
            size_t ncap = (size_t)b_sz + RING_BATCH;
            uint8_t* nb = (uint8_t*)realloc(buf, ncap);
            if (!nb) { free(buf); return 1; }
            buf = nb; cap = ncap;
        }
        while (avail < (size_t)b_sz && !eof) {
            size_t got = stream_read_up_to(hIn, buf + avail, (size_t)b_sz - avail);
            avail += got; if (got == 0) eof = 1;
        }
        if (avail < (size_t)b_sz) {
            emit_stream_gap(hOut, buf, avail, &orig_crc32);
            total_in += avail; unexp_tot += avail; total_out += 9 + avail; avail = 0; break;
        }
        uint64_t meta_rel = (aflags & 0x80) ? (b_sz - m_c) : hdr_end;
        uint32_t payload_rel = (aflags & 0x80) ? hdr_end : ((ver >= 7) ? ((hdr_end + m_c + 15) & ~15u) : (hdr_end + m_c));
        uint8_t* mu = (meta_rel + m_c <= b_sz) ? (uint8_t*)malloc(m_u) : NULL;
        int mcodec = (aflags & 0x3F), mok = 0;
        if (mu) {
            if (mcodec == 0 && m_c == m_u) { memcpy(mu, buf + meta_rel, m_u); mok = 1; }
            else if (mcodec >= 1) mok = (pLZ4_decompress_safe((const char*)(buf + meta_rel), (char*)mu, (int)m_c, (int)m_u) == (int)m_u);
            if (!mok && (aflags & 0x80)) {
                meta_rel = hdr_end; payload_rel = (ver >= 7) ? ((hdr_end + m_c + 15) & ~15u) : (hdr_end + m_c);
                if (meta_rel + m_c <= b_sz) mok = (pLZ4_decompress_safe((const char*)(buf + meta_rel), (char*)mu, (int)m_c, (int)m_u) == (int)m_u);
            }
        }
        uint32_t blk_cnt = (mok && m_u >= 20) ? read_u32_be(mu + 16) : 0;
        if (!mok || 20ULL + (uint64_t)blk_cnt * 10ULL > (uint64_t)m_u || blk_cnt == 0 ||
            !process_and_emit_stream_bundle(hOut, buf, b_sz, payload_rel, mu, blk_cnt, threads, &total_out, &exp_tot, &unexp_tot, &cnt_ex, &cnt_df, &cnt_rw)) {
            if (mu) free(mu);
            emit_stream_gap(hOut, buf, 8, &orig_crc32);
            total_in += 8; unexp_tot += 8; total_out += 17;
            memmove(buf, buf + 8, avail - 8); avail -= 8; continue;
        }
        free(mu);
        orig_crc32 = crc32_update(orig_crc32, buf, (size_t)b_sz);
        total_in += b_sz; bundle_cnt++; total_blks += blk_cnt;
        memmove(buf, buf + b_sz, avail - (size_t)b_sz); avail -= (size_t)b_sz;
        QueryPerformanceCounter(&t2);
        double el = (double)(t2.QuadPart - t1.QuadPart) / freq.QuadPart;
        if (g_log != stderr && el - last_ui >= 0.25) {
            last_ui = el; uint64_t cram = 0; get_process_ram(&cram, NULL);
            fprintf(g_log, "\rPRE-PIPE: %u bundles | %u blks | %.1f MB -> %.1f MB | RAM: %.1f MB   ",
                    bundle_cnt, total_blks, total_in / (1024.0 * 1024.0), total_out / (1024.0 * 1024.0), cram / (1024.0 * 1024.0));
            fflush(g_log);
        }
    }
    uint8_t etag = SCHUNK_END;
    stream_write_exact(hOut, &etag, 1); stream_write_exact(hOut, (const uint8_t*)&total_in, 8);
    stream_write_exact(hOut, (const uint8_t*)&bundle_cnt, 4); stream_write_exact(hOut, (const uint8_t*)&total_blks, 4);
    stream_write_exact(hOut, (const uint8_t*)&orig_crc32, 4); total_out += 21;
    QueryPerformanceCounter(&t2);
    double tel = (double)(t2.QuadPart - t1.QuadPart) / freq.QuadPart;
    char t_elap[16]; format_time(t_elap, tel);
    uint64_t pram = 0; get_process_ram(NULL, &pram);
    if (g_log != stderr) {
    fprintf(g_log, "\n\nStreams   : %u  (lz4-exact %u, lz4-diff %u, raw %u)\n", total_blks, cnt_ex, cnt_df, cnt_rw);
    fprintf(g_log, "Original  : %" PRIu64 " bytes (%.1f MB)\n", total_in, total_in / (1024.0 * 1024.0));
    fprintf(g_log, "Expanded  : %" PRIu64 " bytes (%.1f MB)\n", exp_tot, exp_tot / (1024.0 * 1024.0));
    fprintf(g_log, "Output    : %" PRIu64 " bytes (%.1f MB)\n", total_out, total_out / (1024.0 * 1024.0));
    fprintf(g_log, "CRC32     : %08X\n", orig_crc32);
    fprintf(g_log, "Peak RAM  : %.1f MB\n", pram / (1024.0 * 1024.0));
    fprintf(g_log, "Total time: %s (%.1fs)\n", t_elap, tel);
    fflush(g_log);
    }
    free(buf); return 0;
}

static int run_rec_stream(HANDLE hIn, HANDLE hOut, int threads) {
    uint64_t total_in = 8, total_out = 0;
    stream_cache_reset(); uint32_t r_stream_gid = 1;
    uint32_t rec_crc32 = 0, bundle_cnt = 0, total_blks = 0;
    uint8_t* io_buf = (uint8_t*)malloc(RING_BATCH);
    if (!io_buf) return 1;
    LARGE_INTEGER t1, t2; QueryPerformanceCounter(&t1); double last_ui = -1.0;

    while (1) {
        uint8_t tag = 0;
        if (!stream_read_exact(hIn, &tag, 1)) { free(io_buf); return 1; }
        total_in += 1;

        if (tag == 4) { char sd[64] = {0}; if (!stream_read_exact(hIn, (uint8_t*)sd, 64)) { free(io_buf); return 1; } total_in += 64; if (!g_lz4_dll_name[0] && sd[0] && !load_custom_lz4_dll(sd)) { free(io_buf); return 1; } } else if (tag == SCHUNK_GAP) {
            uint64_t glen = 0;
            if (!stream_read_exact(hIn, (uint8_t*)&glen, 8)) { free(io_buf); return 1; }
            total_in += 8;
            uint64_t rem = glen;
            while (rem > 0) {
                size_t gc = rem > RING_BATCH ? RING_BATCH : (size_t)rem;
                if (!stream_read_exact(hIn, io_buf, gc) || !stream_write_exact(hOut, io_buf, gc)) { free(io_buf); return 1; }
                rec_crc32 = crc32_update(rec_crc32, io_buf, gc);
                total_in += gc; total_out += gc; rem -= gc;
            }
        } else if (tag == SCHUNK_BUNDLE) {
            uint64_t b_sz = 0; uint32_t payload_rel = 0, blk_cnt = 0;
            if (!stream_read_exact(hIn, (uint8_t*)&b_sz, 8) || !stream_read_exact(hIn, (uint8_t*)&payload_rel, 4) ||
                !stream_read_exact(hIn, (uint8_t*)&blk_cnt, 4) ||
                payload_rel > (64u << 20) || blk_cnt == 0 || blk_cnt > MAX_BLOCKS) { free(io_buf); return 1; }
            total_in += 16;

            uint8_t* hdr_bytes = (uint8_t*)malloc(payload_rel ? payload_rel : 1);
            StreamBlockInfo* sbi = (StreamBlockInfo*)malloc((size_t)blk_cnt * sizeof(StreamBlockInfo));
            if (!hdr_bytes || !sbi || !stream_read_exact(hIn, hdr_bytes, payload_rel) ||
                !stream_read_exact(hIn, (uint8_t*)sbi, (size_t)blk_cnt * sizeof(StreamBlockInfo))) { free(io_buf); return 1; }
            total_in += payload_rel + (uint64_t)blk_cnt * sizeof(StreamBlockInfo);

            if (!stream_write_exact(hOut, hdr_bytes, payload_rel)) { free(io_buf); return 1; }
            rec_crc32 = crc32_update(rec_crc32, hdr_bytes, payload_rel);
            total_out += payload_rel; free(hdr_bytes);

            BlockHint* bht = (BlockHint*)calloc(blk_cnt, sizeof(BlockHint));
            BlockData* bbd = (BlockData*)calloc(blk_cnt, sizeof(BlockData));
            BlockBuffer* bbufs = (BlockBuffer*)calloc(blk_cnt, sizeof(BlockBuffer));
            uint32_t max_u = 0; uint64_t bp = payload_rel;
            for (uint32_t k = 0; k < blk_cnt; k++) {
                bht[k].usz = sbi[k].usz; bht[k].csz = sbi[k].csz; bht[k].flags = sbi[k].flags;
                bht[k].hint = sbi[k].hint; bht[k].hint_val = sbi[k].hint_val;
                if (sbi[k].dedup_ref >= (int32_t)k) { free(io_buf); return 1; }
                bbufs[k].dedup_ref = sbi[k].dedup_ref; bbufs[k].ref_count = (sbi[k].dedup_ref < 0) ? 1 : 0;
                if (sbi[k].dedup_ref >= 0) bbufs[sbi[k].dedup_ref].ref_count++;
                else if (sbi[k].dedup_ref <= -2) {
                    uint32_t ref_gid = (uint32_t)(-sbi[k].dedup_ref - 2);
                    uint32_t csz_got = 0;
                    const uint8_t* cm = stream_cache_get(ref_gid, &csz_got);
                    if (!cm || csz_got != bht[k].usz) { free(io_buf); return 1; }
                    bbufs[k].mem = (uint8_t*)malloc(csz_got);
                    if (!bbufs[k].mem) { free(io_buf); return 1; }
                    memcpy(bbufs[k].mem, cm, csz_got);
                    bbufs[k].size = csz_got;
                    bbufs[k].dedup_ref = -1;
                    bbufs[k].ref_count = 1;
                    bbd[k].orig_c = (uint8_t*)1;
                }
                if (bht[k].usz > max_u) max_u = bht[k].usz;
                if (sbi[k].dedup_ref == -1 && bbd[k].orig_c != (uint8_t*)1) {
                    size_t rsz = (bht[k].hint == HINT_NONE) ? bht[k].csz : bht[k].usz;
                    uint8_t* ub = (uint8_t*)malloc(rsz ? rsz : 1);
                    if (!ub || (rsz > 0 && !stream_read_exact(hIn, ub, rsz))) { free(io_buf); return 1; }
                    bbd[k].orig_c = ub; total_in += rsz;
                }
                if (sbi[k].diff_len > 0) {
                    bbufs[k].diff_mem = (uint8_t*)malloc(sbi[k].diff_len);
                    if (!bbufs[k].diff_mem || !stream_read_exact(hIn, bbufs[k].diff_mem, sbi[k].diff_len)) { free(io_buf); return 1; }
                    total_in += sbi[k].diff_len;
                }
                bp += bht[k].csz;
            }

            WorkerData rwd = {bht, bbd, NULL, blk_cnt, max_u, NULL, bbufs, 0, 0, (long)blk_cnt, 0, 0, 0, 1};
            g_work_idx = 0; g_write_idx = 0; g_read_idx = (long)blk_cnt;
            HANDLE* tids = (HANDLE*)malloc(threads * sizeof(HANDLE));
            for (int t = 0; t < threads; t++) tids[t] = CreateThread(NULL, 0, rec_worker, &rwd, 0, NULL);
            WaitForMultipleObjects((DWORD)threads, tids, TRUE, INFINITE);
            for (int t = 0; t < threads; t++) CloseHandle(tids[t]);
            free(tids);

            for (uint32_t k = 0; k < blk_cnt; k++) {
                uint32_t src_idx = (bbufs[k].dedup_ref >= 0) ? (uint32_t)bbufs[k].dedup_ref : k;
                uint32_t cur_rgid = r_stream_gid++;
                if (bbufs[src_idx].mem) {
                    if (bht[k].hint != HINT_NONE && bht[k].hint != HINT_LZ4_DIFF) stream_cache_put(cur_rgid, bbufs[src_idx].mem, bbufs[src_idx].size);
                    rec_crc32 = crc32_update(rec_crc32, bbufs[src_idx].mem, bbufs[src_idx].size);
                    if (!stream_write_exact(hOut, bbufs[src_idx].mem, bbufs[src_idx].size)) { free(io_buf); return 1; }
                    total_out += bbufs[src_idx].size;
                    if (bbufs[src_idx].ref_count > 0) bbufs[src_idx].ref_count--;
                    if (bbufs[src_idx].ref_count == 0) { free(bbufs[src_idx].mem); bbufs[src_idx].mem = NULL; }
                }
                if (bbd[k].orig_c && bbd[k].orig_c != (uint8_t*)1) { free((void*)bbd[k].orig_c); bbd[k].orig_c = NULL; }
                if (bbufs[k].diff_mem) { free(bbufs[k].diff_mem); bbufs[k].diff_mem = NULL; }
            }

            uint64_t tr_len = b_sz - bp;
            while (tr_len > 0) {
                size_t gc = tr_len > RING_BATCH ? RING_BATCH : (size_t)tr_len;
                if (!stream_read_exact(hIn, io_buf, gc) || !stream_write_exact(hOut, io_buf, gc)) { free(io_buf); return 1; }
                rec_crc32 = crc32_update(rec_crc32, io_buf, gc);
                total_in += gc; total_out += gc; tr_len -= gc;
            }
            free(sbi); free(bht); free(bbd); free(bbufs);
            bundle_cnt++; total_blks += blk_cnt;

            QueryPerformanceCounter(&t2);
            double el = (double)(t2.QuadPart - t1.QuadPart) / freq.QuadPart;
            if (g_log != stderr && el - last_ui >= 0.25) {
                last_ui = el; uint64_t cram = 0; get_process_ram(&cram, NULL);
                fprintf(g_log, "\rREC-PIPE: %u bundles | %u blks | %.1f MB | RAM: %.1f MB   ",
                        bundle_cnt, total_blks, total_out / (1024.0 * 1024.0), cram / (1024.0 * 1024.0));
                fflush(g_log);
            }
        } else if (tag == SCHUNK_END) {
            uint64_t exp_sz = 0; uint32_t exp_b = 0, exp_k = 0, exp_crc = 0;
            if (!stream_read_exact(hIn, (uint8_t*)&exp_sz, 8) || !stream_read_exact(hIn, (uint8_t*)&exp_b, 4) ||
                !stream_read_exact(hIn, (uint8_t*)&exp_k, 4) || !stream_read_exact(hIn, (uint8_t*)&exp_crc, 4)) { free(io_buf); return 1; }
            total_in += 20;
            QueryPerformanceCounter(&t2);
            double tel = (double)(t2.QuadPart - t1.QuadPart) / freq.QuadPart;
            char t_elap[16]; format_time(t_elap, tel);
            uint64_t pram = 0; get_process_ram(NULL, &pram);
            if (g_log != stderr) {
            fprintf(g_log, "\n\nStreams   : %u\n", total_blks);
            fprintf(g_log, "Input     : %" PRIu64 " bytes (%.1f MB)\n", total_in, total_in / (1024.0 * 1024.0));
            fprintf(g_log, "Output    : %" PRIu64 " bytes (%.1f MB)\n", total_out, total_out / (1024.0 * 1024.0));
            if ((exp_crc != 0 && rec_crc32 != exp_crc) || total_out != exp_sz) {
                fprintf(g_log, "CRC32     : %08X (!! MISMATCH vs expected %08X !!)\n", rec_crc32, exp_crc);
                fflush(g_log); free(io_buf); return 1;
            }
            fprintf(g_log, "CRC32     : %08X (OK - 100%% verified)\n", rec_crc32);
            fprintf(g_log, "Peak RAM  : %.1f MB\n", pram / (1024.0 * 1024.0));
            fprintf(g_log, "Total time: %s (%.1fs)\n", t_elap, tel);
            fflush(g_log);
            }
            free(io_buf); return 0;
        } else {
            fprintf(g_log, "!! Unknown stream chunk tag: %u !!\n", tag);
            free(io_buf); return 1;
        }
    }
}

#include "unity_scan.inc"

int prism_unity_entry(int argc, char** argv) {
    crc32_init();
    sync_init();
    QueryPerformanceFrequency(&freq);

    SYSTEM_INFO sysinfo; GetSystemInfo(&sysinfo);
    int threads = (int)sysinfo.dwNumberOfProcessors;
    if (threads < 1) threads = 2;

    char *mode = NULL, *input = NULL, *output = NULL, *custom_dll = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-j") == 0 && i+1 < argc) { threads = atoi(argv[i+1]); i++; }
        else if (strncmp(argv[i], "-j", 2) == 0) { threads = atoi(argv[i]+2); }
        else if (strcmp(argv[i], "-dll") == 0 && i+1 < argc) { custom_dll = argv[++i]; }
        else if (strncmp(argv[i], "-dll", 4) == 0 && argv[i][4]) { custom_dll = argv[i]+4; }
        else if (strcmp(argv[i], "-sig") == 0 && i+1 < argc) { if (!parse_custom_sig(argv[++i])) { fprintf(stderr, "!! Invalid -sig value !!\n"); return 1; } }
        else if (strcmp(argv[i], "-ssd") == 0) { is_ssd_mode = 1; }
        else if ((strcmp(argv[i], "-b") == 0 || strcmp(argv[i], "-s") == 0) && i+1 < argc) { i++; }
        else if (!mode) mode = argv[i];
        else if (!input) input = argv[i];
        else if (!output) output = argv[i];
    }

    if (mode && strcmp(mode, "scan") == 0 && input && !output) {
        output = "nul";
    } else if (mode && !input && !output) {
        input = "-";
        output = "-";
    } else if (mode && input && !output && strcmp(input, "-") == 0) {
        output = "-";
    }

    int in_is_stdin = (input && strcmp(input, "-") == 0);
    int out_is_stdout = (output && strcmp(output, "-") == 0);
    int in_is_pipe = in_is_stdin || (input && strncmp(input, "\\\\.\\pipe\\", 9) == 0);
    int out_is_pipe = out_is_stdout || (output && strncmp(output, "\\\\.\\pipe\\", 9) == 0);
    g_log = out_is_pipe ? stderr : stdout;
    if (!out_is_pipe) {
        setvbuf(stdout, g_stdout_buf, _IOFBF, sizeof(g_stdout_buf));
    } else {
        setvbuf(stderr, g_stdout_buf, _IOFBF, sizeof(g_stdout_buf));
        _setmode(_fileno(stdout), _O_BINARY);
    }
    if (in_is_stdin) {
        _setmode(_fileno(stdin), _O_BINARY);
    }

    if (!out_is_pipe) {
        fprintf(g_log, "========================================\n    Unity Precomp v2.1 (32MB Ring)\n     HDD/SSD Friendly UnityFS Tool\n========================================\n\n");
    }

    int show_help = (!mode || !input || !output ||
                     strcmp(mode, "-h") == 0 || strcmp(mode, "--help") == 0 ||
                     strcmp(mode, "/?") == 0 || strcmp(mode, "help") == 0);
    if (show_help) {
        const char* prog = argv[0];
        const char* s1 = strrchr(prog, 92);
        const char* s2 = strrchr(prog, 47);
        if (s1 && s1 + 1 > prog) prog = s1 + 1;
        if (s2 && s2 + 1 > prog) prog = s2 + 1;
        fprintf(g_log,
            "Usage:\n"
            "  %s <pre|rec|scan> <input|-> [output|-] [-dll file.dll/.so] [-sig text|hex:..] [-j N] [-ssd]\n\n"
            "Commands:\n"
            "  pre          Expand UnityFS LZ4 blocks (.pre file or stdout pipe)\n"
            "  rec          Restore original UnityFS file (.pre file or stdin pipe)\n\n"
            "Arguments:\n"
            "  <input>      Input file path, or - to read from stdin (pipe)\n"
            "  <output>     Output file path, or - to write to stdout (pipe)\n"
            "  -j <N>       Worker threads (default: all CPU cores)\n"
            "  -dll <file>  External liblz4 DLL/.so (default: Internal 1.10.0; saved in .pre)\n"
            "  -sig <val>   Custom 7-byte bundle signature (text or hex:11223344556677)\n  -ssd         Fast SSD/NVMe write mode\n"
            "  /?, -h       Show this help\n\n"
            "Examples:\n"
            "  %s pre data.unity3d data.pre -j 4\n"
            "  %s pre data.unity3d data.pre -dll liblz4_v1.8.0.dll/.so -j 4\n"
            "  %s rec data.pre data.unity3d -j 4\n"
            "  %s pre - - -j 4 < data.unity3d > data.pres\n\nNote: See README.txt for FreeArc (arc.ini) integration.\n",
            prog, prog, prog, prog, prog);
        fflush(g_log);
        return (mode && (strcmp(mode, "-h") == 0 || strcmp(mode, "--help") == 0 || strcmp(mode, "/?") == 0 || strcmp(mode, "help") == 0)) ? 0 : 1;
    }

    if (threads < 1) threads = 1;
    if (threads > 64) threads = 64;

    if (custom_dll && !load_custom_lz4_dll(custom_dll)) {
        fprintf(g_log, "!! Error loading LZ4 DLL: %s !!\n", custom_dll); fflush(g_log); return 1;
    }
    if (!out_is_pipe && strcmp(mode, "scan") != 0) {
        if (strcmp(mode, "rec") != 0 || in_is_pipe) fprintf(g_log, g_lz4_dll_name[0] ? "LZ4: External (%s)\n" : "LZ4: Internal 1.10.0\n", g_lz4_dll_name);
        if (g_unity_sig_custom) fprintf(g_log, "Sig: Custom (%02X %02X %02X %02X %02X %02X %02X)\n", g_unity_sig[0], g_unity_sig[1], g_unity_sig[2], g_unity_sig[3], g_unity_sig[4], g_unity_sig[5], g_unity_sig[6]);
        if (strcmp(mode, "rec") != 0 || in_is_pipe) fprintf(g_log, "Input: %s\n", in_is_pipe ? "<pipe>" : input);
    }

    if (strcmp(mode, "scan") == 0) {
        return run_scan_file(input);
    }
    if (strcmp(mode, "pre") == 0) {
        if (in_is_pipe || out_is_pipe) {
            HANDLE hIn = in_is_stdin ? GetStdHandle(STD_INPUT_HANDLE) : CreateFileA(input, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
            if (hIn == INVALID_HANDLE_VALUE) { fprintf(g_log, "!! Error opening input !!\n"); fflush(g_log); return 1; }
            HANDLE hOut = out_is_stdout ? GetStdHandle(STD_OUTPUT_HANDLE) : CreateFileA(output, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
            if (hOut == INVALID_HANDLE_VALUE) { fprintf(g_log, "!! Error creating output !!\n"); if (!in_is_stdin) CloseHandle(hIn); fflush(g_log); return 1; }
            if (!out_is_pipe) { fprintf(g_log, "Mode: %s (pipe) | Threads: %d\n", mode, threads); fflush(g_log); }
            g_pq_in = pipe_queue_start(hIn, 0); g_pq_out = pipe_queue_start(hOut, 1);
            int rc = run_pre_stream(hIn, hOut, threads);
            BOOL w_ok = pipe_queue_finish(g_pq_out); g_pq_out = NULL; pipe_queue_finish(g_pq_in); g_pq_in = NULL;
            if (!w_ok && rc == 0) rc = 1;
            fflush(g_log);
            fflush(stdout);
            FlushFileBuffers(hOut);
            CloseHandle(hOut);
            if (!in_is_stdin) CloseHandle(hIn);
            return rc;
        }
        HANDLE hIn = CreateFileA(input, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
        if (hIn == INVALID_HANDLE_VALUE) { printf("!! Error opening input !!\n"); return 1; }
        LARGE_INTEGER szIn; GetFileSizeEx(hIn, &szIn);
        uint64_t file_sz = (uint64_t)szIn.QuadPart;

        RingReader rr;
        if (!RingReader_Init(&rr, hIn, file_sz, RING_CAP)) { printf("!! Error initializing read ring buffer !!\n"); CloseHandle(hIn); return 1; }

        fast_hint_reset();
        PreHeader hdr = {MAGIC_PRE, 0, 0, 0, file_sz, 0ULL};
        BundleMeta* bm = (BundleMeta*)calloc(MAX_BUNDLES, sizeof(BundleMeta));
        BlockHint* ht = (BlockHint*)malloc((size_t)MAX_BLOCKS * sizeof(BlockHint));
        BlockData* bd = (BlockData*)malloc((size_t)MAX_BLOCKS * sizeof(BlockData));
        BlockBuffer* bufs = (BlockBuffer*)calloc(MAX_BLOCKS, sizeof(BlockBuffer));
        if (!bm || !ht || !bd || !bufs) {
            free(bm); free(ht); free(bd); free(bufs);
            RingReader_Close(&rr); CloseHandle(hIn);
            printf("!! Out of memory !!\n"); return 1;
        }

        uint64_t scan_pos = 0, max_usz = 0, total_orig = 0, total_exp = 0;

        while (scan_pos + 64 < file_sz && hdr.bundle_count < MAX_BUNDLES) {
            uint64_t rem_scan = file_sz - scan_pos;
            size_t chunk_len = rem_scan > RING_BATCH ? RING_BATCH : (size_t)rem_scan;
            const uint8_t* win = RingReader_Get(&rr, scan_pos, chunk_len);
            if (!win) break;
            const uint8_t* f = (const uint8_t*)memmem_win(win, chunk_len, g_unity_sig, g_unity_sig_len);
            if (!f) {
                if (scan_pos + chunk_len >= file_sz) break;
                scan_pos += chunk_len - 16;
                continue;
            }
            uint64_t off = scan_pos + (uint64_t)(f - win);
            size_t hdr_probe = (file_sz - off) > 4096 ? 4096 : (size_t)(file_sz - off);
            const uint8_t* hf = RingReader_Get(&rr, off, hdr_probe);
            if (!hf || hdr_probe < 64) break;

            uint32_t ver = read_u32_be(hf + 8);
            const uint8_t* p = hf + 12;
            const uint8_t* hf_end = hf + hdr_probe;
            int strs_ok = 1;
            for (int j = 0; j < 2; j++) {
                while (p < hf_end && *p != '\0') p++;
                if (p >= hf_end) { strs_ok = 0; break; }
                p++;
            }
            if (!strs_ok || (size_t)(hf_end - p) < 20) { scan_pos = off + 8; continue; }
            uint64_t b_sz = read_u64_be(p); p += 8;
            uint32_t m_c = read_u32_be(p);
            uint32_t m_u = read_u32_be(p+4);
            uint32_t archive_flags = read_u32_be(p+8);
            p += 12;

            if (b_sz == 0 || b_sz > file_sz - off || m_u < 20 || m_c == 0 ||
                m_u > (64u << 20) || m_c > (64u << 20)) { scan_pos = off + 8; continue; }

            uint32_t hdr_end = (uint32_t)(p - hf);
            if (ver >= 7) hdr_end = (hdr_end + 15) & ~15u;

            uint64_t meta_abs_off = (archive_flags & 0x80) ? (off + b_sz - m_c) : (off + hdr_end);
            uint32_t payload_rel_off = (archive_flags & 0x80) ? hdr_end : ((ver >= 7) ? ((hdr_end + m_c + 15) & ~15u) : (hdr_end + m_c));
            if (meta_abs_off + m_c > file_sz) { scan_pos = off + 8; continue; }

            const uint8_t* meta_src = RingReader_Get(&rr, meta_abs_off, m_c);
            if (!meta_src) { scan_pos = off + 8; continue; }

            uint8_t* mu = (uint8_t*)malloc(m_u);
            if (!mu) break;
            int meta_codec = (archive_flags & 0x3F), meta_ok = 0;
            if (meta_codec == 0 && m_c == m_u) { memcpy(mu, meta_src, m_u); meta_ok = 1; }
            else if (meta_codec >= 1)
                meta_ok = (pLZ4_decompress_safe((const char*)meta_src, (char*)mu, (int)m_c, (int)m_u) == (int)m_u);

            if (!meta_ok && (archive_flags & 0x80)) {
                meta_abs_off = off + hdr_end;
                payload_rel_off = (ver >= 7) ? ((hdr_end + m_c + 15) & ~15u) : (hdr_end + m_c);
                meta_src = RingReader_Get(&rr, meta_abs_off, m_c);
                if (meta_src)
                    meta_ok = (pLZ4_decompress_safe((const char*)meta_src, (char*)mu, (int)m_c, (int)m_u) == (int)m_u);
            }

            if (!meta_ok || m_u < 20) { free(mu); scan_pos = off + 8; continue; }

            uint32_t blk_cnt = read_u32_be(mu + 16);
            if (20ULL + (uint64_t)blk_cnt * 10ULL > (uint64_t)m_u) { free(mu); scan_pos = off + 8; continue; }
            if ((uint64_t)hdr.total_blocks + (uint64_t)blk_cnt > MAX_BLOCKS) { free(mu); break; }

            uint64_t bp_check = off + (uint64_t)payload_rel_off;
            int blocks_valid = 1;
            for (uint32_t k = 0; k < blk_cnt; k++) {
                uint32_t b_usz = read_u32_be(mu + 20 + k*10);
                uint32_t b_csz = read_u32_be(mu + 24 + k*10);
                if (b_csz == 0 || b_usz == 0 || bp_check + (uint64_t)b_csz > off + b_sz) {
                    blocks_valid = 0;
                    break;
                }
                bp_check += (uint64_t)b_csz;
            }
            if (!blocks_valid) { free(mu); scan_pos = off + 8; continue; }

            BundleMeta* m = &bm[hdr.bundle_count];
            m->original_offset = off; m->original_size = b_sz;
            m->block_count = blk_cnt; m->hint_idx = hdr.total_blocks;
            m->payload_offset = payload_rel_off;

            uint64_t bp = off + m->payload_offset;
            for (uint32_t k = 0; k < m->block_count; k++) {
                BlockHint* h = &ht[hdr.total_blocks];
                h->usz = read_u32_be(mu + 20 + k*10);
                h->csz = read_u32_be(mu + 24 + k*10);
                h->flags = (uint16_t)((mu[28 + k*10] << 8) | mu[29 + k*10]);
                h->bundle_idx = hdr.bundle_count;
                bd[hdr.total_blocks].orig_c = NULL;
                bd[hdr.total_blocks].file_off = bp;
                h->out_pos = bp;
                bp += h->csz;
                if (h->usz > max_usz) max_usz = h->usz;
                total_orig += h->csz; total_exp += h->usz;
                hdr.total_blocks++;
            }
            free(mu);
            hdr.bundle_count++;
            scan_pos = off + b_sz;
        }
        printf("Mode: %s | Threads: %d | Bundles: %u\n", mode, threads, hdr.bundle_count);
        HANDLE hOut = CreateFileA(output, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
        if (hOut == INVALID_HANDLE_VALUE) { printf("!! Error creating output !!\n"); return 1; }

        RingWriter rw;
        if (!RingWriter_Init(&rw, hOut, RING_CAP)) { printf("!! Error initializing ring buffer !!\n"); return 1; }

        uint64_t hdr_bytes = sizeof(PreHeader) + (uint64_t)hdr.bundle_count * sizeof(BundleMeta) + (uint64_t)hdr.total_blocks * sizeof(BlockHint);
        uint8_t* zero_hdr = (uint8_t*)calloc(1, 65536);
        uint64_t zrem = hdr_bytes, zpos = 0;
        while (zrem > 0) {
            uint64_t zc = zrem > 65536 ? 65536 : zrem;
            RingWriter_Write(&rw, zpos, zero_hdr, zc);
            zpos += zc; zrem -= zc;
        }
        free(zero_hdr);

        for (uint32_t i = 0; i < hdr.total_blocks; i++) bufs[i].dedup_ref = -1;

        WorkerData wd = {ht, bd, bm, hdr.total_blocks, (uint32_t)max_usz, NULL, bufs, total_orig, total_exp, (long)(threads * 8), 0, 0, 0, 0};
        g_work_idx = 0;
        g_write_idx = 0;
        g_read_idx = 0;
        advance_pre_read_window(&rr, bd, ht, hdr.total_blocks, 0, (long)(threads * 8));
        HANDLE* tids = (HANDLE*)malloc(threads * sizeof(HANDLE));
        for (int i = 0; i < threads; i++) tids[i] = CreateThread(NULL, 0, pre_worker, &wd, 0, NULL);

        size_t dedup_cap = 1024;
        while (dedup_cap < (size_t)hdr.total_blocks * 2) dedup_cap <<= 1;
        size_t dedup_mask = dedup_cap - 1;
        DedupSlot* dedup_tab = (DedupSlot*)calloc(dedup_cap, sizeof(DedupSlot));
        uint8_t* verify_buf = (uint8_t*)malloc((size_t)max_usz + 512);
        uint32_t dedup_blocks = 0;
        uint64_t dedup_bytes = 0;

        uint64_t cur = hdr_bytes, last_end = 0;
        uint64_t proc_orig_bytes = 0, last_sample_bytes = 0;
        double last_sample_time = 0.0, last_ui_time = -1.0, peak_speed_mbs = 0.0;
        LARGE_INTEGER t1, t2; QueryPerformanceCounter(&t1);
        char t_elap[16], t_eta[16], s1[32], s2[32];

        uint32_t orig_crc32 = 0;
        uint8_t* ref_cmp_buf = (uint8_t*)malloc((size_t)max_usz + 512);
        for (uint32_t b = 0; b < hdr.bundle_count; b++) {
            BundleMeta* m = &bm[b];
            if (m->original_offset > last_end) {
                uint64_t gap = m->original_offset - last_end, gpos = last_end;
                while (gap > 0) {
                    size_t gc = gap > RING_BATCH ? RING_BATCH : (size_t)gap;
                    const uint8_t* gp = RingReader_Get(&rr, gpos, gc);
                    if (!gp) break;
                    orig_crc32 = crc32_update(orig_crc32, gp, gc);
                    RingWriter_Write(&rw, cur, gp, gc);
                    cur += gc; gpos += gc; gap -= gc;
                }
            }
            {
                const uint8_t* hp = RingReader_Get(&rr, m->original_offset, m->payload_offset);
                if (hp) {
                    orig_crc32 = crc32_update(orig_crc32, hp, m->payload_offset);
                    RingWriter_Write(&rw, cur, hp, m->payload_offset);
                }
                cur += m->payload_offset;
            }

            uint64_t tr_start = m->original_offset + m->payload_offset;
            for (uint32_t k = 0; k < m->block_count; k++) {
                uint32_t idx = m->hint_idx + k;
                if (InterlockedCompareExchange(&bufs[idx].ready, 0, 0) == 0) {
                    sync_lock();
                    InterlockedIncrement(&g_waiters);
                    while (InterlockedCompareExchange(&bufs[idx].ready, 0, 0) == 0)
                        sync_wait();
                    InterlockedDecrement(&g_waiters);
                    sync_unlock();
                }

                int is_dup = 0;
                uint32_t match_ref = 0;
                uint64_t h64 = bufs[idx].hash64;
                if (bufs[idx].dedup_ref >= 0) {
                    is_dup = 1;
                    match_ref = (uint32_t)bufs[idx].dedup_ref;
                } else if (dedup_tab && bufs[idx].mem && ht[idx].usz > 0) {
                    size_t slot = (size_t)(h64 & dedup_mask);
                    while (dedup_tab[slot].hash64 != 0) {
                        if (dedup_tab[slot].hash64 == h64 && dedup_tab[slot].usz == ht[idx].usz) {
                            uint32_t r = dedup_tab[slot].ref_idx;
                            const uint8_t* r_ptr = NULL;
                            if (bd[r].file_off >= rr.win_start && bd[r].file_off + ht[r].csz <= rr.win_end) {
                                r_ptr = rr.buf + (size_t)(bd[r].file_off - rr.win_start);
                            } else if (ref_cmp_buf && RingReader_ReadAt(hIn, bd[r].file_off, ref_cmp_buf, ht[r].csz) && (rr.file_pos = UINT64_MAX, 1)) {
                                r_ptr = ref_cmp_buf;
                            }
                            if (r_ptr) {
                                if (ht[r].csz == ht[idx].csz && !memcmp(r_ptr, bd[idx].orig_c, ht[idx].csz) &&
                                    ((ht[r].hint == HINT_NONE) == (ht[idx].hint == HINT_NONE))) {
                                    is_dup = 1;
                                    match_ref = r;
                                    break;
                                } else if (verify_buf) {
                                    int ok_v = 0;
                                    if (ht[r].hint == HINT_NONE) {
                                        ok_v = !memcmp(r_ptr, bufs[idx].mem, ht[idx].usz);
                                    } else if (pLZ4_decompress_safe((const char*)r_ptr, (char*)verify_buf, (int)ht[r].csz, (int)ht[r].usz) == (int)ht[r].usz) {
                                        ok_v = !memcmp(verify_buf, bufs[idx].mem, ht[idx].usz);
                                    }
                                    if (ok_v) {
                                        is_dup = 1;
                                        match_ref = r;
                                        break;
                                    }
                                }
                            }
                        }
                        slot = (slot + 1) & dedup_mask;
                    }
                    if (!is_dup) {
                        dedup_tab[slot].hash64 = h64;
                        dedup_tab[slot].usz = ht[idx].usz;
                        dedup_tab[slot].ref_idx = idx;
                    }
                }

                if (is_dup) {
                    ht[idx].write_pos = ht[match_ref].write_pos;
                    if (bufs[idx].mem) { free(bufs[idx].mem); bufs[idx].mem = NULL; }
                    dedup_blocks++;
                    dedup_bytes += ht[idx].usz;
                } else {
                    ht[idx].write_pos = cur;
                    if (bufs[idx].mem) {
                        RingWriter_Write(&rw, cur, bufs[idx].mem, bufs[idx].size);
                        free(bufs[idx].mem); bufs[idx].mem = NULL;
                    }
                    cur += ht[idx].usz;
                }
                if (bd[idx].orig_c) {
                    orig_crc32 = crc32_update(orig_crc32, bd[idx].orig_c, ht[idx].csz);
                    free((void*)bd[idx].orig_c);
                    bd[idx].orig_c = NULL;
                }
                InterlockedExchange(&g_write_idx, (long)(idx + 1));
                advance_pre_read_window(&rr, bd, ht, hdr.total_blocks, (long)(idx + 1), (long)(threads * 8));
                notify_workers();
                tr_start += ht[idx].csz;
                proc_orig_bytes += ht[idx].csz;

                if ((idx & 63) == 0 || idx == hdr.total_blocks - 1) {
                    QueryPerformanceCounter(&t2);
                    double elapsed = (double)(t2.QuadPart - t1.QuadPart) / freq.QuadPart;
                    if (idx == hdr.total_blocks - 1 || elapsed - last_ui_time >= 0.25) {
                        last_ui_time = elapsed;
                        double blks = (double)(idx+1) / (elapsed > 1e-9 ? elapsed : 1);
                        double rem = (double)(hdr.total_blocks - (idx+1)) / (blks > 1e-9 ? blks : 1);
                        double dt = elapsed - last_sample_time;
                    if (dt >= 1.0) {
                        double inst_mbs = ((double)(proc_orig_bytes - last_sample_bytes) / (1024.0 * 1024.0)) / dt;
                        if (inst_mbs > peak_speed_mbs) peak_speed_mbs = inst_mbs;
                        last_sample_time = elapsed;
                        last_sample_bytes = proc_orig_bytes;
                    }
                    uint64_t cur_ram = 0;
                    get_process_ram(&cur_ram, NULL);
                    format_time(t_elap, elapsed); format_time(t_eta, rem);
                    format_size(s1, wd.total_original_size); format_size(s2, wd.total_expanded_size);
                        printf("\rPRE: %u/%u (%.1f%%) | %s < %s | %s < %s | %.1f blk/s | RAM: %.1f MB   ",
                               idx+1, hdr.total_blocks, (float)(idx+1)*100.0/hdr.total_blocks, s1, s2, t_elap, t_eta, blks,
                               cur_ram / (1024.0 * 1024.0));
                        fflush(stdout);
                    }
                }
            }
            uint64_t b_end = m->original_offset + m->original_size;
            if (b_end > tr_start) {
                uint64_t gap = b_end - tr_start, gpos = tr_start;
                while (gap > 0) {
                    size_t gc = gap > RING_BATCH ? RING_BATCH : (size_t)gap;
                    const uint8_t* gp = RingReader_Get(&rr, gpos, gc);
                    if (!gp) break;
                    orig_crc32 = crc32_update(orig_crc32, gp, gc);
                    RingWriter_Write(&rw, cur, gp, gc);
                    cur += gc; gpos += gc; gap -= gc;
                }
            }
            last_end = b_end;
        }
        if (file_sz > last_end) {
            uint64_t gap = file_sz - last_end, gpos = last_end;
            while (gap > 0) {
                size_t gc = gap > RING_BATCH ? RING_BATCH : (size_t)gap;
                const uint8_t* gp = RingReader_Get(&rr, gpos, gc);
                if (!gp) break;
                orig_crc32 = crc32_update(orig_crc32, gp, gc);
                RingWriter_Write(&rw, cur, gp, gc);
                cur += gc; gpos += gc; gap -= gc;
            }
        }
        hdr.orig_crc32 = orig_crc32;
        free(ref_cmp_buf);

        hdr.diff_table_offset = cur;
        uint64_t diff_bytes_written = 0;
        for (uint32_t i = 0; i < hdr.total_blocks; i++) {
            if (bufs[i].diff_mem) {
                ht[i].diff_pos = cur;
                RingWriter_Write(&rw, cur, bufs[i].diff_mem, bufs[i].csz);
                cur += bufs[i].csz;
                diff_bytes_written += bufs[i].csz;
                free(bufs[i].diff_mem);
                bufs[i].diff_mem = NULL;
            }
        }
        WaitForMultipleObjects((DWORD)threads, tids, TRUE, INFINITE); for (int i = 0; i < threads; i++) CloseHandle(tids[i]);
        BOOL rw_ok = RingWriter_Close(&rw);
        if (rw_ok && g_lz4_dll_name[0]) {
            SetFilePointer(hOut, 0, NULL, FILE_END);
            uint32_t dm = 0x4C5A3444u;
            if (!stream_write_exact(hOut, (const uint8_t*)&dm, 4) ||
                !stream_write_exact(hOut, (const uint8_t*)g_lz4_dll_name, 64)) rw_ok = FALSE;
        }
        if (rw_ok) {
            SetFilePointer(hOut, 0, NULL, FILE_BEGIN);
            if (!stream_write_exact(hOut, (const uint8_t*)&hdr, sizeof(PreHeader)) ||
                !stream_write_exact(hOut, (const uint8_t*)bm, (uint64_t)hdr.bundle_count * sizeof(BundleMeta)) ||
                !stream_write_exact(hOut, (const uint8_t*)ht, (uint64_t)hdr.total_blocks * sizeof(BlockHint))) rw_ok = FALSE;
        }
        if (!rw_ok || wd.oom_err) {
            printf("\n!! Error: I/O or OOM failure while writing .pre !!\n");
            CloseHandle(hOut); RingReader_Close(&rr); CloseHandle(hIn);
            free(dedup_tab); free(verify_buf); free(tids); free(ht); free(bd); free(bufs); free(bm);
            return 1;
        }

        QueryPerformanceCounter(&t2);
        double total_elapsed = (double)(t2.QuadPart - t1.QuadPart) / freq.QuadPart;
        format_time(t_elap, total_elapsed);

        uint32_t cnt_exact = 0, cnt_diff = 0, cnt_raw = 0;
        uint32_t cnt_def = 0, cnt_fast = 0, cnt_hc[13] = {0};
        uint64_t raw_bytes = 0;
        for (uint32_t i = 0; i < hdr.total_blocks; i++) {
            if (ht[i].hint == HINT_NONE) {
                cnt_raw++;
                raw_bytes += ht[i].csz;
            } else if (ht[i].hint == HINT_LZ4_DIFF) {
                cnt_diff++;
            } else {
                cnt_exact++;
                if (ht[i].hint == HINT_LZ4_DEF) cnt_def++;
                else if (ht[i].hint == HINT_LZ4_FAST) cnt_fast++;
                else if (ht[i].hint == HINT_LZ4_HC && ht[i].hint_val <= 12) cnt_hc[ht[i].hint_val]++;
            }
        }
        uint64_t orig_file_bytes = (uint64_t)szIn.QuadPart;
        uint64_t non_block_bytes = (orig_file_bytes >= wd.total_original_size) ? (orig_file_bytes - wd.total_original_size) : 0;
        uint64_t unexpanded_total = raw_bytes + non_block_bytes;
        uint64_t expanded_total = wd.total_expanded_size + non_block_bytes;
        uint64_t extra_diff_total = diff_bytes_written + hdr_bytes;
        double unexp_pct = orig_file_bytes > 0 ? (unexpanded_total * 100.0 / (double)orig_file_bytes) : 0.0;
        if (peak_speed_mbs <= 0.0 && total_elapsed > 1e-9)
            peak_speed_mbs = (orig_file_bytes / (1024.0 * 1024.0)) / total_elapsed;

        uint64_t peak_ram = 0;
        get_process_ram(NULL, &peak_ram);

        printf("\n\nStreams   : %u  (lz4-exact %u, lz4-diff %u, raw %u)\n", hdr.total_blocks, cnt_exact, cnt_diff, cnt_raw);
        printf("Original  : %" PRIu64 " bytes (%.1f MB)\n", orig_file_bytes, orig_file_bytes / (1024.0 * 1024.0));
        printf("Expanded  : %" PRIu64 " bytes (%.1f MB)\n", expanded_total, expanded_total / (1024.0 * 1024.0));
        printf("Unexpanded: %" PRIu64 " bytes (%.1f%% of original - raw/passthrough)\n", unexpanded_total, unexp_pct);
        if (dedup_blocks > 0)
            printf("Dedup     : %u blocks (%" PRIu64 " bytes / %.1f MB saved)\n", dedup_blocks, dedup_bytes, dedup_bytes / (1024.0 * 1024.0));
        printf("Extra diff: %" PRIu64 " bytes (lz4 diffs + metadata)\n", extra_diff_total);
        printf("Output    : %" PRIu64 " bytes (%.1f MB)\n", cur, cur / (1024.0 * 1024.0));
        printf("CRC32     : %08X\n", hdr.orig_crc32);
        printf("LZ4 lvls  : ");
        int first_lvl = 1;
        if (cnt_def > 0) { printf("default (x%u)", cnt_def); first_lvl = 0; }
        for (int l = 1; l <= 12; l++) {
            if (cnt_hc[l] > 0) {
                printf("%sHC-%d (x%u)", first_lvl ? "" : ", ", l, cnt_hc[l]);
                first_lvl = 0;
            }
        }
        if (cnt_fast > 0) { printf("%sfast (x%u)", first_lvl ? "" : ", ", cnt_fast); first_lvl = 0; }
        if (cnt_diff > 0) { printf("%sdiff (x%u)", first_lvl ? "" : ", ", cnt_diff); first_lvl = 0; }
        if (first_lvl) printf("none");
        printf("\n");
        printf("Peak RAM  : %.1f MB\n", peak_ram / (1024.0 * 1024.0));
        printf("Peak Speed: %.2f MB/s\n", peak_speed_mbs);
        printf("Total time: %s (%.1fs)\n", t_elap, total_elapsed);
        CloseHandle(hOut); RingReader_Close(&rr); CloseHandle(hIn);
        free(dedup_tab); free(verify_buf);
        free(tids); free(ht); free(bd); free(bufs); free(bm);
    }
    else if (strcmp(mode, "rec") == 0) {
        if (in_is_pipe || out_is_pipe) {
            HANDLE hIn = in_is_stdin ? GetStdHandle(STD_INPUT_HANDLE) : CreateFileA(input, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
            if (hIn == INVALID_HANDLE_VALUE) { fprintf(g_log, "!! Error opening input !!\n"); fflush(g_log); return 1; }
            uint32_t smagic = 0, sver = 0;
            if (!stream_read_exact(hIn, (uint8_t*)&smagic, 4) || !stream_read_exact(hIn, (uint8_t*)&sver, 4) || smagic != MAGIC_PRES) {
                fprintf(g_log, "!! Invalid stream .pre magic (expected PRES) !!\n");
                if (!in_is_stdin) CloseHandle(hIn);
                fflush(g_log);
                return 1;
            }
            HANDLE hOut = out_is_stdout ? GetStdHandle(STD_OUTPUT_HANDLE) : CreateFileA(output, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
            if (hOut == INVALID_HANDLE_VALUE) { fprintf(g_log, "!! Error creating output !!\n"); if (!in_is_stdin) CloseHandle(hIn); fflush(g_log); return 1; }
            if (!out_is_pipe) { fprintf(g_log, "Mode: %s (pipe) | Threads: %d\n", mode, threads); fflush(g_log); }
            g_pq_in = pipe_queue_start(hIn, 0); g_pq_out = pipe_queue_start(hOut, 1);
            int rc = run_rec_stream(hIn, hOut, threads);
            BOOL w_ok = pipe_queue_finish(g_pq_out); g_pq_out = NULL; pipe_queue_finish(g_pq_in); g_pq_in = NULL;
            if (!w_ok && rc == 0) rc = 1;
            fflush(g_log);
            fflush(stdout);
            FlushFileBuffers(hOut);
            CloseHandle(hOut);
            if (!in_is_stdin) CloseHandle(hIn);
            return rc;
        }
        HANDLE hIn = CreateFileA(input, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
        if (hIn == INVALID_HANDLE_VALUE) { printf("!! Error opening input !!\n"); return 1; }
        LARGE_INTEGER szIn; GetFileSizeEx(hIn, &szIn);
        uint64_t file_sz = (uint64_t)szIn.QuadPart;

        PreHeader hdr_rec;
        PreHeader* h = &hdr_rec;
        if (!RingReader_ReadAt(hIn, 0, (uint8_t*)h, sizeof(PreHeader)) || h->magic != MAGIC_PRE ||
            h->bundle_count > MAX_BUNDLES || h->total_blocks > MAX_BLOCKS) {
            printf("!! Invalid or corrupted .pre header !!\n"); CloseHandle(hIn); return 1;
        }
        if (!custom_dll && file_sz >= sizeof(PreHeader) + 68) {
            uint8_t df[68] = {0};
            if (RingReader_ReadAt(hIn, file_sz - 68, df, 68) && (*(uint32_t*)df) == 0x4C5A3444u && df[4]) {
                char sd[64] = {0}; memcpy(sd, df + 4, 63);
                if (!load_custom_lz4_dll(sd)) { printf("!! Error loading saved LZ4 DLL: %s !!\n", sd); CloseHandle(hIn); return 1; }
                printf("LZ4: External (%s) [auto]\n", g_lz4_dll_name);
            }
        }
        if (g_lz4_dll_name[0] == '\0') printf("LZ4: Internal 1.10.0\n");
        else if (custom_dll) printf("LZ4: External (%s)\n", g_lz4_dll_name);
        printf("Input: %s\n", input);

        BundleMeta* bm = (BundleMeta*)malloc((size_t)h->bundle_count * sizeof(BundleMeta));
        BlockHint* ht = (BlockHint*)malloc((size_t)h->total_blocks * sizeof(BlockHint));
        BlockData* bd = (BlockData*)calloc(h->total_blocks, sizeof(BlockData));
        BlockBuffer* bufs = (BlockBuffer*)calloc(h->total_blocks, sizeof(BlockBuffer));
        if (!bm || !ht || !bd || !bufs) { printf("!! Out of memory !!\n"); CloseHandle(hIn); return 1; }

        if (!RingReader_ReadAt(hIn, sizeof(PreHeader), (uint8_t*)bm, (size_t)h->bundle_count * sizeof(BundleMeta)) ||
            !RingReader_ReadAt(hIn, sizeof(PreHeader) + (uint64_t)h->bundle_count * sizeof(BundleMeta), (uint8_t*)ht, (size_t)h->total_blocks * sizeof(BlockHint))) {
            printf("!! Error reading .pre tables !!\n"); CloseHandle(hIn); return 1;
        }

        RingReader rr_rec;
        if (!RingReader_Init(&rr_rec, hIn, file_sz, RING_CAP)) { printf("!! Error initializing read ring buffer !!\n"); CloseHandle(hIn); return 1; }

        printf("Mode: %s | Threads: %d | Bundles: %u\n", mode, threads, h->bundle_count);
        HANDLE hOut = CreateFileA(output, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
        if (hOut == INVALID_HANDLE_VALUE) { printf("!! Error creating output !!\n"); return 1; }

        RingWriter rw;
        if (!RingWriter_Init(&rw, hOut, RING_CAP)) { printf("!! Error initializing ring buffer !!\n"); return 1; }

        uint32_t max_u = 0;
        for (uint32_t i = 0; i < h->total_blocks; i++) if (ht[i].usz > max_u) max_u = ht[i].usz;

        size_t rcap = 1024;
        while (rcap < (size_t)h->total_blocks * 2) rcap <<= 1;
        size_t rmask = rcap - 1;
        RecDedupSlot* rtab = (RecDedupSlot*)calloc(rcap, sizeof(RecDedupSlot));
        for (uint32_t i = 0; i < h->total_blocks; i++) {
            bufs[i].dedup_ref = -1;
            bufs[i].ref_count = 1;
            if (rtab && ht[i].diff_pos == 0 && ht[i].write_pos > 0) {
                size_t slot = (size_t)((ht[i].write_pos * 11400714819323198485ULL) & rmask);
                int found = 0;
                while (rtab[slot].write_pos != 0) {
                    if (rtab[slot].write_pos == ht[i].write_pos) {
                        uint32_t ref = rtab[slot].first_idx;
                        if (ht[ref].hint == ht[i].hint && ht[ref].hint_val == ht[i].hint_val &&
                            ht[ref].usz == ht[i].usz && ht[ref].csz == ht[i].csz && ht[ref].diff_pos == 0) {
                            bufs[i].dedup_ref = (int32_t)ref;
                            bufs[i].ref_count = 0;
                            bufs[ref].ref_count++;
                            found = 1;
                            break;
                        }
                    }
                    slot = (slot + 1) & rmask;
                }
                if (!found) {
                    rtab[slot].write_pos = ht[i].write_pos;
                    rtab[slot].first_idx = i;
                }
            }
        }
        free(rtab);

        WorkerData rwd = {ht, bd, bm, h->total_blocks, max_u, NULL, bufs, 0, 0, (long)(threads * 8), 0, 0, 0, 0};
        g_work_idx = 0;
        g_write_idx = 0;
        g_read_idx = 0;
        advance_rec_read_window(&rr_rec, hIn, bd, bufs, ht, h->total_blocks, 0, (long)(threads * 8));
        HANDLE* tids = (HANDLE*)malloc(threads * sizeof(HANDLE));
        for (int i = 0; i < threads; i++) tids[i] = CreateThread(NULL, 0, rec_worker, &rwd, 0, NULL);

        uint64_t src_p = sizeof(PreHeader) + (uint64_t)h->bundle_count * sizeof(BundleMeta) + (uint64_t)h->total_blocks * sizeof(BlockHint);
        uint64_t last_w = 0;
        uint64_t proc_out_bytes = 0, last_sample_bytes = 0;
        double last_sample_time = 0.0, last_ui_time = -1.0, peak_speed_mbs = 0.0;
        LARGE_INTEGER t1, t2; QueryPerformanceCounter(&t1);
        char t_elap[16], t_eta[16];

        uint32_t rec_crc32 = 0;
        for (uint32_t b = 0; b < h->bundle_count; b++) {
            BundleMeta* m = &bm[b];
            if (m->original_offset > last_w) {
                uint64_t gap = m->original_offset - last_w;
                while (gap > 0) {
                    size_t gc = gap > RING_BATCH ? RING_BATCH : (size_t)gap;
                    const uint8_t* gp = RingReader_Get(&rr_rec, src_p, gc);
                    if (!gp) break;
                    rec_crc32 = crc32_update(rec_crc32, gp, gc);
                    RingWriter_Write(&rw, last_w, gp, gc);
                    last_w += gc; src_p += gc; gap -= gc;
                }
            }
            {
                const uint8_t* hp = RingReader_Get(&rr_rec, src_p, m->payload_offset);
                if (hp) {
                    rec_crc32 = crc32_update(rec_crc32, hp, m->payload_offset);
                    RingWriter_Write(&rw, m->original_offset, hp, m->payload_offset);
                }
                src_p += m->payload_offset;
            }

            uint64_t tr_s = m->original_offset + m->payload_offset;
            for (uint32_t k = 0; k < m->block_count; k++) {
                uint32_t idx = m->hint_idx + k;
                advance_rec_read_window(&rr_rec, hIn, bd, bufs, ht, h->total_blocks, (long)idx, (long)(threads * 8));
                if (InterlockedCompareExchange(&bufs[idx].ready, 0, 0) == 0) {
                    sync_lock();
                    InterlockedIncrement(&g_waiters);
                    while (InterlockedCompareExchange(&bufs[idx].ready, 0, 0) == 0)
                        sync_wait();
                    InterlockedDecrement(&g_waiters);
                    sync_unlock();
                }
                uint32_t src_idx = (bufs[idx].dedup_ref >= 0) ? (uint32_t)bufs[idx].dedup_ref : idx;
                if (bufs[src_idx].mem) {
                    rec_crc32 = crc32_update(rec_crc32, bufs[src_idx].mem, bufs[src_idx].size);
                    RingWriter_Write(&rw, ht[idx].out_pos, bufs[src_idx].mem, bufs[src_idx].size);
                    if (bufs[src_idx].ref_count > 0) bufs[src_idx].ref_count--;
                    if (bufs[src_idx].ref_count == 0) { free(bufs[src_idx].mem); bufs[src_idx].mem = NULL; }
                }
                if (bd[idx].orig_c) { free((void*)bd[idx].orig_c); bd[idx].orig_c = NULL; }
                if (bufs[idx].diff_mem) { free(bufs[idx].diff_mem); bufs[idx].diff_mem = NULL; }
                InterlockedExchange(&g_write_idx, (long)(idx + 1));
                advance_rec_read_window(&rr_rec, hIn, bd, bufs, ht, h->total_blocks, (long)(idx + 1), (long)(threads * 8));
                notify_workers();
                if (ht[idx].write_pos == src_p) src_p += ht[idx].usz;
                tr_s += ht[idx].csz;
                proc_out_bytes += ht[idx].csz;

                if ((idx & 63) == 0 || idx == h->total_blocks - 1) {
                    QueryPerformanceCounter(&t2);
                    double elapsed = (double)(t2.QuadPart - t1.QuadPart) / freq.QuadPart;
                    if (idx == h->total_blocks - 1 || elapsed - last_ui_time >= 0.25) {
                        last_ui_time = elapsed;
                        double blks = (double)(idx+1) / (elapsed > 1e-9 ? elapsed : 1);
                        double rem = (double)(h->total_blocks - (idx+1)) / (blks > 1e-9 ? blks : 1);
                        double dt = elapsed - last_sample_time;
                    if (dt >= 1.0) {
                        double inst_mbs = ((double)(proc_out_bytes - last_sample_bytes) / (1024.0 * 1024.0)) / dt;
                        if (inst_mbs > peak_speed_mbs) peak_speed_mbs = inst_mbs;
                        last_sample_time = elapsed;
                        last_sample_bytes = proc_out_bytes;
                    }
                    uint64_t cur_ram = 0;
                    get_process_ram(&cur_ram, NULL);
                    format_time(t_elap, elapsed); format_time(t_eta, rem);
                        printf("\rREC: %u/%u (%.1f%%) | %s < %s | %.1f blk/s | RAM: %.1f MB   ",
                               idx+1, h->total_blocks, (float)(idx+1)*100.0/h->total_blocks, t_elap, t_eta, blks,
                               cur_ram / (1024.0 * 1024.0));
                        fflush(stdout);
                    }
                }
            }
            uint64_t b_e = m->original_offset + m->original_size;
            if (b_e > tr_s) {
                uint64_t gap = b_e - tr_s, wp = tr_s;
                while (gap > 0) {
                    size_t gc = gap > RING_BATCH ? RING_BATCH : (size_t)gap;
                    const uint8_t* gp = RingReader_Get(&rr_rec, src_p, gc);
                    if (!gp) break;
                    rec_crc32 = crc32_update(rec_crc32, gp, gc);
                    RingWriter_Write(&rw, wp, gp, gc);
                    wp += gc; src_p += gc; gap -= gc;
                }
            }
            last_w = b_e;
        }
        if (h->container_size > last_w) {
            uint64_t gap = h->container_size - last_w, wp = last_w;
            while (gap > 0) {
                size_t gc = gap > RING_BATCH ? RING_BATCH : (size_t)gap;
                const uint8_t* gp = RingReader_Get(&rr_rec, src_p, gc);
                if (!gp) break;
                rec_crc32 = crc32_update(rec_crc32, gp, gc);
                RingWriter_Write(&rw, wp, gp, gc);
                wp += gc; src_p += gc; gap -= gc;
            }
        }

        WaitForMultipleObjects((DWORD)threads, tids, TRUE, INFINITE); for (int i = 0; i < threads; i++) CloseHandle(tids[i]);
        RingWriter_Close(&rw);

        QueryPerformanceCounter(&t2);
        double total_elapsed = (double)(t2.QuadPart - t1.QuadPart) / freq.QuadPart;
        format_time(t_elap, total_elapsed);
        if (peak_speed_mbs <= 0.0 && total_elapsed > 1e-9)
            peak_speed_mbs = (h->container_size / (1024.0 * 1024.0)) / total_elapsed;

        uint64_t peak_ram = 0;
        get_process_ram(NULL, &peak_ram);

        printf("\n\nStreams   : %u\n", h->total_blocks);
        printf("Input     : %" PRIu64 " bytes (%.1f MB)\n", (uint64_t)szIn.QuadPart, (uint64_t)szIn.QuadPart / (1024.0 * 1024.0));
        printf("Output    : %" PRIu64 " bytes (%.1f MB)\n", h->container_size, h->container_size / (1024.0 * 1024.0));
        int crc_mismatch = (h->orig_crc32 != 0 && rec_crc32 != h->orig_crc32);
        if (crc_mismatch)
            printf("CRC32     : %08X (!! MISMATCH vs expected %08X !!)\n", rec_crc32, h->orig_crc32);
        else
            printf("CRC32     : %08X (OK - 100%% verified)\n", rec_crc32);
        printf("Peak RAM  : %.1f MB\n", peak_ram / (1024.0 * 1024.0));
        printf("Peak Speed: %.2f MB/s\n", peak_speed_mbs);
        printf("Total time: %s (%.1fs)\n", t_elap, total_elapsed);
        CloseHandle(hOut); RingReader_Close(&rr_rec); CloseHandle(hIn);
        free(tids); free(bufs); free(bd); free(ht); free(bm);
        if (crc_mismatch) return 1;
    }
    else { printf("Error: First argument must be 'pre' or 'rec'\n"); }
    return 0;
}



