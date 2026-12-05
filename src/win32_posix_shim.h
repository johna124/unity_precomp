#ifndef WIN32_POSIX_SHIM_H
#define WIN32_POSIX_SHIM_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <limits.h>

#define WINAPI
#define TRUE  1
#define FALSE 0
#define MAX_PATH PATH_MAX
#define INFINITE 0xFFFFFFFFU
#define WAIT_OBJECT_0 0U
#define INVALID_FILE_ATTRIBUTES ((DWORD)-1)
#define FILE_ATTRIBUTE_NORMAL 0x80

#define GENERIC_READ  0x80000000U
#define GENERIC_WRITE 0x40000000U
#define FILE_SHARE_READ  1U
#define FILE_SHARE_WRITE 2U
#define OPEN_EXISTING 3U
#define CREATE_ALWAYS 2U
#define FILE_FLAG_SEQUENTIAL_SCAN 0x08000000U
#define FILE_BEGIN   SEEK_SET
#define FILE_CURRENT SEEK_CUR
#define FILE_END     SEEK_END

#define STD_INPUT_HANDLE  ((DWORD)-10)
#define STD_OUTPUT_HANDLE ((DWORD)-11)
#define STD_ERROR_HANDLE  ((DWORD)-12)

typedef void VOID;
typedef int BOOL;
typedef unsigned char BYTE;
typedef unsigned short WORD;
typedef unsigned int DWORD;
typedef unsigned int UINT;
typedef unsigned long ULONG;
typedef long LONG;
typedef int64_t LONGLONG;
typedef uint64_t ULONGLONG;
typedef size_t SIZE_T;
typedef void* LPVOID;
typedef const void* LPCVOID;
typedef void* PVOID;
typedef const char* LPCSTR;
typedef char* LPSTR;
typedef void* HMODULE;
typedef DWORD (WINAPI *LPTHREAD_START_ROUTINE)(LPVOID);
typedef struct { LONG LowPart; LONG HighPart; LONGLONG QuadPart; } LARGE_INTEGER;
typedef struct { DWORD dwNumberOfProcessors; } SYSTEM_INFO;
typedef pthread_mutex_t CRITICAL_SECTION;

typedef struct WinHandleObj {
    int kind;
    int fd;
    int close_fd;
    pthread_t tid;
    pthread_mutex_t mtx;
    pthread_cond_t cv;
    int manual_reset;
    int signaled;
} WinHandleObj;

typedef WinHandleObj* HANDLE;
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)

static inline HANDLE win_wrap_fd(int fd, int close_fd) {
    if (fd < 0) return INVALID_HANDLE_VALUE;
    WinHandleObj* h = (WinHandleObj*)calloc(1, sizeof(WinHandleObj));
    if (!h) { if (close_fd) close(fd); return INVALID_HANDLE_VALUE; }
    h->kind = 1; h->fd = fd; h->close_fd = close_fd;
    return h;
}

static inline HANDLE GetStdHandle(DWORD nStdHandle) {
    static WinHandleObj h_in  = { 1, STDIN_FILENO,  0, 0, PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0 };
    static WinHandleObj h_out = { 1, STDOUT_FILENO, 0, 0, PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0 };
    static WinHandleObj h_err = { 1, STDERR_FILENO, 0, 0, PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0 };
    if (nStdHandle == STD_INPUT_HANDLE)  return &h_in;
    if (nStdHandle == STD_OUTPUT_HANDLE) return &h_out;
    if (nStdHandle == STD_ERROR_HANDLE)  return &h_err;
    return INVALID_HANDLE_VALUE;
}

static inline HANDLE CreateFileA(LPCSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
                                 LPVOID lpSec, DWORD dwCreationDisposition, DWORD dwFlags, HANDLE hTpl) {
    (void)dwShareMode; (void)lpSec; (void)dwFlags; (void)hTpl;
    int flags = 0;
    if ((dwDesiredAccess & GENERIC_READ) && (dwDesiredAccess & GENERIC_WRITE)) flags = O_RDWR;
    else if (dwDesiredAccess & GENERIC_WRITE) flags = O_WRONLY;
    else flags = O_RDONLY;
    if (dwCreationDisposition == CREATE_ALWAYS) flags |= O_CREAT | O_TRUNC;
    int fd = open(lpFileName, flags, 0644);
    return win_wrap_fd(fd, 1);
}

static inline BOOL ReadFile(HANDLE hFile, LPVOID lpBuffer, DWORD nNumberOfBytesToRead, DWORD* lpNumberOfBytesRead, LPVOID lpOverlapped) {
    (void)lpOverlapped;
    if (!hFile || hFile == INVALID_HANDLE_VALUE || hFile->kind != 1) return FALSE;
    ssize_t r;
    do { r = read(hFile->fd, lpBuffer, (size_t)nNumberOfBytesToRead); } while (r < 0 && errno == EINTR);
    if (r < 0) { if (lpNumberOfBytesRead) *lpNumberOfBytesRead = 0; return FALSE; }
    if (lpNumberOfBytesRead) *lpNumberOfBytesRead = (DWORD)r;
    return TRUE;
}

static inline BOOL WriteFile(HANDLE hFile, LPCVOID lpBuffer, DWORD nNumberOfBytesToWrite, DWORD* lpNumberOfBytesWritten, LPVOID lpOverlapped) {
    (void)lpOverlapped;
    if (!hFile || hFile == INVALID_HANDLE_VALUE || hFile->kind != 1) return FALSE;
    ssize_t w;
    do { w = write(hFile->fd, lpBuffer, (size_t)nNumberOfBytesToWrite); } while (w < 0 && errno == EINTR);
    if (w < 0) { if (lpNumberOfBytesWritten) *lpNumberOfBytesWritten = 0; return FALSE; }
    if (lpNumberOfBytesWritten) *lpNumberOfBytesWritten = (DWORD)w;
    return TRUE;
}

static inline BOOL SetFilePointerEx(HANDLE hFile, LARGE_INTEGER liDistanceToMove, LARGE_INTEGER* lpNewFilePointer, DWORD dwMoveMethod) {
    if (!hFile || hFile == INVALID_HANDLE_VALUE || hFile->kind != 1) return FALSE;
    off_t res = lseek(hFile->fd, (off_t)liDistanceToMove.QuadPart, (int)dwMoveMethod);
    if (res == (off_t)-1) return FALSE;
    if (lpNewFilePointer) lpNewFilePointer->QuadPart = (LONGLONG)res;
    return TRUE;
}

static inline BOOL GetFileSizeEx(HANDLE hFile, LARGE_INTEGER* lpFileSize) {
    if (!hFile || hFile == INVALID_HANDLE_VALUE || hFile->kind != 1 || !lpFileSize) return FALSE;
    struct stat st;
    if (fstat(hFile->fd, &st) != 0) return FALSE;
    lpFileSize->QuadPart = (LONGLONG)st.st_size;
    return TRUE;
}

static inline DWORD GetFileAttributesA(LPCSTR lpFileName) {
    struct stat st;
    return (stat(lpFileName, &st) == 0) ? FILE_ATTRIBUTE_NORMAL : INVALID_FILE_ATTRIBUTES;
}

typedef struct { LPTHREAD_START_ROUTINE fn; LPVOID arg; } PosixThreadThunk;
static void* posix_thread_trampoline(void* p) {
    PosixThreadThunk* t = (PosixThreadThunk*)p;
    LPTHREAD_START_ROUTINE fn = t->fn;
    LPVOID arg = t->arg;
    free(t);
    fn(arg);
    return NULL;
}

static inline HANDLE CreateThread(LPVOID lpSec, SIZE_T dwStack, LPTHREAD_START_ROUTINE lpStartAddress, LPVOID lpParameter, DWORD dwFlags, DWORD* lpThreadId) {
    (void)lpSec; (void)dwStack; (void)dwFlags;
    if (lpThreadId) *lpThreadId = 0;
    WinHandleObj* h = (WinHandleObj*)calloc(1, sizeof(WinHandleObj));
    PosixThreadThunk* th = (PosixThreadThunk*)malloc(sizeof(PosixThreadThunk));
    if (!h || !th) { free(h); free(th); return NULL; }
    h->kind = 2; th->fn = lpStartAddress; th->arg = lpParameter;
    if (pthread_create(&h->tid, NULL, posix_thread_trampoline, th) != 0) {
        free(th); free(h); return NULL;
    }
    return h;
}

static inline HANDLE CreateEventA(LPVOID lpSec, BOOL bManualReset, BOOL bInitialState, LPCSTR lpName) {
    (void)lpSec; (void)lpName;
    WinHandleObj* h = (WinHandleObj*)calloc(1, sizeof(WinHandleObj));
    if (!h) return NULL;
    h->kind = 3; h->manual_reset = bManualReset ? 1 : 0; h->signaled = bInitialState ? 1 : 0;
    pthread_mutex_init(&h->mtx, NULL);
    pthread_cond_init(&h->cv, NULL);
    return h;
}

static inline BOOL SetEvent(HANDLE hEvent) {
    if (!hEvent || hEvent->kind != 3) return FALSE;
    pthread_mutex_lock(&hEvent->mtx);
    hEvent->signaled = 1;
    if (hEvent->manual_reset) pthread_cond_broadcast(&hEvent->cv);
    else pthread_cond_signal(&hEvent->cv);
    pthread_mutex_unlock(&hEvent->mtx);
    return TRUE;
}

static inline DWORD WaitForSingleObject(HANDLE hHandle, DWORD dwMilliseconds) {
    if (!hHandle || hHandle == INVALID_HANDLE_VALUE) return 0xFFFFFFFFU;
    if (hHandle->kind == 2) {
        pthread_join(hHandle->tid, NULL);
        hHandle->kind = 0;
        return WAIT_OBJECT_0;
    }
    if (hHandle->kind == 3) {
        pthread_mutex_lock(&hHandle->mtx);
        if (dwMilliseconds == INFINITE) {
            while (!hHandle->signaled) pthread_cond_wait(&hHandle->cv, &hHandle->mtx);
        } else if (!hHandle->signaled && dwMilliseconds > 0) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += dwMilliseconds / 1000;
            ts.tv_nsec += (long)(dwMilliseconds % 1000) * 1000000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            while (!hHandle->signaled) {
                if (pthread_cond_timedwait(&hHandle->cv, &hHandle->mtx, &ts) == ETIMEDOUT) break;
            }
        }
        DWORD res = hHandle->signaled ? WAIT_OBJECT_0 : 0x00000102U;
        if (hHandle->signaled && !hHandle->manual_reset) hHandle->signaled = 0;
        pthread_mutex_unlock(&hHandle->mtx);
        return res;
    }
    return WAIT_OBJECT_0;
}

static inline DWORD WaitForMultipleObjects(DWORD nCount, const HANDLE* lpHandles, BOOL bWaitAll, DWORD dwMilliseconds) {
    (void)bWaitAll; (void)dwMilliseconds;
    for (DWORD i = 0; i < nCount; i++) WaitForSingleObject(lpHandles[i], INFINITE);
    return WAIT_OBJECT_0;
}

static inline BOOL CloseHandle(HANDLE hObject) {
    if (!hObject || hObject == INVALID_HANDLE_VALUE) return FALSE;
    if (hObject->kind == 1) {
        if (!hObject->close_fd) return TRUE;
        if (hObject->fd >= 0) close(hObject->fd);
    } else if (hObject->kind == 2) pthread_join(hObject->tid, NULL);
    else if (hObject->kind == 3) { pthread_mutex_destroy(&hObject->mtx); pthread_cond_destroy(&hObject->cv); }
    free(hObject);
    return TRUE;
}

static inline void InitializeCriticalSection(CRITICAL_SECTION* cs) { pthread_mutex_init(cs, NULL); }
static inline void EnterCriticalSection(CRITICAL_SECTION* cs)      { pthread_mutex_lock(cs); }
static inline void LeaveCriticalSection(CRITICAL_SECTION* cs)      { pthread_mutex_unlock(cs); }
static inline void DeleteCriticalSection(CRITICAL_SECTION* cs)     { pthread_mutex_destroy(cs); }

static inline LONG InterlockedIncrement(volatile LONG* addend) { return __atomic_add_fetch(addend, 1, __ATOMIC_SEQ_CST); }
static inline LONG InterlockedDecrement(volatile LONG* addend) { return __atomic_sub_fetch(addend, 1, __ATOMIC_SEQ_CST); }
static inline LONG InterlockedExchange(volatile LONG* target, LONG val) { return __atomic_exchange_n(target, val, __ATOMIC_SEQ_CST); }
static inline LONG InterlockedCompareExchange(volatile LONG* dest, LONG exch, LONG comp) {
    __atomic_compare_exchange_n(dest, &comp, exch, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return comp;
}

static inline void Sleep(DWORD dwMilliseconds) {
    struct timespec ts;
    ts.tv_sec = (time_t)(dwMilliseconds / 1000U);
    ts.tv_nsec = (long)((dwMilliseconds % 1000U) * 1000000L);
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
}

static inline void GetSystemInfo(SYSTEM_INFO* lpSystemInfo) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    lpSystemInfo->dwNumberOfProcessors = (n > 0) ? (DWORD)n : 1U;
}

static inline BOOL QueryPerformanceFrequency(LARGE_INTEGER* lpFrequency) {
    lpFrequency->QuadPart = 1000000000LL;
    return TRUE;
}

static inline BOOL QueryPerformanceCounter(LARGE_INTEGER* lpPerformanceCount) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    lpPerformanceCount->QuadPart = (LONGLONG)ts.tv_sec * 1000000000LL + (LONGLONG)ts.tv_nsec;
    return TRUE;
}

static inline DWORD GetModuleFileNameA(HMODULE hModule, LPSTR lpFilename, DWORD nSize) {
    (void)hModule;
    if (!lpFilename || nSize == 0) return 0;
    ssize_t len = readlink("/proc/self/exe", lpFilename, (size_t)nSize - 1);
    if (len < 0) { lpFilename[0] = '\0'; return 0; }
    lpFilename[len] = '\0';
    return (DWORD)len;
}

static inline HMODULE GetModuleHandleA(LPCSTR lpModuleName) { (void)lpModuleName; return NULL; }
static inline HMODULE LoadLibraryA(LPCSTR lpLibFileName) {
    if (!lpLibFileName) return NULL;
    if (strcmp(lpLibFileName, "psapi.dll") == 0) return (HMODULE)(intptr_t)1;
    return dlopen(lpLibFileName, RTLD_NOW | RTLD_LOCAL);
}
static inline void* GetProcAddress(HMODULE hModule, LPCSTR lpProcName) {
    if (!hModule || hModule == (HMODULE)(intptr_t)1 || !lpProcName) return NULL;
    return dlsym(hModule, lpProcName);
}
static inline BOOL FreeLibrary(HMODULE hLibModule) {
    if (!hLibModule || hLibModule == (HMODULE)(intptr_t)1) return TRUE;
    return dlclose(hLibModule) == 0;
}

static inline HANDLE GetCurrentProcess(void) { return (HANDLE)(intptr_t)1; }

#define _O_BINARY 0
#define _fileno fileno
static inline int _setmode(int fd, int mode) { (void)fd; (void)mode; return 0; }

static inline BOOL FlushFileBuffers(HANDLE hFile) {
    if (!hFile || hFile == INVALID_HANDLE_VALUE || hFile->kind != 1) return FALSE;
    fsync(hFile->fd);
    return TRUE;
}

static inline DWORD SetFilePointer(HANDLE hFile, LONG lDistanceToMove, LONG* lpDistanceToMoveHigh, DWORD dwMoveMethod) {
    if (!hFile || hFile == INVALID_HANDLE_VALUE || hFile->kind != 1) return 0xFFFFFFFFU;
    uint64_t udist = (uint64_t)(uint32_t)lDistanceToMove;
    if (lpDistanceToMoveHigh) udist |= ((uint64_t)(uint32_t)(*lpDistanceToMoveHigh) << 32);
    else udist = (uint64_t)(int64_t)lDistanceToMove;
    off_t res = lseek(hFile->fd, (off_t)(int64_t)udist, (int)dwMoveMethod);
    if (res == (off_t)-1) return 0xFFFFFFFFU;
    if (lpDistanceToMoveHigh) *lpDistanceToMoveHigh = (LONG)((uint64_t)res >> 32);
    return (DWORD)(res & 0xFFFFFFFFULL);
}

#endif /* WIN32_POSIX_SHIM_H */
