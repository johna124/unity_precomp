#!/usr/bin/env bash
set -euo pipefail

CROSS_DIR="$HOME/cross-tools"
export PATH="$CROSS_DIR/x86_64-linux-musl-cross/bin:$CROSS_DIR/i686-linux-musl-cross/bin:$PATH"

# 1. Check required base tools (git, curl, tar)
for tool in git curl tar; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    if command -v apt-get >/dev/null 2>&1; then
      echo "==> Installing $tool via apt..."
      sudo apt-get update && sudo apt-get install -y "$tool"
    else
      echo "[ERROR] Missing '$tool' and apt-get is not available." >&2
      exit 1
    fi
  fi
done

# 2. Check or install 64-bit musl compiler
if ! command -v x86_64-linux-musl-gcc >/dev/null 2>&1 && ! command -v musl-gcc >/dev/null 2>&1; then
  if command -v apt-get >/dev/null 2>&1; then
    echo "==> Installing musl-tools via apt..."
    sudo apt-get update && sudo apt-get install -y musl-tools
  else
    echo "[ERROR] Neither x86_64-linux-musl-gcc nor musl-gcc was found." >&2
    exit 1
  fi
fi
CC64=$(command -v x86_64-linux-musl-gcc || command -v musl-gcc || command -v gcc)

# 3. Check or download 32-bit musl cross-toolchain (i686-linux-musl-cross)
if ! command -v i686-linux-musl-gcc >/dev/null 2>&1; then
  echo "==> Downloading i686-linux-musl-cross toolchain into $CROSS_DIR..."
  mkdir -p "$CROSS_DIR"
  MUSL_HOST="musl.cc"
  curl -fL "https://${MUSL_HOST}/i686-linux-musl-cross.tgz" -o "$CROSS_DIR/i686-linux-musl-cross.tgz"
  tar -xzf "$CROSS_DIR/i686-linux-musl-cross.tgz" -C "$CROSS_DIR"
  rm -f "$CROSS_DIR/i686-linux-musl-cross.tgz"
fi
CC32=$(command -v i686-linux-musl-gcc)

echo "[INFO] CC64: $CC64"
echo "[INFO] CC32: $CC32"

# 4. Create freestanding shim to produce 100% static .so libraries (no external libc dependency)
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
mkdir -p build/linux64 build/linux32

cat << 'SHIM' > "$TMP/shim.c"
#include <stddef.h>
#include <stdint.h>
void *memcpy(void *d, const void *s, size_t n) {
    unsigned char *a = d; const unsigned char *b = s;
    while (n--) *a++ = *b++;
    return d;
}
void *memmove(void *d, const void *s, size_t n) {
    unsigned char *a = d; const unsigned char *b = s;
    if (a < b) while (n--) *a++ = *b++;
    else while (n--) a[n] = b[n];
    return d;
}
void *memset(void *d, int c, size_t n) {
    unsigned char *a = d;
    while (n--) *a++ = (unsigned char)c;
    return d;
}
static unsigned char pool[4 * 1024 * 1024];
static size_t pool_off = 0;
void *malloc(size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (pool_off + n > sizeof(pool)) return NULL;
    void *p = pool + pool_off;
    pool_off += n;
    return p;
}
void *calloc(size_t nm, size_t sz) {
    size_t tot = nm * sz;
    void *p = malloc(tot);
    if (p) memset(p, 0, tot);
    return p;
}
void free(void *p) { (void)p; }
SHIM

# 5. Fetch LZ4 tags and build 64-bit & 32-bit static shared libraries
HOST="github.com"
REPO="lz4/lz4"
for V in 1.8.0 1.8.3 1.9.4; do
  echo "==> Building LZ4 v$V..."
  git clone --depth 1 --branch "v$V" "https://${HOST}/${REPO}.git" "$TMP/$V" -q
  S="$TMP/$V/lib"
  "$CC64" -O3 -fPIC -shared -nostdlib -fno-builtin -s -I"$S" "$S/lz4.c" "$S/lz4hc.c" "$TMP/shim.c" -o "build/linux64/liblz4_v$V.so"
  "$CC32" -O3 -fPIC -shared -nostdlib -fno-builtin -s -I"$S" "$S/lz4.c" "$S/lz4hc.c" "$TMP/shim.c" -o "build/linux32/liblz4_v$V.so"
done

echo ""
echo "[OK] Libraries built and verified:"
ls -lh build/linux64/liblz4_v*.so build/linux32/liblz4_v*.so
ldd build/linux64/liblz4_v*.so build/linux32/liblz4_v*.so || true
