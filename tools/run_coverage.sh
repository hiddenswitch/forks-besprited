#!/usr/bin/env bash
# Collect C++ gcov line/branch coverage for Besprited's shared document engine
# and native worker across both ctest unit tests and server integration/chaos tests.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD_DIR=${1:-"$ROOT/build-coverage"}
if [ "$#" -ge 1 ]; then shift; fi
ASEPRITE_BIN=${ASEPRITE:-aseprite}

cmake -S "$ROOT" -B "$BUILD_DIR" -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug \
  -DENABLE_TESTS=ON \
  -DENABLE_COVERAGE=ON \
  -DWITH_DESKTOP_INTEGRATION=OFF \
  "$@"

cmake --build "$BUILD_DIR" --target besprited-document-server document_api_tests ase_format_tests render_tests sprite_tests scroll_pixels_tests

# Reset stale .gcda counters so the report reflects this run only.
find "$BUILD_DIR" -name '*.gcda' -delete

SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy \
  ctest --test-dir "$BUILD_DIR" -R '(document_api|ase_format|render|sprite|scroll_pixels)_tests' --output-on-failure

WORKER="$BUILD_DIR/bin/besprited-document-server"
if command -v python3 >/dev/null && python3 -c "import websockets" 2>/dev/null; then
  ASEPRITE="$ASEPRITE_BIN" python3 "$ROOT/server/run_coverage.py" "$WORKER" --no-html
fi

echo "=== C++ gcov summary for shared-document modules ==="
for obj in \
  "$BUILD_DIR/src/CMakeFiles/besprited-document-server.dir/main/document_server.cpp.o" \
  "$BUILD_DIR/src/app/CMakeFiles/app-lib.dir/document_engine.cpp.o" \
  "$BUILD_DIR/src/app/CMakeFiles/app-lib.dir/document_inspection.cpp.o" \
  "$BUILD_DIR/src/app/CMakeFiles/app-lib.dir/file/ase_format.cpp.o"; do
  if [ -f "${obj%.o}.o" ] && [ -f "${obj%.o}.gcno" ]; then
    echo "--- $(basename "$obj") ---"
    (cd "$(dirname "$obj")" && gcov -b -n "$(basename "$obj")" | grep -A3 -E "File '.*(document_server|document_engine|document_inspection|ase_format)\.cpp'" || true)
  fi
done
