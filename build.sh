#!/usr/bin/env bash
# build.sh — one-shot build of the Remmina ARD plugin (standalone).
#
# Fetches Remmina's source at the requested release tag (used for its plugin
# HEADERS only — nothing from it is compiled), then builds just
# remmina-plugin-ard.so with the top-level CMakeLists.txt.  No other Remmina
# dependency (libssh, vte, spice, webkit, ...) is needed.
#
# Usage:
#   ./build.sh [options] [VERSION]
#
#   VERSION            Remmina release to build against: "1.4.44" (default),
#                      "1.4.43", "v1.4.43" ...  Must match the Remmina you run.
#   --flatpak[=SDK]    Build for the Remmina FLATPAK (org.remmina.Remmina):
#                      compile inside the org.freedesktop.Sdk flatpak so the
#                      plugin links against the same GTK/FFmpeg/PulseAudio
#                      versions the Remmina flatpak ships.  SDK is the
#                      freedesktop SDK branch (default: 26.08, matching the
#                      GNOME 51 runtime).  Needs: flatpak, and
#                      `flatpak install org.freedesktop.Sdk//<SDK>`.
#   --install          Copy the plugin into Remmina's per-user plugin dir:
#                        flatpak:  ~/.var/app/org.remmina.Remmina/config/remmina/plugins
#                        native:   ~/.config/remmina/plugins
#
# Native build requirements: see install_deps.sh (Ubuntu/Debian and Fedora):
#   a C compiler, cmake, git, pkg-config, GTK3, OpenSSL, zlib, PulseAudio and
#   FFmpeg (libavcodec/libavutil/libswscale) development files.
#
# Custom prefixes: export the usual environment first, e.g.
#   export PKG_CONFIG_PATH=/opt/prefix/lib/pkgconfig:$PKG_CONFIG_PATH
# Extra CMake options: export CMAKE_EXTRA_FLAGS="-DARD_FFMPEG_AVCODEC_LIB=..."
#
# Output:  ./build/plugin-ard/remmina-plugin-ard.so
# Re-runnable: recreates ./build every run; re-clones ./remmina if the tag changed.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REMMINA_SRC="$SCRIPT_DIR/remmina"
BUILD_DIR="$SCRIPT_DIR/build"
REPO="https://gitlab.com/Remmina/Remmina.git"
FLATPAK_APP="org.remmina.Remmina"

VERSION="1.4.44"
USE_FLATPAK=0
SDK_BRANCH="26.08"
DO_INSTALL=0

die() { echo "ERROR: $*" >&2; exit 1; }

while [ $# -gt 0 ]; do
    case "$1" in
        --flatpak)     USE_FLATPAK=1 ;;
        --flatpak=*)   USE_FLATPAK=1; SDK_BRANCH="${1#--flatpak=}" ;;
        --install)     DO_INSTALL=1 ;;
        -h|--help)     sed -n '2,/^set -euo/p' "$0" | sed '$d;s/^# \{0,1\}//'; exit 0 ;;
        -*)            die "unknown option: $1" ;;
        *)             VERSION="$1" ;;
    esac
    shift
done
TAG="v${VERSION#v}"

# ── preflight ─────────────────────────────────────────────────────────
command -v git >/dev/null 2>&1 || die "missing tool: git"
if [ "$USE_FLATPAK" = 1 ]; then
    command -v flatpak >/dev/null 2>&1 || die "missing tool: flatpak"
    flatpak info "org.freedesktop.Sdk//$SDK_BRANCH" >/dev/null 2>&1 \
        || die "SDK not installed: flatpak install org.freedesktop.Sdk//$SDK_BRANCH"
else
    for c in cmake make pkg-config cc; do
        command -v "$c" >/dev/null 2>&1 || die "missing tool: $c (see install_deps.sh)"
    done
    for pc in gtk+-3.0 libavutil libavcodec libswscale libpulse openssl zlib; do
        pkg-config --exists "$pc" 2>/dev/null \
            || die "$pc.pc not found — run install_deps.sh, or set PKG_CONFIG_PATH"
    done
fi

# ── 1. Remmina headers at the requested release ───────────────────────
if [ -d "$REMMINA_SRC/.git" ] && \
   [ "$(git -C "$REMMINA_SRC" describe --tags --exact-match 2>/dev/null || true)" = "$TAG" ]; then
    echo "==> Using existing Remmina $TAG checkout"
else
    rm -rf "$REMMINA_SRC"
    git clone --branch "$TAG" --depth 1 "$REPO" "$REMMINA_SRC"
fi

# ── 2. configure + build ──────────────────────────────────────────────
rm -rf "$BUILD_DIR"
LOCALEDIR=/usr/share/locale
[ "$USE_FLATPAK" = 1 ] && LOCALEDIR=/app/share/locale

CONFIGURE_BUILD="cmake -S '$SCRIPT_DIR' -B '$BUILD_DIR' \
    -DCMAKE_BUILD_TYPE=Release \
    -DREMMINA_SOURCE_DIR='$REMMINA_SRC' \
    -DREMMINA_RUNTIME_LOCALEDIR='$LOCALEDIR' \
    ${CMAKE_EXTRA_FLAGS:-} && cmake --build '$BUILD_DIR' -j\$(nproc)"

if [ "$USE_FLATPAK" = 1 ]; then
    echo "==> Building inside org.freedesktop.Sdk//$SDK_BRANCH for the $FLATPAK_APP flatpak"
    flatpak run --filesystem="$SCRIPT_DIR" --command=sh \
        "org.freedesktop.Sdk//$SDK_BRANCH" -c "$CONFIGURE_BUILD"
else
    echo "==> Building natively"
    bash -c "$CONFIGURE_BUILD"
fi

# ── 3. verify ─────────────────────────────────────────────────────────
PLUGIN_SO="$BUILD_DIR/plugin-ard/remmina-plugin-ard.so"
[ -f "$PLUGIN_SO" ] || die "expected artifact missing: $PLUGIN_SO"

if [ "$USE_FLATPAK" = 1 ]; then
    # Resolve the plugin's libraries INSIDE the Remmina flatpak: that is the
    # environment that will dlopen() it.
    if flatpak info "$FLATPAK_APP" >/dev/null 2>&1; then
        MISSING="$(flatpak run --filesystem="$BUILD_DIR" --command=sh "$FLATPAK_APP" \
            -c "ldd '$PLUGIN_SO' | grep 'not found'" 2>/dev/null || true)"
        if [ -n "$MISSING" ]; then
            echo "$MISSING" >&2
            die "libraries missing inside the $FLATPAK_APP flatpak — try another SDK branch (--flatpak=<branch>)"
        fi
        echo "==> All libraries resolve inside the $FLATPAK_APP flatpak"
    else
        echo "==> NOTE: $FLATPAK_APP is not installed; skipped the in-sandbox library check"
    fi
elif LD_LIBRARY_PATH= ldd "$PLUGIN_SO" | grep -q "not found"; then
    ldd "$PLUGIN_SO" | grep "not found" >&2
    die "unresolved dependencies — install the runtime packages or set LD_LIBRARY_PATH"
fi
echo "==> OK: $PLUGIN_SO"

# ── 4. optional install ───────────────────────────────────────────────
if [ "$DO_INSTALL" = 1 ]; then
    if [ "$USE_FLATPAK" = 1 ]; then
        DEST="$HOME/.var/app/$FLATPAK_APP/config/remmina/plugins"
    else
        DEST="$HOME/.config/remmina/plugins"
    fi
    mkdir -p "$DEST"
    install -m 755 "$PLUGIN_SO" "$DEST/"
    echo "==> Installed to $DEST — restart Remmina"
fi
