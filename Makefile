UNAME_S := $(shell uname -s)
PLATFORM_FLAGS :=

ifeq ($(UNAME_S),Darwin)
CXX := clang++
CC  := clang
SDKROOT := $(shell xcrun --sdk macosx --show-sdk-path)
PLATFORM_FLAGS += -isysroot $(SDKROOT)
else ifeq ($(UNAME_S),Linux)
CXX := g++
CC  := gcc
else
$(error Unsupported operating system: $(UNAME_S))
endif

# `make static` builds the Linux release executable with STATIC=1: one static
# file on musl and LLVM's libc++, compiled by the clang that ships with zig
# (https://ziglang.org; ZIG names the zig binary). With no shared libraries to
# map, a session's resident memory is mostly microcodex's own. -mcpu=baseline
# keeps it runnable on any CPU of the architecture. `make` stays the build for
# development and macOS.
ZIG ?= zig
STATIC ?= 0
BUILD_DIR := build
ifeq ($(STATIC),1)
ifneq ($(UNAME_S),Linux)
$(error make static is for Linux)
endif
ZIG_TARGET := $(shell uname -m)-linux-musl
CXX := $(ZIG) c++ -target $(ZIG_TARGET) -mcpu=baseline
CC  := $(ZIG) cc -target $(ZIG_TARGET) -mcpu=baseline
BUILD_DIR := build/static
endif

# Warnings for microcodex's own code: conversions, shadowing, casts and other
# common sources of bugs are reported, so they cannot slip in silently. Missing
# field initializers stay allowed: designated initializers deliberately omit
# members that have defaults. Vendored C sources keep the default -Wall -Wextra.
WARNINGS := -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Wold-style-cast -Wcast-qual \
	-Wnon-virtual-dtor -Woverloaded-virtual -Wdouble-promotion -Wformat=2 \
	-Wimplicit-fallthrough -Wextra-semi -Wredundant-decls -Wmissing-declarations \
	-Wzero-as-null-pointer-constant -Wno-missing-field-initializers
# GCC's -Wnull-dereference reports false positives inside inlined libstdc++
# code at -O2 (copying a std::vector of strings), so only clang enables it. The
# clang-tidy lint still applies it to every source.
ifneq ($(findstring Free Software Foundation,$(shell $(CXX) --version 2>/dev/null)),)
WARNINGS += -Wduplicated-cond -Wduplicated-branches -Wlogical-op -Wuseless-cast
else
WARNINGS += -Wnull-dereference
endif
# `make WERROR=1` treats compiler warnings as errors, as CI does.
WERROR ?= 0
ifeq ($(WERROR),1)
WARNINGS += -Werror
endif

# Optimized for size, since the executable must stay under 1 MiB: -Os,
# link-time optimization across all sources, and unused functions and data
# dropped at link time. The same flags apply to C++ and vendored C sources and
# to the link, which runs the link-time optimizer.
OPTIMIZATION := -Os -ffunction-sections -fdata-sections
ifeq ($(UNAME_S),Darwin)
OPTIMIZATION += -flto
DEAD_STRIP := -Wl,-dead_strip
else ifeq ($(STATIC),1)
OPTIMIZATION += -flto
DEAD_STRIP := -Wl,--gc-sections -static
else
OPTIMIZATION += -flto=auto
DEAD_STRIP := -Wl,--gc-sections
# Packed relative relocations (RELR) shrink the dynamic relocation table by
# about 30 KiB. They need binutils 2.38 and glibc 2.36, so they are only used
# when the linker accepts them.
ifneq ($(shell printf 'int main(){}' | $(CXX) -x c++ - -Wl,-z,pack-relative-relocs -o /dev/null 2>/dev/null && echo yes),)
DEAD_STRIP += -Wl,-z,pack-relative-relocs
endif
endif

# TLS comes from BearSSL, built from vendor/bearssl with the other sources, so
# the executable links only the C and C++ runtime libraries.
CXXFLAGS := -std=c++23 $(OPTIMIZATION) $(WARNINGS) -pthread $(PLATFORM_FLAGS) -isystem vendor/termbox2 \
	-isystem vendor/md4c/src -isystem vendor/bearssl/inc
CFLAGS   := -std=c17 $(OPTIMIZATION) -Wall -Wextra $(PLATFORM_FLAGS) -Ivendor/bearssl/inc -Ivendor/bearssl/src
LDFLAGS  := $(OPTIMIZATION) $(DEAD_STRIP) -pthread $(PLATFORM_FLAGS)
LDLIBS   :=
ifeq ($(STATIC),1)
# libc++ 19 still marks std::jthread and std::stop_token experimental.
# MICROCODEX_STATIC_RUNTIME enables size work in main.cpp that only applies when
# libc++abi is linked statically. A lower inlining threshold than -Os's 50
# saves another 11 KiB.
CXXFLAGS += -fexperimental-library -DMICROCODEX_STATIC_RUNTIME -mllvm -inline-threshold=25
endif

# The linked executable keeps its symbol table for debuggers and profilers.
# build/microcodex, the binary that is tested, is a stripped copy of it, about a
# fifth smaller. `make static` puts its executable in build/static instead.
TARGET := $(BUILD_DIR)/microcodex
UNSTRIPPED_TARGET := $(BUILD_DIR)/microcodex.unstripped
STRIP ?= strip

# Code is laid out in link order, and the kernel loads it 64 KiB at a time. The
# interactive session goes last, next to the Markdown and TLS libraries, so that
# a one-shot prompt or a sub-agent, which runs none of it, does not load it
# along with code it needs.
UI_SOURCES  := serve.cpp session.cpp builtin-commands.cpp slash-command.cpp composer.cpp shell-highlight.cpp styled-text.cpp \
	termbox.cpp ui.cpp markdown.cpp
CPP_SOURCES := $(filter-out $(UI_SOURCES),$(wildcard *.cpp)) $(UI_SOURCES)
HEADERS     := $(wildcard *.h)
BEARSSL_SOURCES := $(wildcard vendor/bearssl/src/*.c vendor/bearssl/src/*/*.c)
C_SOURCES   := $(wildcard *.c) vendor/md4c/src/md4c.c $(BEARSSL_SOURCES)

CPP_OBJECTS := $(patsubst %.cpp,$(BUILD_DIR)/%.cpp.o,$(CPP_SOURCES))
C_OBJECTS   := $(patsubst %.c,$(BUILD_DIR)/%.c.o,$(C_SOURCES))
# BearSSL seeds its random generator with getentropy(), which strict C17 hides.
$(patsubst %.c,$(BUILD_DIR)/%.c.o,$(BEARSSL_SOURCES)): CFLAGS += -D_DEFAULT_SOURCE
# Leave exception support enabled and keep the original objects first.
# Zig 0.14.1 does not forward -mllvm from the C++ driver to the LTO
# linker. Ask the driver for the native target's startup object, flags
# and runtime libraries. Drop only the probe input and output arguments.
HOOK_OBJECT := $(BUILD_DIR)/hooks.cpp.o
ifeq ($(STATIC),1)
$(HOOK_OBJECT): CXXFLAGS += -Oz
ZIG_LINK_DRIVER := $(CXX) $(LDFLAGS)
zig_link_args = $(shell printf 'int main(){}\n' | $(ZIG_LINK_DRIVER) -v -x c++ - -o /dev/stdout 2>&1 >/dev/null | \
	sed -n 's|^ld.lld \(.*\) -o /dev/stdout \(.*\) [^ ]*-stdin.o \(.*\)$$|\1 \2 \3|p')
$(UNSTRIPPED_TARGET): private CXX := $(ZIG) ld.lld
$(UNSTRIPPED_TARGET): private LDFLAGS := -mllvm -inline-threshold=25 -mllvm -enable-merge-functions
$(UNSTRIPPED_TARGET): private LDLIBS = $(or $(zig_link_args),$(error Unable to determine Zig linker arguments))
endif
OBJECTS     := $(filter-out $(HOOK_OBJECT),$(CPP_OBJECTS)) $(C_OBJECTS) $(HOOK_OBJECT)
DEPENDENCIES := $(OBJECTS:.o=.d)

# clang-tidy needs version 19 or newer to parse libstdc++'s <expected>; CI
# pins clang-tidy-19 and clang-format-18. Override with e.g.
# `make lint CLANG_TIDY=clang-tidy-19`.
CLANG_TIDY   ?= clang-tidy
CLANG_FORMAT ?= clang-format
COMPILE_DB   := build/compile_commands.json
TIDY_COMMAND := $(CLANG_TIDY) -p build --quiet --warnings-as-errors='*' --extra-arg=-Wno-unknown-warning-option \
	--extra-arg=-Wnull-dereference

# `make lint LINT_SHARD=K/N` lints only the Kth of N groups of sources, so CI
# can spread the lint over N jobs. Sources are dealt out largest first, so the
# groups take about as long as each other, and new sources join a group
# without any change here.
LINT_SOURCES := $(CPP_SOURCES)
ifneq ($(LINT_SHARD),)
LINT_SOURCES := $(shell wc -c $(CPP_SOURCES) | sort -rn | awk -v shard='$(LINT_SHARD)' \
	'BEGIN { split(shard, part, "/") } $$2 != "total" { if (count++ % part[2] == part[1] - 1) print $$2 }')
endif
LINT_STAMPS  := $(patsubst %.cpp,build/lint/%.cpp.tidy,$(LINT_SOURCES))

# `make lint LINT_CACHE=DIR` also skips a source when DIR records a clean lint
# of the same input: the source and every file it includes, by content, with
# the same clang-tidy, configuration and flags. CI keeps DIR between runs,
# where the timestamps behind LINT_STAMPS start fresh.
LINT_CACHE ?=
SHA256     ?= sha256sum

all: $(TARGET) $(COMPILE_DB)

static:
	@$(MAKE) --no-print-directory STATIC=1 build/static/microcodex

# macOS compresses file blocks on demand, leaving the signed Mach-O intact.
ifeq ($(UNAME_S),Darwin)
PACK_INPUT := $(TARGET)
packed: $(TARGET)
	@mkdir -p build/packed
	@set -e; \
		work=$$(mktemp -d build/packed/tmp.XXXXXX); \
		trap 'rm -rf "$$work"' EXIT; \
		ditto --hfsCompression "$<" "$$work/microcodex"; \
		cmp "$<" "$$work/microcodex"; \
		codesign --verify "$$work/microcodex"; \
		if [ "$$(stat -f %b "$$work/microcodex")" -ge "$$(stat -f %b "$<")" ]; then \
			echo "No blocks saved. Use an APFS volume with compression support." >&2; exit 1; \
		fi; \
		mv "$$work/microcodex" build/packed/microcodex
else
PACK_INPUT := build/static/microcodex
# Experimental Linux build. Repack on each request so changing UPX_FLAGS
# takes effect even if the static executable is up to date. Publish only
# after unpacking a separate copy and checking every byte.
UPX_BIN ?= upx
UPX_FLAGS ?= -9 --no-lzma
# UPX 5.3.1's ARM64 filter 0x52 crashes T13.20 during C++ exception
# handling, even when offline unpacking is byte-exact. Both NRV and LZMA
# need this, including when a caller selects the codec via UPX_FLAGS.
ifneq ($(filter aarch64 arm64,$(shell uname -m)),)
UPX_ARCH_FLAGS := --no-filter
endif
packed: static
	@mkdir -p build/packed
	@set -e; \
		work=$$(mktemp -d build/packed/tmp.XXXXXX); \
		trap 'rm -rf "$$work"' EXIT; \
		"$(UPX_BIN)" $(UPX_FLAGS) $(UPX_ARCH_FLAGS) -o "$$work/microcodex" build/static/microcodex; \
		"$(UPX_BIN)" -qqq -d -o "$$work/original" "$$work/microcodex"; \
		cmp build/static/microcodex "$$work/original"; \
		mv "$$work/microcodex" build/packed/microcodex
endif

$(UNSTRIPPED_TARGET): $(OBJECTS)
	$(CXX) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(TARGET): $(UNSTRIPPED_TARGET)
	$(STRIP) -o $@ $<

# Use termbox's own Unicode data for both builds. Only the initializer
# rows are needed; termbox.cpp validates and packs them at compile time.
$(BUILD_DIR)/termbox.cpp.o build/lint/termbox.cpp.tidy: build/termbox-widths.h

build/termbox-widths.h: vendor/termbox2/termbox2.h
	@mkdir -p $(@D)
	@{ while read -r line && [ "$$line" != '} wcwidth_table[] = {' ]; do :; done; \
	   while read -r line && [ "$$line" != '};' ]; do printf '%s\n' "$$line"; done; \
	} < $< > $@.tmp
	@mv $@.tmp $@

$(BUILD_DIR)/%.cpp.o: %.cpp
	@mkdir -p $(dir $@)
	@echo "Compiling $< -> $@"
	@$(CXX) $(CXXFLAGS) -MMD -MP -c $< -o $@

$(BUILD_DIR)/%.c.o: %.c
	@mkdir -p $(dir $@)
	@echo "Compiling $< -> $@"
	@$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

# Compilation database for clang-tidy and clangd. It is rewritten only when its
# content changes, so lint results stay cached between runs.
$(COMPILE_DB): FORCE
	@mkdir -p $(dir $@)
	@{ \
		printf '['; separator=''; \
		for source in $(CPP_SOURCES); do \
			printf '%s\n  {"directory": "%s", "file": "%s", "command": "%s -c %s -o build/%s.o"}' \
				"$$separator" "$(CURDIR)" "$$source" "$(CXX) $(CXXFLAGS)" "$$source" "$$source"; \
			separator=','; \
		done; \
		printf '\n]\n'; \
	} > $@.tmp
	@if cmp -s $@.tmp $@; then rm $@.tmp; else mv $@.tmp $@; fi

# Lints every source with .clang-tidy, warnings as errors. Headers are checked
# through the sources that include them.
lint: $(LINT_STAMPS)

build/lint/%.cpp.tidy: %.cpp $(HEADERS) .clang-tidy $(COMPILE_DB)
	@mkdir -p $(dir $@)
	@key=; \
	if [ -n '$(LINT_CACHE)' ]; then \
		key=$$({ $(CLANG_TIDY) --version && cat .clang-tidy && \
			printf '%s\n' "$(TIDY_COMMAND) $(CXX) $(CXXFLAGS)" && \
			$(CXX) $(CXXFLAGS) -M -MT x $< | sed -e 's/^x://' -e 's/\\$$//' | tr -s ' \t' '\n\n' | \
				grep -v '^$$' | while read -r dependency; do \
					printf '%s\n' "$$dependency" && cat "$$dependency" || exit 1; \
				done; \
		} | $(SHA256) | cut -c1-64) || exit 1; \
		if [ -f '$(LINT_CACHE)'/"$$key" ]; then echo "Lint of $< is cached"; touch $@; exit 0; fi; \
	fi; \
	echo "Linting $<"; \
	$(TIDY_COMMAND) $< || exit 1; \
	if [ -n "$$key" ]; then mkdir -p '$(LINT_CACHE)' && touch '$(LINT_CACHE)'/"$$key"; fi; \
	touch $@

format:
	@$(CLANG_FORMAT) -i $(CPP_SOURCES) $(HEADERS)

format-check:
	@$(CLANG_FORMAT) --dry-run --Werror $(CPP_SOURCES) $(HEADERS)

clean:
	rm -rf build

test:
	@sh tests/run.sh

test-static:
	@MICROCODEX_TEST_STATIC=1 sh tests/run.sh

test-packed:
	@MICROCODEX_TEST_PACKED=1 sh tests/run.sh

bench-packed: packed build/peak-rss
	@ruby tests/startup.rb $(PACK_INPUT) build/packed/microcodex
	@ruby tests/startup-network.rb $(PACK_INPUT) build/packed/microcodex
	@sh tests/footprint.sh --packed

# The executable releases ship: the static one on Linux, the default on macOS.
ifeq ($(UNAME_S),Darwin)
RELEASE_GOAL := $(TARGET)
else
RELEASE_GOAL := static
endif

# Checks the executable's size and a session's peak memory against the budgets
# at the top of tests/footprint.sh. FOOTPRINT_BASE=REV also fails on too much
# growth over REV, and FOOTPRINT_REPORT=FILE saves the Markdown report.
# The leading + hands make's job slots to the build of the base commit.
footprint: $(RELEASE_GOAL) build/peak-rss
	+@sh tests/footprint.sh $(if $(FOOTPRINT_BASE),--base '$(FOOTPRINT_BASE)') \
		$(if $(FOOTPRINT_REPORT),--report '$(FOOTPRINT_REPORT)')

# Measures peak memory for tests/footprint.sh; see tests/peak-rss.c.
build/peak-rss: tests/peak-rss.c
	@mkdir -p $(dir $@)
	@echo "Compiling $< -> $@"
	@$(CC) $(CFLAGS) -O2 $< -o $@

FORCE:

-include $(DEPENDENCIES)

.PHONY: all static packed clean test test-static test-packed bench-packed footprint lint format format-check FORCE
