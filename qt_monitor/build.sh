#!/bin/bash
# RK3568 Qt monitor panel - board-side build/install helper.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
BUILD_DIR="$SCRIPT_DIR/build"
INSTALL_PREFIX=""

while [ "$#" -gt 0 ]; do
    case "$1" in
        --install-prefix)
            INSTALL_PREFIX="${2:-}"
            shift 2
            ;;
        -h|--help)
            echo "Usage: $0 [--install-prefix /userdata/rk3568_inspection_terminal]"
            exit 0
            ;;
        *)
            echo "Unknown argument: $1" >&2
            exit 1
            ;;
    esac
done

echo "======================================"
echo "RK3568 Qt monitor build"
echo "======================================"

ARCH="$(uname -m 2>/dev/null || echo unknown)"
case "$ARCH" in
    aarch64|arm64) ;;
    *)
        echo "[info] host arch is $ARCH; use a Qt5 cross environment for PC builds"
        ;;
esac

if ! command -v cmake >/dev/null 2>&1; then
    echo "[error] cmake is required" >&2
    exit 1
fi

if ! command -v "${CXX:-c++}" >/dev/null 2>&1; then
    if command -v apt-get >/dev/null 2>&1; then
        echo "[deps] installing build-essential..."
        apt-get update
        DEBIAN_FRONTEND=noninteractive apt-get install -y build-essential
    else
        echo "[error] C++ compiler is required" >&2
        exit 1
    fi
fi

if ! pkg-config --exists Qt5Core 2>/dev/null; then
    if command -v apt-get >/dev/null 2>&1; then
        echo "[deps] installing Qt5 development packages..."
        apt-get update
        DEBIAN_FRONTEND=noninteractive apt-get install -y \
            qtbase5-dev qtbase5-dev-tools libqt5widgets5 libqt5gui5 \
            libqt5core5a fonts-noto-cjk
    else
        echo "[error] Qt5 development packages are required" >&2
        exit 1
    fi
else
    echo "[ok] Qt5 detected"
fi

echo "[1/2] configuring..."
rm -rf "$BUILD_DIR"
mkdir -p "$BUILD_DIR"
cd "$BUILD_DIR"
cmake .. -DCMAKE_BUILD_TYPE=Release

echo "[2/2] building..."
cmake --build . -j"$(nproc)"

if [ -n "$INSTALL_PREFIX" ]; then
    echo "[install] $INSTALL_PREFIX"
    cmake --install . --prefix "$INSTALL_PREFIX"
fi

echo "======================================"
echo "[done] rk3568_monitor build complete"
echo "======================================"
echo "Run:"
echo "  $BUILD_DIR/rk3568_monitor"
echo "  QT_QPA_PLATFORM=linuxfb:fb=/dev/fb0 $BUILD_DIR/rk3568_monitor"
