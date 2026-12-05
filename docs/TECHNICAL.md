# Ithildin / Unity Precomp v2.1 — Technical Architecture & Binary Format Specification

## 1. Container Layout (`.pre` Format)

Unity Precomp stores a monolithic `.pre` file containing the global header, bundle descriptors, per-block reconstruction hints, the expanded container stream with non-bundle gaps preserved verbatim, an optional `LZ4D` library footer, and the trailing XOR diff table:

```text
+-----------------------------------------------------------------------+
| PreHeader (32 bytes)                                                  |
|   magic = 0x50524546 ("PREF"), bundle_count, total_blocks,            |
|   orig_crc32, container_size (uint64_t), diff_table_offset (uint64_t) |
+-----------------------------------------------------------------------+
| BundleMeta[0 .. bundle_count - 1] (48 bytes per entry)                |
+-----------------------------------------------------------------------+
| BlockHint[0 .. total_blocks - 1] (44 bytes per entry)                 |
+-----------------------------------------------------------------------+
| Expanded Payload Stream                                               |
|   -> Inter-bundle raw gaps preserved verbatim                         |
|   -> UnityFS bundle headers preserved verbatim                        |
|   -> Expanded uncompressed blocks (LZ4/LZ4HC) or verbatim raw blocks  |
|   -> Bundle trailing padding / directory tables preserved verbatim    |
+-----------------------------------------------------------------------+
| Optional External Library Footer (68 bytes, present when -dll used)   |
|   magic = 0x4C5A3444 ("LZ4D") + 64-byte null-padded library basename  |
+-----------------------------------------------------------------------+
| Trailing XOR Diff Table (starts at diff_table_offset)                 |
|   -> Sparse XOR residuals (orig_c ^ hc9) only for HINT_LZ4_DIFF (4)   |
+-----------------------------------------------------------------------+
```

---

## 2. Binary Structures

### 2.1 `PreHeader` (32 Bytes)
```c
typedef struct {
    uint32_t magic;             // +0x00: 0x50524546 ("PREF")
    uint32_t bundle_count;      // +0x04: Number of UnityFS bundles indexed
    uint32_t total_blocks;      // +0x08: Total BlockHint entries
    uint32_t orig_crc32;        // +0x0C: IEEE 802.3 CRC32 checksum of original file
    uint64_t container_size;    // +0x10: Exact byte size of original input file
    uint64_t diff_table_offset; // +0x18: Byte offset of trailing XOR diff table
} PreHeader;
```

### 2.2 `BundleMeta` (48 Bytes)
```c
typedef struct {
    uint64_t original_offset; // +0x00: Bundle start offset in original file
    uint64_t original_size;   // +0x08: Total byte size of UnityFS bundle
    uint32_t meta_c_size;     // +0x10: Compressed directory size
    uint32_t meta_u_size;     // +0x14: Uncompressed directory size
    uint32_t meta_offset;     // +0x18: Directory offset
    uint32_t payload_offset;  // +0x1C: Relative offset to block payload region
    uint32_t block_count;     // +0x20: Number of blocks inside this bundle
    uint32_t hint_idx;        // +0x24: Starting index in BlockHint[]
    uint32_t header_version;  // +0x28: UnityFS format version
    volatile long learned_hc_level; // +0x2C: Runtime per-bundle HC level cache
} BundleMeta;
```

### 2.3 `BlockHint` (44 Bytes)
```c
typedef struct {
    uint32_t usz;        // +0x00: Uncompressed block size (or csz if passthrough)
    uint32_t csz;        // +0x04: Original compressed block size in UnityFS
    uint16_t flags;      // +0x08: UnityFS block flags (low 6 bits = codec ID)
    uint8_t  hint;       // +0x0A: 0=NONE, 1=LZ4_DEF, 2=LZ4_HC, 3=LZ4_FAST, 4=LZ4_DIFF
    uint8_t  hint_val;   // +0x0B: HC level (1..12), fast accel (2..16), or 9 for DIFF
    uint32_t bundle_idx; // +0x0C: Parent bundle index
    uint64_t write_pos;  // +0x10: Byte offset of expanded block inside .pre
    uint64_t out_pos;    // +0x18: Exact target byte offset in reconstructed file
    uint64_t diff_pos;   // +0x20: Byte offset of XOR diff patch in .pre (when hint == 4)
} BlockHint;
```

---

## 3. `UnityFS` Header & Directory Layout Parsing

1. **Signature & Header:** Scans for `"UnityFS\0"` (`7` bytes) followed by big-endian `version` (`uint32_t`), two null-terminated version strings (`unityVersion`, `unityRevision`), `bundleSize` (`uint64_t BE`), `compressedBlocksInfoSize` (`uint32_t BE`), `uncompressedBlocksInfoSize` (`uint32_t BE`), and `archiveFlags` (`uint32_t BE`).
2. **Version 7+ Alignment:** When `version >= 7`, header boundaries and inline metadata ends are rounded up to 16-byte boundaries (`(off + 15) & ~15u`).
3. **Directory Placement (`archiveFlags & 0x80`):**
   * When `(archiveFlags & 0x80) == 0`: directory sits immediately after the header (`off + hdr_end`), and block payloads start after the aligned directory.
   * When `(archiveFlags & 0x80) != 0`: directory sits at the end of the bundle (`off + bundleSize - meta_c_size`), and block payloads start immediately at `off + hdr_end`.

---

## 4. Dual 32 MB Streaming I/O (`RingReader` & `RingWriter`) & Cross-Platform Sync

To eliminate `MapViewOfFile` page-fault overhead and minimize kernel/Wine/POSIX IPC syscalls on both mechanical HDDs and SSDs:
* **32 MB Sliding `RingReader` (8 MB Sequential Bursts):** Both `pre` and `rec` open input files with `FILE_FLAG_SEQUENTIAL_SCAN` (mapped to `posix_fadvise(..., POSIX_FADV_SEQUENTIAL)` on Linux) and stream data through `RingReader` in `8 MB` (`RING_BATCH`) `ReadFile` transfers inside a `32 MB` (`RING_CAP`) buffer, bounding input RAM regardless of container size. In-flight worker blocks receive isolated per-block copies so sliding window shifts never race with concurrent workers.
* **8 MB Coalesced `RingWriter`:** Contiguous output writes are buffered and flushed sequentially in `8 MB` (`RING_BATCH`) `WriteFile` bursts, keeping peak RAM around ~56–58 MB.
* **Native Win32 & POSIX (`win32_posix_shim.h`) Threading:** On Windows, worker threads use native `CreateThread` and dynamically resolved `AcquireSRWLockExclusive` / `SleepConditionVariableSRW` / `WakeAllConditionVariable` primitives (with automatic `CRITICAL_SECTION` fallback on Windows XP 32-bit, zero `libwinpthread` overhead) gated by atomic `g_waiters > 0`. On Linux x64/x86 (`musl`), `win32_posix_shim.h` maps these primitives directly onto `pthread_mutex_t`, `pthread_cond_t` (`CLOCK_MONOTONIC`), and POSIX `pread`/`pwrite` descriptors, paired with a `64 KB` `stdout` buffer flushed every `250 ms`.

---

## 5. Global Windowless Block Deduplication & Runtime Telemetry

1. **End-to-End IEEE 802.3 CRC32 Checksum (`pre` & `rec`):**
   * During `pre`, every input byte (inter-bundle gaps, headers, and compressed blocks) is fed into a 256-entry IEEE 802.3 CRC32 accumulator and written to `PreHeader::orig_crc32`.
   * During `rec`, all reconstructed output bytes are checksummed incrementally and verified against `PreHeader::orig_crc32` upon completion.

2. **Stream-Level Expanded Payload Deduplication (`.pre` Output):**
   * During sequential stream emission, unique expanded blocks are indexed by `(hash64, usz)` with byte-for-byte verification (`memcmp`).
   * Duplicate blocks point `BlockHint::write_pos` to the existing expanded payload offset inside `.pre` without emitting duplicate bytes or advancing `cur`, while retaining their own `out_pos`, `hint`, `hint_val`, and `diff_pos` for bit-exact restoration.

3. **Reference-Counted Recompression Cache (`rec`):**
   * Before spawning `rec_worker` threads, blocks sharing identical `(write_pos, hint, hint_val, usz, csz)` with `diff_pos == 0` are linked to a single primary block (`dedup_ref`) with reference counting (`ref_count`), eliminating redundant `LZ4_compress_HC` recompression during reconstruction.

4. **Cross-Platform Telemetry:**
   * Real-time and peak RAM metrics dynamically resolve `K32GetProcessMemoryInfo` / `GetProcessMemoryInfo` (`psapi.dll`) on Windows x64, Windows XP 32-bit, and Wine (and `/proc/self/statm` on Linux), tracking resident memory monotonically while `Peak Speed` samples completed `>= 1.0 s` throughput windows.

---

## 6. Streaming Pipe Wire Format (`PRES`) & Async `PipeQueue`

When invoked with `-` (`stdin`/`stdout`) or `\\.\pipe\...`, Unity Precomp switches to a self-delimiting chunked stream protocol (`PRES`) requiring zero temporary files:

1. **Stream Header (8 Bytes):** `magic = 0x50524553` (`"PRES"`), `version = 1` (`uint32_t`).
2. **Stream Chunks:**
   * `SCHUNK_GAP (1)`: `uint64_t len` followed by `len` raw passthrough bytes.
   * `SCHUNK_BUNDLE (2)`: `uint64_t b_sz`, `uint32_t payload_rel`, `uint32_t blk_cnt`, `hdr_bytes[payload_rel]`, `StreamBlockInfo[blk_cnt]`, per-block expanded payloads / XOR diffs, and trailing bytes (`b_sz - bp`).
   * `SCHUNK_END (3)`: `uint64_t orig_size`, `uint32_t bundle_cnt`, `uint32_t total_blks`, and `uint32_t orig_crc32` (verified byte-for-byte by `run_rec_stream`).
   * `SCHUNK_DLL (4)`: `uint32_t name_len` followed by the external `liblz4` basename string.
3. **Decoupled Async `PipeQueue` (`pipe_queue.inc`):** Dedicated background reader and writer threads backed by circular RAM queues decouple `ReadFile` and `WriteFile` from worker bursts, preventing synchronous pipe deadlocks with external archivers such as FreeArc 0.67 (`<stdin>` / `<stdout>`).

---

## 7. Dynamic External `liblz4` Library Loader (`lz4_loader.inc`)

By default, Unity Precomp uses its statically compiled **LZ4 1.10.0** engine (`LZ4: Internal 1.10.0`). Passing `-dll <file.dll|file.so>` loads `LZ4_decompress_safe`, `LZ4_compress_default`, `LZ4_compress_HC`, and `LZ4_compress_fast` dynamically via `LoadLibraryA`/`GetProcAddress` on Windows or `dlopen`/`dlsym` via `win32_posix_shim.h` on Linux (`LZ4: External (<lib>)`) to achieve zero-diff matching on older Unity titles. The library basename is recorded in a 68-byte `LZ4D` footer (`0x4C5A3444` + 64-byte name) in `.pre` files and `SCHUNK_DLL (4)` in `PRES` pipes so `rec` loads it automatically.

---

## 8. Unity Engine Version Scanner (`unity_scan.inc`)

The `scan <file>` command performs a zero-payload-decompression pass using the 32 MB `RingReader`, parsing `UnityFS` header strings (`player_version`, `engine_version`) and compressed block tables to classify the title into legacy (`5.x–2018.2` -> `liblz4_v1.8.0.dll`), mid-era (`2018.3–2020.2` -> `liblz4_v1.8.3.dll`), or modern (`2020.3+` / `Unity 6` -> `Internal 1.10.0`).

---

## 9. Custom Signatures (`-sig`) & Obfuscated Header Probe

The `-sig <text|hex:...>` flag overrides the default 7-byte `UnityFS` magic during `scan` and `pre` while keeping original bundle header bytes verbatim in `hdr_bytes` for lossless `rec`. When `scan` finds no standard `UnityFS` signature, it probes the first 1 MB for structural `UnityFS` version/string patterns and single-byte XOR keys (`0x01..0xFF`).

