#!/bin/sh
# Compiles and runs every tests/*.c against third_party/wgpu.
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
wgpu=$root/third_party/wgpu
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

failed=0
for src in "$root"/tests/*.c; do
    name=$(basename "$src" .c)
    if clang -std=gnu23 -Wall -Wextra -Werror -I"$wgpu/include" "$src" -o "$out/$name" \
        -L"$wgpu/lib" -Wl,-rpath,"$wgpu/lib" -lwgpu_native && "$out/$name"; then
        echo "PASS $name"
    else
        echo "FAIL $name"
        failed=1
    fi
done
exit $failed
