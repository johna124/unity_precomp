# Reproducible builds configuration
export SOURCE_DATE_EPOCH ?= 1793637764
export ZERO_AR_DATE := 1

CROSS_DIR := $(HOME)/cross-tools
export PATH := $(CROSS_DIR)/x86_64-linux-musl-cross/bin:$(CROSS_DIR)/i686-linux-musl-cross/bin:$(PATH)

.DEFAULT_GOAL := help

# Source files
SRC      := src/unity_engine.c
LZ4_SRC  := src/lz4/lz4.c src/lz4/lz4hc.c
ALL_SRCS := $(SRC) $(LZ4_SRC)

# Toolchains
CC_WIN64    := x86_64-w64-mingw32-gcc-posix
STRIP_WIN64 := x86_64-w64-mingw32-strip

CC_WIN32    := i686-w64-mingw32-gcc-posix
STRIP_WIN32 := i686-w64-mingw32-strip

CC_LIN64    := x86_64-linux-musl-gcc
STRIP_LIN64 := $(if $(shell command -v x86_64-linux-musl-strip 2>/dev/null),x86_64-linux-musl-strip,strip)

CC_LIN32    := i686-linux-musl-gcc
STRIP_LIN32 := i686-linux-musl-strip

# Output targets
OUT_WIN64 := build/win64/unity_precomp_win64.exe
OUT_WIN32 := build/winxp32/unity_precomp_xp32.exe
OUT_LIN64 := build/linux64/unity_precomp_linux64
OUT_LIN32 := build/linux32/unity_precomp_linux32
TARGETS   := $(OUT_WIN64) $(OUT_WIN32) $(OUT_LIN64) $(OUT_LIN32)

# Compiler & linker flags
BASE_CFLAGS  := -O3 -DNDEBUG -Wall -Wextra -Werror -Isrc -Isrc/lz4 \
                -D_FILE_OFFSET_BITS=64 -Dprism_unity_entry=main
WIN_LDFLAGS  := -static -Wl,--gc-sections
LIN_LDFLAGS  := -static -Wl,--gc-sections,--build-id=none

.PHONY: help all check win64 winxp32 linux64 linux32 summary clean

help:
	@echo "============================================================"
	@echo "  unity_precomp - Cross-Platform Build System"
	@echo "============================================================"
	@echo ""
	@echo "Usage: make <target>"
	@echo ""
	@echo "Available targets:"
	@echo "  all       Build all platforms (Win64, WinXP32, Linux64, Linux32)"
	@echo "  win64     Build Windows 64-bit binary"
	@echo "  winxp32   Build Windows XP 32-bit binary"
	@echo "  linux64   Build Linux 64-bit static binary (musl)"
	@echo "  linux32   Build Linux 32-bit static binary (musl)"
	@echo "  check     Verify/auto-deploy MinGW and Musl toolchains"
	@echo "  clean     Remove build directory"
	@echo ""
	@echo "Tip: Use 'make all -j4' for parallel compilation."
	@echo ""

all:
	@$(MAKE) --no-print-directory check
	@$(MAKE) --no-print-directory $(TARGETS) summary

check:
	@if [ -z "$(SRC)" ] || [ ! -f "$(SRC)" ]; then \
		echo "❌ Error: Missing '$(SRC)' source file."; \
		exit 1; \
	fi
	@echo "🔍 Checking toolchains (MinGW-w64 and Musl 32/64-bit)..."
	@for tool in $(CC_WIN64) $(CC_WIN32); do \
		if ! command -v $$tool >/dev/null 2>&1; then \
			echo "❌ Error: Missing '$$tool'. Install with: sudo apt-get install -y mingw-w64"; \
			exit 1; \
		fi; \
	done
	@for arch in x86_64 i686; do \
		cc_bin="$${arch}-linux-musl-gcc"; \
		if ! command -v "$$cc_bin" >/dev/null 2>&1; then \
			echo "⚠️  WARNING: Cross-compiler $$cc_bin not found in PATH."; \
			echo "⚙️  Deploying spartan musl.cc toolchain into $(CROSS_DIR)..."; \
			mkdir -p "$(CROSS_DIR)"; \
			tgz="$(CROSS_DIR)/$${arch}-linux-musl-cross.tgz"; \
			if [ ! -s "$$tgz" ] || ! gzip -t "$$tgz" >/dev/null 2>&1; then \
				rm -f "$$tgz"; \
				url="https://musl.cc/$$arch-linux-musl-cross.tgz"; \
				if command -v curl >/dev/null 2>&1; then \
					curl -fL --retry 3 --progress-bar "$$url" -o "$$tgz" || { rm -f "$$tgz"; exit 1; }; \
				elif command -v wget >/dev/null 2>&1; then \
					wget --tries=3 --timeout=30 --show-progress "$$url" -O "$$tgz" || { rm -f "$$tgz"; exit 1; }; \
				elif command -v python3 >/dev/null 2>&1; then \
					python3 -c 'import sys,urllib.request; urllib.request.urlretrieve(sys.argv[1], sys.argv[2])' "$$url" "$$tgz" || { rm -f "$$tgz"; exit 1; }; \
				else \
					echo "❌ ERROR: Neither curl, wget, nor python3 found to download toolchain."; \
					echo "   Install curl or wget: sudo apt-get update && sudo apt-get install -y curl"; \
					exit 1; \
				fi; \
				gzip -t "$$tgz" || { rm -f "$$tgz"; exit 1; }; \
			fi; \
			tar -xzf "$$tgz" -C "$(CROSS_DIR)"; \
		fi; \
		if ! command -v "$$cc_bin" >/dev/null 2>&1; then \
			echo "❌ ERROR: $$cc_bin not found even after deploying toolchain."; \
			exit 1; \
		fi; \
	done
	@echo "✅ All cross-compilation toolchains ready."

win64: $(OUT_WIN64)
$(OUT_WIN64): $(ALL_SRCS)
	mkdir -p $(dir $@)
	$(CC_WIN64) $(BASE_CFLAGS) -march=x86-64 -mtune=generic $(ALL_SRCS) -o $@ $(WIN_LDFLAGS)
	$(STRIP_WIN64) -s $@

winxp32: $(OUT_WIN32)
$(OUT_WIN32): $(ALL_SRCS)
	mkdir -p $(dir $@)
	$(CC_WIN32) $(BASE_CFLAGS) -D_WIN32_WINNT=0x0501 -march=pentium4 -mtune=generic $(ALL_SRCS) \
		-o $@ $(WIN_LDFLAGS),--large-address-aware,--major-subsystem-version,5,--minor-subsystem-version,1
	$(STRIP_WIN32) -s $@

linux64: $(OUT_LIN64)
$(OUT_LIN64): $(ALL_SRCS)
	mkdir -p $(dir $@)
	$(CC_LIN64) $(BASE_CFLAGS) -march=x86-64 -mtune=generic $(ALL_SRCS) -pthread -ldl -o $@ $(LIN_LDFLAGS)
	$(STRIP_LIN64) --strip-all $@

linux32: $(OUT_LIN32)
$(OUT_LIN32): $(ALL_SRCS)
	mkdir -p $(dir $@)
	$(CC_LIN32) $(BASE_CFLAGS) -march=i686 -mtune=generic $(ALL_SRCS) -pthread -ldl -o $@ $(LIN_LDFLAGS)
	$(STRIP_LIN32) --strip-all $@

summary: $(TARGETS)
	@echo ""
	@echo "============================================================"
	@echo "✅ ALL BUILDS COMPLETED SUCCESSFULLY"
	@echo "   Toolchains : MinGW-w64 & Musl-GCC"
	@echo "   Epoch Date : $(SOURCE_DATE_EPOCH) ($$(date -u -d "@$(SOURCE_DATE_EPOCH)" '+%Y-%m-%d %H:%M:%S UTC' 2>/dev/null || echo 'UTC'))"
	@echo "============================================================"
	@echo ""
	@for b in $(TARGETS); do \
		if [ -f "$$b" ]; then \
			SIZE_BYTES=$$(wc -c < "$$b" | tr -d ' '); \
			SIZE_KB=$$((SIZE_BYTES / 1024)); \
			printf "  %-42s : %8d bytes (%d KB)\n" "$$b" "$$SIZE_BYTES" "$$SIZE_KB"; \
		fi; \
	done
	@echo ""

clean:
	rm -rf build

