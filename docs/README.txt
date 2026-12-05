             .__  __                                                             
 __ __  ____ |__|/  |_ ___.__. _____________   ____   ____  ____   _____ ______  
|  |  \/    \|  \   __<   |  | \____ \_  __ \_/ __ \_/ ___\/  _ \ /     \\____ \ 
|  |  /   |  \  ||  |  \___  | |  |_> >  | \/\  ___/\  \__(  <_> )  Y Y  \  |_> >
|____/|___|  /__||__|  / ____| |   __/|__|    \___  >\___  >____/|__|_|  /   __/ 
           \/          \/      |__|               \/     \/            \/|__| v2.1


================================================================================
 ITHILDIN / UNITY PRECOMP  v2.1 - Multithreaded UnityFS Stream Precompressor
================================================================================

1. OVERVIEW
-----------
Unity Precomp is a fast, multithreaded precompressor and bit-exact reconstructor
for Unity Engine `UnityFS` asset bundles (`.unity3d`, `.bundle`, `.assets`,
`.pak` containers embedding `UnityFS` headers).

It scans containers for `UnityFS` headers, parses their block directory tables
(supporting both header-inline and end-of-bundle directory layouts), expands
LZ4 and LZ4HC blocks into uncompressed data inside a `.pre` container so
external compressors (`zstd`, `xz`, `lzma2`, `7z`, `srep`, `lolz`) can achieve
maximum solid compression, and restores the exact original compressed blocks
bit-for-bit.


2. KEY FEATURES (v2.1)
--------------------------
  * True Multithreading (`-j N`):
    Parallel LZ4/LZ4HC decompression and multi-stage level probing
    (`LZ4_compress_default`, prioritized `LZ4_compress_HC` levels `1..12`, and
    `LZ4_compress_fast` accelerations `2..16`) with per-bundle HC level caching
    (`learned_hc_level`) so subsequent blocks match on the first probe.

  * Dual 32 MB Sliding Ring I/O (`RingReader` & `RingWriter` in 8 MB Bursts):
    Replaces `MapViewOfFile` page-fault thrashing and small disk calls with
    sequential 8 MB (`RING_BATCH`) `ReadFile` and `WriteFile` transfers inside
    32 MB (`RING_CAP`) buffers (`FILE_FLAG_SEQUENTIAL_SCAN`), keeping peak RAM
    under ~60 MB and minimizing kernel/Wine/POSIX I/O syscalls on HDDs and SSDs.

  * Built-In End-to-End CRC32 Integrity Verification:
    Computes an IEEE 802.3 CRC32 checksum of the entire input container during
    `pre`, embeds it in `PreHeader::orig_crc32`, and validates the restored
    container byte-for-byte during `rec` (`CRC32 : XXXXXXXX (OK - 100% verified)`).

  * Full `UnityFS` Layout Support:
    Supports UnityFS format versions `< 7` and `>= 7` (16-byte aligned headers
    and payloads) as well as end-of-bundle directory tables (`archiveFlags & 0x80`).

  * Safe Codec Filtering & Bit-Exact XOR Diff Fallback:
    Expands LZ4/LZ4HC blocks (`codec >= 1`) with 0-byte overhead whenever an
    exact compression match is found, and automatically stores a highly
    compressible sparse XOR residual (`HINT_LZ4_DIFF`) if a game used a custom
    or legacy `liblz4` build—guaranteeing 100% bit-exact MD5/SHA256 restoration
    while bounding worker RAM via a sliding window (`threads * 8` blocks).

  * Global Windowless Block Deduplication (`pre` & `rec`):
    Automatically detects identical blocks across all bundles in the container
    using a 64-bit FNV-1a hash table with exact byte-for-byte verification.
    Duplicate blocks share a single expanded payload in `.pre` (dramatically
    reducing intermediate size and boosting downstream `7z`/`lzma2`/`zstd`
    ratios) and skip redundant LZ4HC probing and recompression in both `pre`
    and `rec`.

  * Live RAM Telemetry & Detailed Post-Run Analytics:
    Displays real-time memory usage (`| RAM: ... MB`) during processing and
    prints a full breakdown on completion: `Streams` (exact/diff/raw),
    `Original`, `Expanded`, `Unexpanded`, `Dedup` savings, `Extra diff`,
    `Output`, `CRC32`, `LZ4 lvls` distribution, `Peak RAM`, `Peak Speed`, and
    `Total time`.

  * Multi-Platform Native Threading (Windows x64, WinXP x86 & Static Linux musl):
    Uses native Win32 threads (`CreateThread`) and dynamically resolved
    `SRWLOCK` / `CONDITION_VARIABLE` primitives (with automatic `CRITICAL_SECTION`
    fallback for Windows XP 32-bit, zero `libwinpthread` overhead) on Windows,
    and compiles as standalone static **Linux x64 / x86 (`musl`)** binaries via
    `src/win32_posix_shim.h` with dynamic `.so` library loading support.


3. USAGE & COMMAND-LINE OPTIONS
-------------------------------
  Syntax:
    unity_precomp <pre|rec|scan> <input|-> [output|-] [-dll file.dll|file.so] [-sig text|hex:..] [-j N] [-ssd]

  Commands:
    scan      Detect Unity engine version(s) and suggest matching liblz4 library
    pre       Scan container, expand LZ4/LZ4HC UnityFS blocks, and write `.pre`
              (or chunked `PRES` stream when `<input>`/`<output>` is `-` or a pipe)
    rec       Reconstruct exact original UnityFS container from `.pre` or `PRES` stream

  Options:
    -dll <file> Load external liblz4 DLL/.so (default: Internal 1.10.0; saved in .pre)
    -sig <val>  Custom 7-byte bundle signature (text or hex:11223344556677)
    -j <N>    Number of worker threads (default: auto-detected CPU cores)
    -ssd      Enable SSD/NVMe mode (bypasses the 8 MB intermediate coalesce
              buffer in RingWriter for direct low-latency writes)


4. EXAMPLES & FREEARC 0.67 INTEGRATION (ZERO TEMP FILES)
--------------------------------------------------------
  # Inspect Unity engine version and recommended LZ4 library:
  unity_precomp_win64.exe scan data.unity3d

  # Expand UnityFS bundles using 4 worker threads (Windows):
  unity_precomp_win64.exe pre data.unity3d data.pre -j 4
  unity_precomp_win64.exe pre data.unity3d data.pre -dll liblz4_v1.8.0.dll -j 4

  # Reconstruct original bundle bit-for-bit:
  unity_precomp_win64.exe rec data.pre data_restored.unity3d -j 4

  # Native Linux x64/x86 static binary usage:
  ./unity_precomp_linux64 pre data.unity3d data.pre -dll liblz4.so -j 4
  ./unity_precomp_linux64 rec data.pre data_restored.unity3d -j 4

  # Direct stdio pipe chaining (no intermediate .pre file on disk):
  unity_precomp_win64.exe pre - - -j 2 < data.unity3d | unity_precomp_win64.exe rec - - -j 2 > restored.unity3d

  # FreeArc 0.67 (`arc.ini`) pure-pipe configuration (no temp disk files):
  [External compressor:unity]
  header = 0
  packcmd   = unity_precomp_win64.exe pre <stdin> <stdout> -j 2
  unpackcmd = unity_precomp_win64.exe rec <stdin> <stdout> -j 2


5. SEE ALSO
-----------
  * TECHNICAL.md  : Binary specification of the Unity Precomp `.pre` / `PRES` formats.
  * changelog.txt : Version history and architectural changes (v2.0 -> v2.1).
================================================================================

