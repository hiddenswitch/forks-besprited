#!/bin/sh
# Run inside the Dockerfile toolchain with a writable vcpkg checkout and build dir.
set -eu
source_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
: "${VCPKG_ROOT:?Set VCPKG_ROOT to the pinned vcpkg checkout}"
: "${BUILD_DIR:?Set BUILD_DIR to an absolute out-of-tree directory}"
triplet=besprited-wasm
"$VCPKG_ROOT/vcpkg" install --classic --overlay-triplets="$source_dir/emscripten" --triplet "$triplet" \
  'libarchive[core]' tinyxml2 pixman zlib libpng 'freetype[core]' giflib libjpeg-turbo \
  'libwebp[core,libwebpmux]' 'sdl3[core,emscripten-pthreads]' 'sdl3-image[core,png,jpeg,webp]'
cmake -G Ninja -S "$source_dir" -B "$BUILD_DIR/host" -DGEN_ONLY=ON \
  -DWITH_DESKTOP_INTEGRATION=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build "$BUILD_DIR/host" --target gen
cmake -G Ninja -S "$source_dir" -B "$BUILD_DIR/web" \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
  -DVCPKG_TARGET_TRIPLET="$triplet" -DVCPKG_OVERLAY_TRIPLETS="$source_dir/emscripten" \
  -DVCPKG_CHAINLOAD_TOOLCHAIN_FILE="$EMSDK/upstream/emscripten/cmake/Modules/Platform/Emscripten.cmake" \
  -DBESPRITED_GENERATOR="$BUILD_DIR/host/bin/gen" \
  -DWITH_DESKTOP_INTEGRATION=OFF -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_FLAGS="-pthread -fwasm-exceptions" -DCMAKE_CXX_FLAGS="-pthread -fwasm-exceptions"
cmake --build "$BUILD_DIR/web" --target besprited
