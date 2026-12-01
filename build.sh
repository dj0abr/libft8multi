#!/usr/bin/env bash
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
build_root=${LIBFT8MULTI_BUILD_ROOT:-"$root/build"}
"$root/build_ft8.sh"
cmake -S "$root/examples" -B "$build_root/examples" -DCMAKE_BUILD_TYPE=Release \
  -Dlibft8multi_ROOT="$build_root/install"
cmake --build "$build_root/examples" --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-$(nproc)}"
QT_QPA_PLATFORM=offscreen ctest --test-dir "$build_root/examples" --output-on-failure

