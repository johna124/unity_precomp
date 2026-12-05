typedef struct {
    uint64_t hash64;
    uint32_t usz;
    uint32_t csz;
    uint8_t  hint;
    uint8_t  hint_val;
    uint32_t global_id;
} FastHintEntry;

#define FAST_HINT_CAP 65536u
static FastHintEntry* g_fhint_tab = NULL;
static CRITICAL_SECTION g_fhint_cs;
static int g_fhint_init = 0;

static void fast_hint_reset(void) {
    if (!g_fhint_init) { InitializeCriticalSection(&g_fhint_cs); g_fhint_init = 1; }
    EnterCriticalSection(&g_fhint_cs);
    if (!g_fhint_tab) g_fhint_tab = (FastHintEntry*)calloc(FAST_HINT_CAP, sizeof(FastHintEntry));
    else memset(g_fhint_tab, 0, FAST_HINT_CAP * sizeof(FastHintEntry));
    LeaveCriticalSection(&g_fhint_cs);
}

static int fast_hint_lookup(uint64_t h64, uint32_t usz, uint32_t csz, uint8_t* out_hint, uint8_t* out_val, uint32_t* out_gid) {
    if (!g_fhint_init || !g_fhint_tab || h64 == 0) return 0;
    EnterCriticalSection(&g_fhint_cs);
    uint32_t slot = (uint32_t)(h64 & (FAST_HINT_CAP - 1));
    for (uint32_t step = 0; step < 8; step++) {
        FastHintEntry* e = &g_fhint_tab[(slot + step) & (FAST_HINT_CAP - 1)];
        if (e->hash64 == 0) break;
        if (e->hash64 == h64 && e->usz == usz && e->csz == csz) {
            *out_hint = e->hint; *out_val = e->hint_val; *out_gid = e->global_id;
            LeaveCriticalSection(&g_fhint_cs);
            return 1;
        }
    }
    LeaveCriticalSection(&g_fhint_cs);
    return 0;
}

static void fast_hint_insert(uint64_t h64, uint32_t usz, uint32_t csz, uint8_t hint, uint8_t val, uint32_t gid) {
    if (!g_fhint_init || h64 == 0 || hint == HINT_NONE || hint == HINT_LZ4_DIFF) return;
    EnterCriticalSection(&g_fhint_cs);
    uint32_t slot = (uint32_t)(h64 & (FAST_HINT_CAP - 1));
    for (uint32_t step = 0; step < 8; step++) {
        FastHintEntry* e = &g_fhint_tab[(slot + step) & (FAST_HINT_CAP - 1)];
        if (e->hash64 == 0 || (e->hash64 == h64 && e->usz == usz && e->csz == csz)) {
            e->hash64 = h64; e->usz = usz; e->csz = csz; e->hint = hint; e->hint_val = val; e->global_id = gid;
            break;
        }
    }
    LeaveCriticalSection(&g_fhint_cs);
}

#define STREAM_CACHE_MAX_BYTES (64ULL << 20)
#define STREAM_CACHE_SLOTS     16384u
typedef struct {
    uint32_t gid;
    uint32_t size;
    uint8_t* data;
} StreamCacheSlot;

static StreamCacheSlot g_scache[STREAM_CACHE_SLOTS];
static uint64_t g_scache_bytes = 0;
static uint32_t g_scache_head = 0, g_scache_tail = 0;

static void stream_cache_reset(void) {
    for (uint32_t i = 0; i < STREAM_CACHE_SLOTS; i++) {
        if (g_scache[i].data) { free(g_scache[i].data); g_scache[i].data = NULL; }
        g_scache[i].gid = 0; g_scache[i].size = 0;
    }
    g_scache_bytes = 0; g_scache_head = 0; g_scache_tail = 0;
}

static void stream_cache_put(uint32_t gid, const uint8_t* src, uint32_t size) {
    if (!src || size == 0 || size > (16u << 20)) return;
    while (g_scache_tail != g_scache_head &&
           (g_scache_bytes + size > STREAM_CACHE_MAX_BYTES || ((g_scache_head + 1) & (STREAM_CACHE_SLOTS - 1)) == g_scache_tail)) {
        StreamCacheSlot* old = &g_scache[g_scache_tail];
        if (old->data) { free(old->data); old->data = NULL; }
        g_scache_bytes -= old->size; old->size = 0; old->gid = 0;
        g_scache_tail = (g_scache_tail + 1) & (STREAM_CACHE_SLOTS - 1);
    }
    uint8_t* cp = (uint8_t*)malloc(size);
    if (!cp) return;
    memcpy(cp, src, size);
    StreamCacheSlot* s = &g_scache[g_scache_head];
    if (s->data) { free(s->data); g_scache_bytes -= s->size; }
    s->gid = gid; s->size = size; s->data = cp;
    g_scache_bytes += size;
    g_scache_head = (g_scache_head + 1) & (STREAM_CACHE_SLOTS - 1);
}

static const uint8_t* stream_cache_get(uint32_t gid, uint32_t* out_size) {
    uint32_t idx = g_scache_tail;
    while (idx != g_scache_head) {
        if (g_scache[idx].gid == gid && g_scache[idx].data) {
            if (out_size) *out_size = g_scache[idx].size;
            return g_scache[idx].data;
        }
        idx = (idx + 1) & (STREAM_CACHE_SLOTS - 1);
    }
    return NULL;
}
