ifeq ($(OS),Windows_NT)
BIN := ark.exe
SRC := $(filter-out src/platform_posix.cpp,$(wildcard src/*.cpp))
CXX ?= g++
LDLIBS += -lws2_32 -ladvapi32
else
BIN := ark
SRC := $(filter-out src/platform_windows.cpp,$(wildcard src/*.cpp))
CXX ?= $(shell command -v clang++ >/dev/null 2>&1 && echo clang++ || echo g++)
endif
OBJ := $(SRC:src/%.cpp=build/%.o)
DEP := $(OBJ:.o=.d)
# -MMD -MP emit a per-object .d file listing every header the object depends
# on, so editing a header (e.g. a struct layout in token.h/ast.h) triggers a
# rebuild of everything that includes it. Without this, a stale .o compiled
# against an OLD struct layout links against new ones -- an ABI mismatch that
# corrupts the heap (manifested as random "pointer being freed was not
# allocated" / "__next_prime overflow" aborts). Learned the hard way, twice.
CXXFLAGS := -std=c++20 -O2 -Wall -Wextra -Isrc -Isdk/cpp -MMD -MP

# GPU telemetry (chrome's HwStats) reads IOKit/IOAccelerator on macOS -- link the
# frameworks there only, so the Linux build is unaffected.
ifneq ($(OS),Windows_NT)
UNAME_S := $(shell uname)
ifeq ($(UNAME_S),Darwin)
LDLIBS += -framework IOKit -framework CoreFoundation
else ifeq ($(UNAME_S),Linux)
LDLIBS += -lutil -lpthread -ldl
endif
endif

.DEFAULT_GOAL := all
all: $(BIN)

$(BIN): $(OBJ)
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDLIBS)

build/%.o: src/%.cpp
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -c -o $@ $<

-include $(DEP)

# ── Cross-compiling native Windows x86_64 binaries (`make windows`) ──────────
# Auto-detects LLVM CLI (`llvm c++ -target x86_64-windows-gnu` when C++ headers
# are bundled), MinGW-w64 (`x86_64-w64-mingw32-g++`), or Zig (`zig c++ -target
# x86_64-windows-gnu`). Override with `make windows WIN_CXX=...`.
WIN_CXX ?= $(shell if command -v llvm >/dev/null 2>&1 && llvm c++ -target x86_64-windows-gnu -std=c++20 -include iostream -fsyntax-only -x c++ /dev/null >/dev/null 2>&1; then echo "llvm c++ -target x86_64-windows-gnu"; elif command -v x86_64-w64-mingw32-g++ >/dev/null 2>&1; then echo x86_64-w64-mingw32-g++; else echo "zig c++ -target x86_64-windows-gnu"; fi)
WIN_CXXFLAGS := -std=c++20 -O2 -DNDEBUG -Wall -Wextra -Isrc -Isdk/cpp -MMD -MP
WIN_LDFLAGS := -s
WIN_LDLIBS := -lws2_32 -ladvapi32
WIN_SRC := $(filter-out src/platform_posix.cpp,$(wildcard src/*.cpp))
WIN_OBJ := $(WIN_SRC:src/%.cpp=build-win/%.o)
WIN_DEP := $(WIN_OBJ:.o=.d)

windows: ark.exe

ark.exe: $(WIN_OBJ)
	@tmp="$${TMPDIR:-/tmp}/ark-win-$$$$.exe"; \
	$(WIN_CXX) $(WIN_CXXFLAGS) $(WIN_LDFLAGS) -o "$$tmp" $^ $(WIN_LDLIBS) && mv -f "$$tmp" $@ || { rm -f "$$tmp"; exit 1; }

build-win/%.o: src/%.cpp
	@mkdir -p build-win
	$(WIN_CXX) $(WIN_CXXFLAGS) -c -o $@ $<

-include $(WIN_DEP)

# Optional Authenticode signing (`make windows-sign WIN_SIGN_CERT=... WIN_SIGN_KEY=...`
# or `WIN_SIGN_PKCS12=... WIN_SIGN_PASS=...`). Requires `osslsigncode`.
WIN_SIGN_URL ?= https://github.com/Hexadecimall/arkshell
WIN_SIGN_TSA ?= http://timestamp.digicert.com
windows-sign: windows
	@command -v osslsigncode >/dev/null 2>&1 || { echo "windows-sign: osslsigncode not found"; exit 1; }
	@if [ -n "$(WIN_SIGN_PKCS12)" ]; then \
	  osslsigncode sign -pkcs12 "$(WIN_SIGN_PKCS12)" -pass "$(WIN_SIGN_PASS)" \
	    -n "Ark Shell" -i "$(WIN_SIGN_URL)" -t "$(WIN_SIGN_TSA)" -h sha256 \
	    -in "ark.exe" -out "ark.exe.signed" && mv "ark.exe.signed" "ark.exe" || exit 1; \
	elif [ -n "$(WIN_SIGN_CERT)" ] && [ -n "$(WIN_SIGN_KEY)" ]; then \
	  osslsigncode sign -certs "$(WIN_SIGN_CERT)" -key "$(WIN_SIGN_KEY)" \
	    -n "Ark Shell" -i "$(WIN_SIGN_URL)" -t "$(WIN_SIGN_TSA)" -h sha256 \
	    -in "ark.exe" -out "ark.exe.signed" && mv "ark.exe.signed" "ark.exe" || exit 1; \
	else \
	  echo "windows-sign: set WIN_SIGN_CERT + WIN_SIGN_KEY (or WIN_SIGN_PKCS12)"; exit 1; \
	fi

# ── Cross-compiling native Linux binaries (`make linux`, `make linux-arm64`) ──
# Auto-detects LLVM CLI (`llvm c++ -target $(LINUX_ARCH)-linux-musl` when C++
# stdlib is bundled, producing a static musl binary), falling back to Zig
# (`zig c++ -target $(LINUX_ARCH)-linux-gnu.$(LINUX_GLIBC)`).
LINUX_ARCH ?= x86_64
LINUX_GLIBC ?= 2.28
LINUX_CXX ?= $(shell if command -v llvm >/dev/null 2>&1 && llvm c++ -target $(LINUX_ARCH)-linux-musl -std=c++20 -include iostream -fsyntax-only -x c++ /dev/null >/dev/null 2>&1; then echo "llvm c++ -target $(LINUX_ARCH)-linux-musl"; else echo "zig c++ -target $(LINUX_ARCH)-linux-gnu.$(LINUX_GLIBC)"; fi)
LINUX_CXXFLAGS := -std=c++20 -O2 -DNDEBUG -Wall -Wextra -Isrc -Isdk/cpp -MMD -MP
LINUX_LDFLAGS := -s
LINUX_LDLIBS ?= $(if $(findstring musl,$(LINUX_CXX)),,-lutil -lpthread -ldl)
LINUX_SRC := $(filter-out src/platform_windows.cpp,$(wildcard src/*.cpp))
LINUX_OBJ := $(LINUX_SRC:src/%.cpp=build-linux-$(LINUX_ARCH)/%.o)
LINUX_DEP := $(LINUX_OBJ:.o=.d)

linux: ark-linux-$(LINUX_ARCH)

linux-arm64:
	$(MAKE) linux LINUX_ARCH=aarch64

ark-linux-$(LINUX_ARCH): $(LINUX_OBJ)
	@tmp="$${TMPDIR:-/tmp}/ark-linux-$(LINUX_ARCH)-$$$$"; \
	$(LINUX_CXX) $(LINUX_CXXFLAGS) $(LINUX_LDFLAGS) -o "$$tmp" $^ $(LINUX_LDLIBS) && mv -f "$$tmp" $@ || { rm -f "$$tmp"; exit 1; }

build-linux-$(LINUX_ARCH)/%.o: src/%.cpp
	@mkdir -p build-linux-$(LINUX_ARCH)
	$(LINUX_CXX) $(LINUX_CXXFLAGS) -c -o $@ $<

-include $(LINUX_DEP)

.PHONY: clean test unittest check install windows windows-sign linux linux-arm64 sdk-embed

SDK_SOURCES := sdk/cpp/ark_plugin_abi.h sdk/cpp/ark_native_plugin.hpp sdk/cpp/ark_plugin.hpp \
               sdk/rust/ark-plugin-sdk/Cargo.toml sdk/rust/ark-plugin-sdk/src/lib.rs \
               sdk/rust/ark-plugin-sdk/src/json.rs sdk/rust/ark-plugin-sdk/src/native.rs

sdk-embed: src/sdk_embed.h
src/sdk_embed.h: $(SDK_SOURCES) tools/gen_sdk_embed.py
	@if command -v python3 >/dev/null 2>&1; then python3 tools/gen_sdk_embed.py; fi
clean:
	rm -rf build build-win build-linux-* $(BIN) ark.exe ark-linux-* pistin pistin.exe pistin-linux-*

# Install to a stable path so it can be a login shell that survives rebuilds.
# Re-run after `make` to update the installed copy.
PREFIX ?= /usr/local
install: all
	@mkdir -p $(PREFIX)/bin
	@# Apple Silicon: overwriting a Mach-O IN PLACE (same inode) leaves the
	@# kernel's cached code-signature (cdhash) stale for that path, and AMFI
	@# SIGKILLs the new binary on launch -- which shows up as Ghostty's 39ms
	@# "failed to launch the requested command". `rm` first so the copy lands
	@# on a FRESH inode, then re-sign ad-hoc so the on-disk signature matches
	@# the freshly-written bytes. (A plain in-place `cp` regressed this once.)
	@rm -f $(PREFIX)/bin/ark
	@cp $(BIN) $(PREFIX)/bin/ark
	@chmod u+rwx,go+rx $(PREFIX)/bin/ark
	@codesign --force --sign - $(PREFIX)/bin/ark 2>/dev/null || true
	@# Remove legacy editor installs if present (ark is focused on being a shell).
	@rm -f $(PREFIX)/bin/arky $(PREFIX)/bin/pistin
	@# assh: the "ark over SSH" companion (a plain script, no signing needed).
	@rm -f $(PREFIX)/bin/assh
	@cp assh $(PREFIX)/bin/assh && chmod u+rwx,go+rx $(PREFIX)/bin/assh
	@# Also install the plugin SDK sources to $(PREFIX)/share/ark/sdk (in addition to the embedded copy inside ark).
	@rm -rf $(PREFIX)/share/ark/sdk && mkdir -p $(PREFIX)/share/ark/sdk && cp -R sdk/* $(PREFIX)/share/ark/sdk/
	@echo "installed ark -> $(PREFIX)/bin/ark (signed)  +  assh  +  sdk"

build/brew_suggestions_test: tests/brew_suggestions_test.cpp $(filter-out build/main.o,$(OBJ))
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDLIBS)

test: $(BIN) build/brew_suggestions_test
	bash tests/run_tests.sh
	./build/brew_suggestions_test

# Per-module unit tests: each tests/*_test.cpp links against every non-main
# source (main.cpp excluded -- it has the real main()). Kept as a target so
# the link list stays correct as cross-module dependencies grow.
UNIT_OBJ := $(filter-out build/main.o,$(OBJ))
unittest: $(OBJ)
	@for t in tests/*_test.cpp; do \
	  name=$$(basename $$t .cpp); \
	  $(CXX) $(CXXFLAGS) $$t $(UNIT_OBJ) $(LDLIBS) -o build/$$name && ./build/$$name || exit 1; \
	done

check: test unittest
