#!/bin/sh
# ark installer — downloads a verified prebuilt release binary (macOS arm64,
# Linux x86_64/arm64) or builds from source when `--from-source` is passed or
# no prebuilt archive matches this machine.
#
# One-line web install:
#     curl -fsSL https://raw.githubusercontent.com/Hexadecimall/arkshell/main/install.sh | sh
#
# Options:
#     PREFIX=~/.local ./install.sh           # custom install prefix (default /usr/local)
#     ARK_VERSION=v0.8.0 ./install.sh        # pin a specific release tag
#     ./install.sh --from-source             # force compiling from source
set -eu

REPO="Hexadecimall/arkshell"
FROM_SOURCE=0
for arg in "$@"; do
    case "$arg" in
        --from-source|--source) FROM_SOURCE=1 ;;
        -h|--help)
            echo "usage: install.sh [--from-source]   (env: PREFIX=/usr/local, ARK_VERSION=v0.8.0)"
            exit 0
            ;;
    esac
done

PREFIX="${PREFIX:-/usr/local}"
TMP_ROOT="$(mktemp -d)"
cleanup() { rm -rf "$TMP_ROOT"; }
trap cleanup EXIT INT TERM

# Pick writable install prefix (use sudo for /usr/local when needed, else ~/.local)
SUDO=""
if mkdir -p "$PREFIX/bin" 2>/dev/null && [ -w "$PREFIX/bin" ]; then
    SUDO=""
elif command -v sudo >/dev/null 2>&1; then
    SUDO="sudo"
else
    PREFIX="$HOME/.local"
    mkdir -p "$PREFIX/bin"
fi
BINDIR="$PREFIX/bin"

install_files_from_dir() {
    src_dir="$1"
    $SUDO mkdir -p "$BINDIR" "$PREFIX/share/ark/sdk"
    # Fresh inode on macOS avoids stale Apple Silicon AMFI cdhash cache
    $SUDO rm -f "$BINDIR/ark" "$BINDIR/assh"
    $SUDO cp "$src_dir/ark" "$BINDIR/ark"
    $SUDO chmod 755 "$BINDIR/ark"
    if [ "$(uname -s)" = "Darwin" ] && command -v codesign >/dev/null 2>&1; then
        $SUDO codesign --force --sign - "$BINDIR/ark" 2>/dev/null || true
    fi
    if [ -f "$src_dir/assh" ]; then
        $SUDO cp "$src_dir/assh" "$BINDIR/assh"
        $SUDO chmod 755 "$BINDIR/assh"
    fi
    if [ -d "$src_dir/sdk" ]; then
        $SUDO rm -rf "$PREFIX/share/ark/sdk"
        $SUDO mkdir -p "$PREFIX/share/ark/sdk"
        $SUDO cp -R "$src_dir/sdk/." "$PREFIX/share/ark/sdk/"
    fi
}

verify_sha256() {
    file="$1"
    expected="$2"
    if command -v shasum >/dev/null 2>&1; then
        actual="$(shasum -a 256 "$file" | awk '{print $1}')"
    elif command -v sha256sum >/dev/null 2>&1; then
        actual="$(sha256sum "$file" | awk '{print $1}')"
    else
        echo "ark: warning: neither shasum nor sha256sum available; skipping checksum check" >&2
        return 0
    fi
    if [ "$actual" != "$expected" ]; then
        echo "ark: SHA-256 mismatch!" >&2
        echo "  expected: $expected" >&2
        echo "  actual:   $actual" >&2
        return 1
    fi
    return 0
}

try_prebuilt_install() {
    [ "$FROM_SOURCE" = "1" ] && return 1
    command -v curl >/dev/null 2>&1 || return 1
    command -v tar >/dev/null 2>&1 || return 1

    OS="$(uname -s)"
    ARCH="$(uname -m)"
    PLAT=""
    case "${OS}:${ARCH}" in
        Darwin:arm64|Darwin:aarch64) PLAT="macos-arm64" ;;
        Linux:x86_64|Linux:amd64)    PLAT="linux-x86_64" ;;
        Linux:aarch64|Linux:arm64)   PLAT="linux-arm64" ;;
        *) return 1 ;;
    esac

    TAG="${ARK_VERSION:-}"
    if [ -z "$TAG" ]; then
        TAG="$(curl -fsSL --connect-timeout 6 "https://api.github.com/repos/${REPO}/releases/latest" 2>/dev/null \
            | sed -n 's/.*"tag_name"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' | head -n 1 || true)"
    fi
    [ -n "$TAG" ] || return 1

    VER="${TAG#v}"
    ARCHIVE="ark-${VER}-${PLAT}.tar.gz"
    BASE_URL="https://github.com/${REPO}/releases/download/${TAG}"
    echo "==> Downloading prebuilt ark ${TAG} (${PLAT}) ..."
    curl -fsSL --connect-timeout 8 -o "$TMP_ROOT/$ARCHIVE" "$BASE_URL/$ARCHIVE" 2>/dev/null || return 1
    if curl -fsSL --connect-timeout 8 -o "$TMP_ROOT/$ARCHIVE.sha256" "$BASE_URL/$ARCHIVE.sha256" 2>/dev/null; then
        EXPECTED="$(awk '{print $1}' "$TMP_ROOT/$ARCHIVE.sha256" | head -n 1)"
        if [ -n "$EXPECTED" ]; then
            echo "==> Verifying SHA-256 checksum ..."
            verify_sha256 "$TMP_ROOT/$ARCHIVE" "$EXPECTED" || return 1
        fi
    fi

    tar -xzf "$TMP_ROOT/$ARCHIVE" -C "$TMP_ROOT" || return 1
    EXTRACTED="$TMP_ROOT/ark-${VER}-${PLAT}"
    [ -x "$EXTRACTED/ark" ] || return 1
    echo "==> Installing to $BINDIR ..."
    install_files_from_dir "$EXTRACTED"
    return 0
}

# If run directly inside a local checkout without ARK_VERSION, default to building that checkout.
SELF_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" 2>/dev/null && pwd || echo .)"
IN_CHECKOUT=0
if [ -f "$SELF_DIR/Makefile" ] && [ -d "$SELF_DIR/src" ]; then
    SRC="$SELF_DIR"
    IN_CHECKOUT=1
elif [ -f Makefile ] && [ -d src ]; then
    SRC="$(pwd)"
    IN_CHECKOUT=1
fi

INSTALLED=0
if [ "$IN_CHECKOUT" = "0" ] || [ -n "${ARK_VERSION:-}" ]; then
    if try_prebuilt_install; then
        INSTALLED=1
    else
        echo "==> Prebuilt release unavailable for this platform; falling back to source build ..."
    fi
fi

if [ "$INSTALLED" = "0" ]; then
    if [ "$IN_CHECKOUT" = "0" ]; then
        command -v git >/dev/null 2>&1 || { echo "ark: git is required to build from source" >&2; exit 1; }
        echo "==> Fetching ark source ..."
        git clone --depth 1 "https://github.com/${REPO}.git" "$TMP_ROOT/arkshell"
        SRC="$TMP_ROOT/arkshell"
    fi
    cd "$SRC"

    CXX="clang++"
    command -v clang++ >/dev/null 2>&1 || CXX="g++"
    if ! command -v "$CXX" >/dev/null 2>&1; then
        echo "ark: no C++ compiler found (need clang++ or g++)." >&2
        echo "     macOS:  xcode-select --install" >&2
        echo "     Arch:   sudo pacman -S --needed gcc make" >&2
        echo "     Debian: sudo apt install -y g++ make" >&2
        exit 1
    fi

    echo "==> Building ark with $CXX ..."
    make CXX="$CXX"
    echo "==> Installing to $BINDIR ..."
    $SUDO make install CXX="$CXX" PREFIX="$PREFIX"
fi

echo "==> Provisioning config ..."
"$BINDIR/ark" --setup

echo ""
echo "installed:  $("$BINDIR/ark" --version)  ->  $BINDIR/ark  (assh: $BINDIR/assh)"
echo "config:     ~/.config/ark/ark.config  (run \`ark-config\` to edit, \`ark-reload\` to reload)"
case ":$PATH:" in
    *":$BINDIR:"*) : ;;
    *) echo "NOTE: $BINDIR is not on your PATH — add it:  export PATH=\"$BINDIR:\$PATH\"" ;;
esac
echo ""
echo "Make ark your login shell (optional):"
echo "  echo $BINDIR/ark | sudo tee -a /etc/shells"
echo "  chsh -s $BINDIR/ark"
