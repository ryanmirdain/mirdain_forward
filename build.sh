#!/bin/sh
# Builds Mirdain Forward and relaunches it against production: the API at api.mirdainsystems.com,
# the slicer at slicer.mirdainsystems.com and Gwaith at gwaith.mirdainsystems.com.
# ./build.sh dev uses local ones instead: the API at http://localhost:8000, the slicer at
# http://localhost:5173/ and Gwaith at http://localhost:8001, and makes the web views inspectable
# from Safari's Develop menu.
# For others: FORWARD_API_URL=http://localhost:8010 FORWARD_SLICER_URL=http://localhost:5181/ ./build.sh
# Every URL is passed on each run: CMake keeps a cached value from an earlier configure otherwise.
set -e
cd "$(dirname "$0")"
case "${1:-}" in
    dev) api=http://localhost:8000 slicer=http://localhost:5173/ gwaith=http://localhost:8001 inspector=ON ;;
    "") api="${FORWARD_API_URL:-https://api.mirdainsystems.com}" slicer="${FORWARD_SLICER_URL:-https://slicer.mirdainsystems.com/}" gwaith="${FORWARD_GWAITH_URL:-https://gwaith.mirdainsystems.com}" inspector=OFF ;;
    *) echo "Usage: $0 [dev]" >&2; exit 1 ;;
esac
cmake -S . -B build -DCMAKE_PREFIX_PATH="$(brew --prefix qt)" -DFORWARD_API_URL="$api" -DFORWARD_SLICER_URL="$slicer" -DFORWARD_GWAITH_URL="$gwaith" \
    -DFORWARD_WEB_INSPECTOR="$inspector"
cmake --build build --parallel
pkill -f "Mirdain Slicer.app/Contents/MacOS" || true
sleep 1
open "build/Mirdain Slicer.app"
