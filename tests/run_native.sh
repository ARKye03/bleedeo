#!/bin/sh
# Compiles and runs every tests/*.c against third_party/.
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
wgpu=$root/third_party/wgpu
ui=$root/third_party/blood/pkg/ui
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

protocol() { # name, xml
    wayland-scanner server-header "$2" "$out/$1-server-protocol.h"
    wayland-scanner private-code "$2" "$out/$1-protocol.c"
}
protocols=$(pkg-config --variable=pkgdatadir wayland-protocols)/stable
protocol xdg-shell "$protocols/xdg-shell/xdg-shell.xml"
protocol linux-dmabuf "$protocols/linux-dmabuf/linux-dmabuf-v1.xml"

extra_flags() {
    case "$1" in
    video_surface)
        echo "-g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined"
        echo "-I$out $out/linux-dmabuf-protocol.c"
        echo "-I$ui/linux -I$ui/linux/third_party -I$ui/mac"
        for unit in shell wgpu text a11y protocols; do echo "$ui/linux/${unit}_linux.c"; done
        pkg-config --cflags --libs egl gl wayland-client wayland-server xkbcommon xcb xcb-randr harfbuzz fontconfig freetype2 dbus-1
        echo "-lm -pthread"
        ;;
    esac
}

# Mesa and Fontconfig keep process-lifetime allocations, which are not leaks of ours.
export ASAN_OPTIONS=detect_leaks=0

failed=0
for src in "$root"/tests/*.c; do
    name=$(basename "$src" .c)
    flags=$(extra_flags "$name")
    # shellcheck disable=SC2086 # $flags is a list
    if clang -std=gnu23 -Wall -Wextra -Werror -I"$wgpu/include" "$src" -o "$out/$name" $flags \
        -L"$wgpu/lib" -Wl,-rpath,"$wgpu/lib" -lwgpu_native && "$out/$name"; then
        echo "PASS $name"
    else
        echo "FAIL $name"
        failed=1
    fi
done
exit $failed
