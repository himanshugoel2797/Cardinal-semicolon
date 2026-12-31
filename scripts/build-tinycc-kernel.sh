#!/usr/bin/env bash
# Build a bootable kernel image whose C portion is compiled by TinyCC.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cmake --build "$ROOT/utils_build" --target tinycc_kernel_image
"$ROOT/utils_build/tinycc_kernel_image/tinycc_kernel_image" \
  "$ROOT/build/kernel/kernel.bin" "$ROOT/build/kernel/kernel-tinycc.bin"
