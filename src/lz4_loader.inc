typedef int (*PFN_LZ4_decompress_safe)(const char* src, char* dst, int compressedSize, int dstCapacity);
typedef int (*PFN_LZ4_compress_default)(const char* src, char* dst, int srcSize, int dstCapacity);
typedef int (*PFN_LZ4_compress_HC)(const char* src, char* dst, int srcSize, int dstCapacity, int compressionLevel);
typedef int (*PFN_LZ4_compress_fast)(const char* src, char* dst, int srcSize, int dstCapacity, int acceleration);

static int fallback_LZ4_compress_fast(const char* src, char* dst, int srcSize, int dstCapacity, int acceleration) {
    (void)acceleration;
    return LZ4_compress_default(src, dst, srcSize, dstCapacity);
}

static PFN_LZ4_decompress_safe  pLZ4_decompress_safe  = LZ4_decompress_safe;
static PFN_LZ4_compress_default pLZ4_compress_default = LZ4_compress_default;
static PFN_LZ4_compress_HC      pLZ4_compress_HC      = LZ4_compress_HC;
static PFN_LZ4_compress_fast    pLZ4_compress_fast    = LZ4_compress_fast;
static HMODULE g_lz4_hmod = NULL;
static char    g_lz4_dll_name[64] = {0};

static const char* path_basename(const char* p) {
    const char* s1 = strrchr(p, '\\');
    const char* s2 = strrchr(p, '/');
    if (s1 && s1 + 1 > p) p = s1 + 1;
    if (s2 && s2 + 1 > p) p = s2 + 1;
    return p;
}

static BOOL load_custom_lz4_dll(const char* dll_path) {
    if (!dll_path || !dll_path[0]) return FALSE;
    HMODULE h = LoadLibraryA(dll_path);
    if (!h) {
        char exe_dir[MAX_PATH] = {0};
        DWORD n = GetModuleFileNameA(NULL, exe_dir, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            char* s1 = strrchr(exe_dir, '\\');
            char* s2 = strrchr(exe_dir, '/');
            char* cut = (s1 && (!s2 || s1 > s2)) ? s1 : s2;
            if (cut) {
                *(cut + 1) = '\0';
                strncat(exe_dir, path_basename(dll_path), MAX_PATH - strlen(exe_dir) - 1);
                h = LoadLibraryA(exe_dir);
            }
        }
    }
    if (!h) return FALSE;
    PFN_LZ4_decompress_safe  fn_dec  = (PFN_LZ4_decompress_safe)(void*)(uintptr_t)GetProcAddress(h, "LZ4_decompress_safe");
    PFN_LZ4_compress_default fn_def  = (PFN_LZ4_compress_default)(void*)(uintptr_t)GetProcAddress(h, "LZ4_compress_default");
    PFN_LZ4_compress_HC      fn_hc   = (PFN_LZ4_compress_HC)(void*)(uintptr_t)GetProcAddress(h, "LZ4_compress_HC");
    PFN_LZ4_compress_fast    fn_fast = (PFN_LZ4_compress_fast)(void*)(uintptr_t)GetProcAddress(h, "LZ4_compress_fast");
    if (!fn_dec || (!fn_def && !fn_hc)) { FreeLibrary(h); return FALSE; }
    pLZ4_decompress_safe  = fn_dec;
    pLZ4_compress_default = fn_def ? fn_def : LZ4_compress_default;
    pLZ4_compress_HC      = fn_hc ? fn_hc : LZ4_compress_HC;
    pLZ4_compress_fast    = fn_fast ? fn_fast : (fn_def ? fallback_LZ4_compress_fast : LZ4_compress_fast);
    if (g_lz4_hmod) FreeLibrary(g_lz4_hmod);
    g_lz4_hmod = h;
    memset(g_lz4_dll_name, 0, sizeof(g_lz4_dll_name));
    strncpy(g_lz4_dll_name, path_basename(dll_path), sizeof(g_lz4_dll_name) - 1);
    return TRUE;
}
