#!/usr/bin/env bash
# install_deps.sh — install the build dependencies of the Remmina ARD plugin
# for a NATIVE build (./build.sh).  Supports Debian/Ubuntu (apt) and
# Fedora/RHEL-family (dnf).
#
# The standalone build compiles only the plugin, so the list is short:
#   toolchain   C compiler, make, cmake, git, pkg-config
#   GTK3        plugin API headers include <gtk/gtk.h>
#   OpenSSL     SRP / AES / PBKDF2 (ard_crypto.c)
#   zlib        <zlib.h>
#   PulseAudio  remote-audio sink
#   FFmpeg      libavcodec / libavutil / libswscale (H.264 video path)
#
# You do NOT need this for `./build.sh --flatpak` (that builds inside the
# freedesktop SDK flatpak, which already carries all of the above).
#
# Notes:
#  * Ubuntu/Debian: the apt list is the subset of the previous (Ubuntu 24.04)
#    list that the standalone build needs; the subset itself is untested there.
#  * Fedora: the dnf package names are untested (the plugin itself was built
#    and verified through ./build.sh --flatpak).
#  * Fedora: stock ffmpeg-free ships NO H.264 decoder.  For video on a native
#    Fedora install enable RPM Fusion and install libavcodec-freeworld.
#    (The Remmina flatpak gets H.264 from the codecs-extra extension.)
#  * Remmina itself (>= the release you build against) must be installed
#    separately; this script does not install it.
#
# Usage:  sudo ./install_deps.sh

set -euo pipefail

if [ "$(id -u)" -ne 0 ]; then
    echo "ERROR: please run as root, e.g.:  sudo $0" >&2
    exit 1
fi

# shellcheck disable=SC1091
. /etc/os-release 2>/dev/null || true
FAMILY="${ID:-} ${ID_LIKE:-}"

case "$FAMILY" in
    *debian*|*ubuntu*)
        PKGS=(
            build-essential cmake git pkg-config
            libgtk-3-dev
            libssl-dev
            zlib1g-dev
            libpulse-dev
            libavutil-dev libavcodec-dev libswscale-dev
        )
        echo "==> apt-get update"
        apt-get update
        echo "==> Installing ${#PKGS[@]} packages"
        DEBIAN_FRONTEND=noninteractive apt-get install -y "${PKGS[@]}"
        ;;
    *fedora*|*rhel*|*centos*)
        PKGS=(
            gcc make cmake git pkgconf-pkg-config
            gtk3-devel
            openssl-devel
            zlib-devel
            pulseaudio-libs-devel
            libavcodec-free-devel libavutil-free-devel libswscale-free-devel
        )
        echo "==> Installing ${#PKGS[@]} packages with dnf"
        dnf install -y "${PKGS[@]}"
        ;;
    *)
        echo "ERROR: unsupported distribution (${PRETTY_NAME:-unknown})." >&2
        echo "       Install: C compiler, make, cmake, git, pkg-config and the" >&2
        echo "       development files for GTK3, OpenSSL, zlib, PulseAudio and" >&2
        echo "       FFmpeg (libavcodec, libavutil, libswscale)." >&2
        exit 1
        ;;
esac

echo
echo "==> Verifying required pkg-config modules…"
FAIL=0
for m in gtk+-3.0 openssl zlib libpulse libavcodec libavutil libswscale; do
    if pkg-config --exists "$m" 2>/dev/null; then
        echo "    OK   $m $(pkg-config --modversion "$m")"
    else
        echo "    MISSING: $m" >&2
        FAIL=1
    fi
done
for tool in gcc make cmake git pkg-config; do
    command -v "$tool" >/dev/null 2>&1 || { echo "    MISSING: $tool" >&2; FAIL=1; }
done

if [ "$FAIL" -ne 0 ]; then
    echo "ERROR: some dependencies are missing." >&2
    exit 1
fi

echo "==> All dependencies installed. You can now run ./build.sh"
