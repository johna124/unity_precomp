typedef struct {
    char     engine_ver[64];
    char     player_ver[32];
    uint32_t format_ver;
    uint32_t bundles;
    uint64_t total_bytes;
} UnityVerStat;

static void suggest_lz4_for_unity(const char* ver, const char** out_primary, const char** out_alt, const char** out_era) {
    int major = 0, minor = 0;
    if (sscanf(ver, "%d.%d", &major, &minor) < 1) {
        *out_primary = "Internal 1.10.0";
#ifdef _WIN32
        *out_alt     = "liblz4_v1.9.4.dll / liblz4_v1.8.3.dll";
#else
        *out_alt     = "liblz4_v1.9.4.so / liblz4_v1.8.3.so";
#endif
        *out_era     = "Unknown Unity version";
        return;
    }
    if (major == 5 || major == 2017 || (major == 2018 && minor <= 2)) {
#ifdef _WIN32
        *out_primary = "liblz4_v1.8.0.dll";
        *out_alt     = "liblz4_v1.7.5.dll or liblz4_v1.8.3.dll";
#else
        *out_primary = "liblz4_v1.8.0.so";
        *out_alt     = "liblz4_v1.7.5.so or liblz4_v1.8.3.so";
#endif
        *out_era     = "Legacy Unity (5.x - 2018.2)";
    } else if (major == 2018 || major == 2019 || (major == 2020 && minor <= 2)) {
#ifdef _WIN32
        *out_primary = "liblz4_v1.8.3.dll";
        *out_alt     = "liblz4_v1.9.2.dll or liblz4_v1.8.0.dll";
#else
        *out_primary = "liblz4_v1.8.3.so";
        *out_alt     = "liblz4_v1.9.2.so or liblz4_v1.8.0.so";
#endif
        *out_era     = "Mid-era Unity (2018.3 - 2020.2)";
    } else {
        *out_primary = "Internal 1.10.0";
#ifdef _WIN32
        *out_alt     = "liblz4_v1.9.4.dll";
#else
        *out_alt     = "liblz4_v1.9.4.so";
#endif
        *out_era     = "Modern Unity (2020.3+ / 2021 / 2022 / Unity 6)";
    }
}

static BOOL find_local_dll_path(const char* dll_name, char* out_found, size_t cap) {
#ifdef _WIN32
    const char* dirs[] = { "", "libs\\", "a\\" };
#else
    const char* dirs[] = { "", "libs/", "a/" };
#endif
    char exe_dir[MAX_PATH] = {0};
    DWORD n = GetModuleFileNameA(NULL, exe_dir, MAX_PATH);
    char* cut = NULL;
    if (n > 0 && n < MAX_PATH) {
        char* s1 = strrchr(exe_dir, '\\'); char* s2 = strrchr(exe_dir, '/');
        cut = (s1 && (!s2 || s1 > s2)) ? s1 : s2;
        if (cut) *(cut + 1) = '\0';
    }
    for (int i = 0; i < 3; i++) {
        snprintf(out_found, cap, "%s%s", dirs[i], dll_name);
        if (GetFileAttributesA(out_found) != INVALID_FILE_ATTRIBUTES) return TRUE;
        if (cut) {
            snprintf(out_found, cap, "%s%s%s", exe_dir, dirs[i], dll_name);
            if (GetFileAttributesA(out_found) != INVALID_FILE_ATTRIBUTES) return TRUE;
        }
    }
    return FALSE;
}

static int run_scan_file(const char* input) {
    HANDLE hIn = CreateFileA(input, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (hIn == INVALID_HANDLE_VALUE) { printf("!! Error opening input: %s !!\n", input); return 1; }
    LARGE_INTEGER szIn = {0}; if (!GetFileSizeEx(hIn, &szIn)) { CloseHandle(hIn); return 1; }
    uint64_t file_sz = (uint64_t)szIn.QuadPart;

    RingReader rr;
    if (!RingReader_Init(&rr, hIn, file_sz, RING_CAP)) { printf("!! Error initializing ring buffer !!\n"); CloseHandle(hIn); return 1; }

    printf("Input: %s (%.1f MB)\nScanning for UnityFS bundles...\n\n", input, file_sz / (1024.0 * 1024.0));

    UnityVerStat stats[32];
    int stat_cnt = 0;
    uint32_t total_bundles = 0, lz4_blks = 0, lzma_blks = 0, raw_blks = 0;
    uint64_t total_bundle_bytes = 0, total_decomp_bytes = 0;
    uint64_t scan_pos = 0;

    while (scan_pos + 64 < file_sz) {
        uint64_t rem_scan = file_sz - scan_pos;
        size_t chunk_len = rem_scan > RING_BATCH ? RING_BATCH : (size_t)rem_scan;
        const uint8_t* win = RingReader_Get(&rr, scan_pos, chunk_len);
        if (!win) break;
        const uint8_t* f = (const uint8_t*)memmem_win(win, chunk_len, g_unity_sig, g_unity_sig_len);
        if (!f) {
            if (scan_pos + chunk_len >= file_sz || chunk_len <= 16) break;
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
        const char* pver = (const char*)p;
        while (p < hf_end && *p != '\0') p++;
        if (p >= hf_end) { scan_pos = off + 8; continue; }
        p++;
        const char* ever = (const char*)p;
        while (p < hf_end && *p != '\0') p++;
        if (p >= hf_end) { scan_pos = off + 8; continue; }
        p++;

        if (p + 20 > hf_end) { scan_pos = off + 8; continue; }
        uint64_t b_sz = read_u64_be(p); p += 8;
        uint32_t m_c = read_u32_be(p);
        uint32_t m_u = read_u32_be(p + 4);
        uint32_t aflags = read_u32_be(p + 8);
        p += 12;

        if (b_sz == 0 || b_sz > file_sz - off || m_u < 20 || m_c == 0 ||
            m_u > (64u << 20) || m_c > (64u << 20)) { scan_pos = off + 8; continue; }

        uint32_t hdr_end = (uint32_t)(p - hf);
        if (ver >= 7) hdr_end = (hdr_end + 15) & ~15u;
        if ((uint64_t)hdr_end + (uint64_t)m_c > b_sz) { scan_pos = off + 8; continue; }
        uint64_t meta_off = (aflags & 0x80) ? (off + b_sz - m_c) : (off + hdr_end);
        const uint8_t* meta_src = (m_c <= file_sz - meta_off) ? RingReader_Get(&rr, meta_off, m_c) : NULL;
        uint8_t* mu = meta_src ? (uint8_t*)malloc(m_u) : NULL;
        int mcodec = (aflags & 0x3F), mok = 0;
        if (mu) {
            if (mcodec == 0 && m_c == m_u) { memcpy(mu, meta_src, m_u); mok = 1; }
            else if (mcodec >= 1) mok = (pLZ4_decompress_safe((const char*)meta_src, (char*)mu, (int)m_c, (int)m_u) == (int)m_u);
            if (!mok && (aflags & 0x80)) {
                meta_off = off + hdr_end;
                meta_src = (meta_off + m_c <= file_sz) ? RingReader_Get(&rr, meta_off, m_c) : NULL;
                if (meta_src) mok = (pLZ4_decompress_safe((const char*)meta_src, (char*)mu, (int)m_c, (int)m_u) == (int)m_u);
            }
        }
        if (!mok || m_u < 20) { if (mu) free(mu); scan_pos = off + 8; continue; }

        uint32_t blk_cnt = read_u32_be(mu + 16);
        if (20ULL + (uint64_t)blk_cnt * 10ULL <= (uint64_t)m_u) {
            for (uint32_t k = 0; k < blk_cnt; k++) {
                uint32_t busz = read_u32_be(mu + 20 + k*10);
                uint16_t bflg = (uint16_t)((mu[20 + k*10 + 8] << 8) | mu[20 + k*10 + 9]);
                int bc = (bflg & 0x3F);
                total_decomp_bytes += busz;
                if (bc == 0) raw_blks++;
                else if (bc == 1) lzma_blks++;
                else lz4_blks++;
            }
        }
        free(mu);

        total_bundles++;
        total_bundle_bytes += b_sz;
        int idx = -1;
        for (int s = 0; s < stat_cnt; s++) {
            if (strcmp(stats[s].engine_ver, ever) == 0 && stats[s].format_ver == ver) { idx = s; break; }
        }
        if (idx < 0 && stat_cnt < 32) {
            idx = stat_cnt++;
            memset(&stats[idx], 0, sizeof(UnityVerStat));
            strncpy(stats[idx].engine_ver, ever, 63);
            strncpy(stats[idx].player_ver, pver, 31);
            stats[idx].format_ver = ver;
        }
        if (idx >= 0) {
            stats[idx].bundles++;
            stats[idx].total_bytes += b_sz;
        }
        scan_pos = off + b_sz;
    }

    RingReader_Close(&rr);

    if (total_bundles == 0 && !g_unity_sig_custom) {
        LARGE_INTEGER zoff; zoff.QuadPart = 0;
        SetFilePointerEx(hIn, zoff, NULL, FILE_BEGIN);
        RingReader rr2;
        if (RingReader_Init(&rr2, hIn, file_sz, RING_CAP)) {
            size_t probe = file_sz > (1u << 20) ? (1u << 20) : (size_t)file_sz;
            const uint8_t* pbuf = RingReader_Get(&rr2, 0, probe);
            if (pbuf && probe >= 32) {
                for (size_t i = 0; i + 24 < probe; i++) {
                    if (pbuf[i+7] == 0 && pbuf[i+8] == 0 && pbuf[i+9] == 0 && pbuf[i+10] == 0 &&
                        (pbuf[i+11] >= 6 && pbuf[i+11] <= 8) &&
                        (memcmp(pbuf+i+12, "5.", 2) == 0 || memcmp(pbuf+i+12, "201", 3) == 0 ||
                         memcmp(pbuf+i+12, "202", 3) == 0 || memcmp(pbuf+i+12, "6000.", 5) == 0)) {
                        printf("Custom Signature Detected at 0x%" PRIX64 ": hex:%02X%02X%02X%02X%02X%02X%02X\n",
                               (uint64_t)i, pbuf[i], pbuf[i+1], pbuf[i+2], pbuf[i+3], pbuf[i+4], pbuf[i+5], pbuf[i+6]);
                        printf("Tip: Use -sig hex:%02X%02X%02X%02X%02X%02X%02X with scan / pre\n",
                               pbuf[i], pbuf[i+1], pbuf[i+2], pbuf[i+3], pbuf[i+4], pbuf[i+5], pbuf[i+6]);
                        RingReader_Close(&rr2);
                        CloseHandle(hIn);
                        return 0;
                    }
                }
                for (int xk = 1; xk <= 255; xk++) {
                    uint8_t xsig[8];
                    for (int b = 0; b < 8; b++) xsig[b] = (uint8_t)("UnityFS"[b] ^ xk);
                    const uint8_t* xf = (const uint8_t*)memmem_win(pbuf, probe, xsig, 8);
                    if (xf) {
                        size_t xoff = (size_t)(xf - pbuf);
                        char xver[64] = {0};
                        size_t k = xoff + 12, o = 0;
                        while (k < probe && o < 63) {
                            uint8_t ch = (uint8_t)(pbuf[k++] ^ xk);
                            if (ch == 0) break;
                            xver[o++] = (char)ch;
                        }
                        const char *pri = NULL, *alt = NULL, *era = NULL;
                        suggest_lz4_for_unity(xver, &pri, &alt, &era);
                        printf("Obfuscated UnityFS Header Detected (1-byte XOR)!\n");
                        printf("  Offset       : 0x%" PRIX64 "\n", (uint64_t)xoff);
                        printf("  XOR Key      : 0x%02X\n", xk);
                        printf("  Unity Version: %s (%s)\n", xver[0] ? xver : "unknown", era);
                        printf("  Suggested LZ4: %s (alt: %s)\n", pri, alt);
                        RingReader_Close(&rr2);
                        CloseHandle(hIn);
                        return 0;
                    }
                }
            }
            RingReader_Close(&rr2);
        }
    }
    CloseHandle(hIn);
    if (total_bundles == 0) {
        printf("Result : No UnityFS bundles found.\n");
        return 0;
    }

    printf("Bundles: %u (%.1f MB compressed -> %.1f MB unpacked blocks)\n",
           total_bundles, total_bundle_bytes / (1024.0 * 1024.0), total_decomp_bytes / (1024.0 * 1024.0));
    printf("Blocks : %u total (LZ4/LZ4HC: %u, LZMA: %u, Raw: %u)\n\n",
           lz4_blks + lzma_blks + raw_blks, lz4_blks, lzma_blks, raw_blks);

    printf("Detected Unity Versions:\n");
    for (int s = 0; s < stat_cnt; s++) {
        const char *pri = NULL, *alt = NULL, *era = NULL;
        suggest_lz4_for_unity(stats[s].engine_ver, &pri, &alt, &era);
        printf("  - Unity %-14s (UnityFS v%u | %u bundle%s | %.1f MB)\n",
               stats[s].engine_ver, stats[s].format_ver, stats[s].bundles,
               stats[s].bundles == 1 ? "" : "s", stats[s].total_bytes / (1024.0 * 1024.0));
        printf("    Era          : %s\n", era);
        printf("    Suggested LZ4: %s (alt: %s)\n", pri, alt);
        if (strncmp(pri, "liblz4", 6) == 0) {
            char found_path[MAX_PATH] = {0};
            if (find_local_dll_path(pri, found_path, sizeof(found_path))) {
                printf("    Local DLL    : Found at %s -> use: -dll %s\n", found_path, found_path);
            }
        }
    }
    if (lzma_blks > 0 && lz4_blks == 0) {
        printf("\nNote: Blocks use LZMA (not LZ4). Unity Precomp expands LZ4/LZ4HC blocks.\n");
    }
    return 0;
}
