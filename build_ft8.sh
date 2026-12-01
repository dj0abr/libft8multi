#!/usr/bin/env bash
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
build_root=${LIBFT8MULTI_BUILD_ROOT:-"$root/build"}
cmake -S "$root" -B "$build_root/core" -DCMAKE_BUILD_TYPE=Release
cmake --build "$build_root/core" --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-$(nproc)}"
ctest --test-dir "$build_root/core" --output-on-failure
cmake --install "$build_root/core" --prefix "$build_root/install"

