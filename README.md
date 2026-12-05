<h1 align="center">Ithildin — Unity AssetBundle Precompressor</h1>

<p align="center">
  <strong>High-performance, lossless UnityFS AssetBundle precompressor &amp; deduplicator designed for game archiving and FreeArc pipelines.</strong>
</p>

<p align="center">
  <img src="https://img.shields.io/badge/Version-2.1-blue" alt="Version 2.1">
  <img src="https://img.shields.io/badge/Platform-Cross--Platform-lightgrey" alt="Platform">
  <img src="https://img.shields.io/badge/Language-C11-orange" alt="Language C11">
  <img src="https://img.shields.io/badge/License-GPLv3%20%2B%20GFDL-green" alt="License">
</p>

---
<p align="center">
<img src="assets/logo.avif" height="320">
</p>

## Overview

**Ithildin** (`unity_precomp`) is a standalone C11 command-line tool that scans game archives or raw files for embedded **UnityFS AssetBundles**, decompresses their internal LZ4/LZ4HC blocks into an uncompressed intermediate stream, deduplicates identical blocks across bundles, and stores exact byte-level diff patches (`XOR`) so the original file can be **bit-for-bit reconstructed** later.

By exposing uncompressed Unity assets to downstream compressors like **FreeArc**, **Zstandard**, **LZMA2**, or **LOLZ**, Ithildin dramatically improves compression ratios on Unity games while maintaining **100% lossless byte-exact restoration** (verified via CRC32).

---

## Repository Layout

```text
Ithildin/
├── src/
│   ├── unity_engine.c          # Core engine: bundle parsing, multi-threading, pipe & file modes
│   ├── unity_scan.inc          # Fast bundle scanner & metadata analyzer
│   ├── ring_io.inc             # Buffered ring reader/writer I/O layer
│   ├── pipe_queue.inc          # Lock-free / threaded pipe queue for streaming mode
│   ├── dedup_fast.inc          # FNV-1a 64-bit hash table & sliding stream block cache
│   ├── lz4_loader.inc          # Built-in LZ4 / LZ4HC codec + dynamic DLL/.so loader
│   ├── crc32.inc               # Hardware/table-accelerated CRC32 verification
│   └── win32_posix_shim.h      # Win32-to-POSIX compatibility shim for static Linux musl builds
├── libs_lz4/                   # External liblz4 shared libraries (.dll / .so)
├── assets/                     # Assets folder    
│   ├── ithildin_page1.avif     # Comic part 1/2
│   ├── ithildin_page2.avif     # Comic part 2/2
│   ├── logo.avif               # Logo README.md
│   └── lore.txt                # Just some lore
├── docs/
│   ├── changelog.txt           # Version history (v1.0 -> v2.1)
│   ├── README.txt              # Plain-text quick reference manual
│   └── TECHNICAL.md            # Binary .pre / .pres format specification
├── Makefile                    # Cross-platform build system (Windows x64/XP & Linux musl x64/x86)
├── build_lz4_libs.sh           # Helper script to fetch & build static musl liblz4 .so libraries
└── LICENSE                     # GNU General Public License v3.0 and GNU Free Documentation License
```

---

## Key Features (v2.1)

* **Bit-Exact Lossless Reconstruction:** Generates compact XOR diff tables for recompressed blocks whose byte output differs slightly across LZ4 implementations, guaranteeing an identical CRC32 checksum upon restoration.
* **External `liblz4` Libraries (`-dll`):** Dynamically loads external `liblz4` shared libraries (`.dll` on Windows, `.so` on Linux) specified by the user (e.g., from `libs_lz4/`) to match specific game LZ4 compression levels with near-zero diff overhead.
* **FreeArc Stdio Pipe Streaming (`pre` / `rec` with `-`):** Supports direct `stdin`/`stdout` streaming using the custom `PRES` chunked framing protocol (`SCHUNK_GAP`, `SCHUNK_BUNDLE`, `SCHUNK_END`, `SCHUNK_DLL`), eliminating temporary disk files during FreeArc archiving.
* **Hardened Security & Stability:** Full C11/UBSan/ASan audit eliminating integer overflows on malformed headers, out-of-bounds buffer reads, OOM worker deadlocks, and POSIX pipe partial-write bugs.
* **Cross-Platform & Legacy OS Support:** Compiles cleanly to native standalone binaries for **Windows x64**, **Windows XP SP3 (32-bit)**, and static **Linux x64 / x86 (`musl`)** via `win32_posix_shim.h` with zero external runtime dependencies.

---

## Usage and Commands

```text
unity_precomp <command> <input> [output] [options]
```

### Commands

| Command | Description |
| :--- | :--- |
| `scan` | Scans `<input>` for embedded `UnityFS` AssetBundles and prints compression stats and estimated gains without modifying files. |
| `pre` | Precompresses `<input>` into a `.pre` archive (or streams `PRES` chunks to `stdout` if `<output>` is `-`). |
| `rec` | Restores a `.pre` file (or `stdin` `PRES` stream with `-`) back into the exact original file, verifying CRC32 integrity. |

### Options

| Option | Description |
| :--- | :--- |
| `-j <N>` | Number of worker threads to use (defaults to logical CPU count). |
| `-dll <file>` | Load an external `liblz4` shared library (`.dll` on Windows, `.so` on Linux) for exact recompression matching. |
| `-sig <val>` | Override the default 7-byte UnityFS bundle magic signature (text or hex:11223344556677) for games with custom headers. |
| `-ssd` | Optimize ring I/O buffer sizes and read-ahead windows for NVMe / SSD storage. |

---

## Examples

### 1. Scan a game archive or bundle
```bash
unity_precomp_win64.exe scan game_data.unity3d
```

**Sample `scan` output:**
```text
Scanning: game_data.unity3d (148,920,320 bytes)
Found 14 UnityFS bundles (3,812 compressed blocks)
  Compressed payload :   94,112,480 bytes
  Expanded payload   :  142,606,336 bytes (+48.5 MB exposed)
  Estimated ratio    :  1.51x expansion
```

### 2. Precompress and restore a file with deduplication
```bash
# Precompress with 8 threads, deduplication, and external liblz4
unity_precomp_win64.exe pre archive.pak archive.pre -j 8 -dll libs_lz4/liblz4_v1.9.4.dll

# Reconstruct bit-exact original file
unity_precomp_win64.exe rec archive.pre archive_restored.pak -j 8
```

### 3. Linux native execution (static musl binary)
```bash
./build/linux64/unity_precomp_linux64 pre data.bundle data.pre -dll libs_lz4/liblz4_v1.9.4.so
./build/linux64/unity_precomp_linux64 rec data.pre data_restored.bundle
```

---

## FreeArc Integration (`arc.ini`)

Add the following external compressor block to your `arc.ini` to pipe data directly through Ithildin into `lzma` or `lolz` without intermediate disk writes:

```ini
[External compressor:ithildin]
header    = 0
packcmd   = unity_precomp_win64.exe pre - - -ssd <stdin> <stdout>
unpackcmd = unity_precomp_win64.exe rec - - -ssd <stdin> <stdout>
```

---

## Building from Source

Use the included `Makefile` to build standalone static binaries for all supported platforms:

```bash
# Build all targets (Windows x64, Windows XP x86, Linux x64, Linux x86)
make all

# (Optional) Download & compile standalone static musl liblz4 .so libraries (v1.8.0, v1.8.3, v1.9.4)
./build_lz4_libs.sh
```

**Generated binaries & libraries:**
* `build/win64/unity_precomp_win64.exe` — Windows x64 standalone executable
* `build/winxp32/unity_precomp_xp32.exe` — Windows XP SP3 / 32-bit standalone executable
* `build/linux64/unity_precomp_linux64` — Static Linux x64 (`musl`) executable
* `build/linux32/unity_precomp_linux32` — Static Linux x86 (`musl`) executable
* `build/linux{64,32}/liblz4_v*.so` — Freestanding static Linux `liblz4` shared libraries (when built via `build_lz4_libs.sh`)

# Documentation and Assets

* **Lore and Comics (`assets/`)**: `assets/lore.txt`, `assets/ithildin_page1.avif`, and `assets/ithildin_page2.avif`
* **Docs (`docs/`)**: `docs/changelog.txt`, `docs/README.txt`, and `docs/TECHNICAL.md`

---

## License

* **Source Code**: GNU General Public License v3.0 (`GPLv3`)
* **Documentation & Lore (`docs/`, `assets/lore.txt`)**: GNU Free Documentation License (`GFDL`)
* **Comic (`assets/ithildin_page1.avif`, `assets/ithildin_page2.avif`)**: GNU Free Documentation License (`GFDL`)

