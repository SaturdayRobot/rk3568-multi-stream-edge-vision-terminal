#!/bin/sh
# WSL development host only; validates and packages a staged board release.
set -eu

usage() {
    echo "Usage: $0 --root RELEASE_ROOT --version VERSION --output PACKAGE.tar.gz" >&2
}

ROOT=""
VERSION=""
OUTPUT=""
while [ "$#" -gt 0 ]; do
    case "$1" in
        --root) ROOT=$2; shift 2 ;;
        --version) VERSION=$2; shift 2 ;;
        --output) OUTPUT=$2; shift 2 ;;
        *) usage; exit 2 ;;
    esac
done

[ -n "$ROOT" ] && [ -n "$VERSION" ] && [ -n "$OUTPUT" ] || { usage; exit 2; }
[ -x "$ROOT/bin/rk3568_inspection_terminal" ] || { echo "missing application binary" >&2; exit 1; }
[ -f "$ROOT/config/sensors.ini" ] || { echo "missing sensors.ini" >&2; exit 1; }
[ -x "$ROOT/scripts/board/health_probe.sh" ] || { echo "missing health probe" >&2; exit 1; }
[ -x "$ROOT/scripts/board/start_all.sh" ] || { echo "missing start script" >&2; exit 1; }

if [ -d "$ROOT/data" ] && [ -n "$(find "$ROOT/data" -mindepth 1 -print -quit)" ]; then
    echo "release data/ must be empty; runtime data is managed outside OTA releases" >&2
    exit 1
fi

case "$VERSION" in
    *[!A-Za-z0-9._-]*|'') echo "invalid version" >&2; exit 1 ;;
esac

OUTPUT_DIR=$(CDPATH= cd -- "$(dirname -- "$OUTPUT")" && pwd)
OUTPUT_PATH="$OUTPUT_DIR/$(basename -- "$OUTPUT")"
tar --format=posix --sort=name --mtime='UTC 1970-01-01' \
    --owner=0 --group=0 --numeric-owner -C "$ROOT" -czf "$OUTPUT_PATH" .
sha256sum "$OUTPUT_PATH"
