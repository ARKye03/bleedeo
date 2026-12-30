#!/bin/sh
# Compiles and runs tests/*.c against third_party/: those named as arguments, or all.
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

make_clip() { # name, seconds, lavfi graph
    ffmpeg -v error -f lavfi -i "$3" -t "$2" -c:v libx264 -pix_fmt yuv420p -colorspace bt709 -color_range tv "$out/$1.mkv"
}
make_clip clip 2 testsrc2=size=320x180:rate=30
make_clip halves 1 "color=red:size=320x90:rate=30[top];color=blue:size=320x90:rate=30[low];[top][low]vstack,scale=out_color_matrix=bt709"

host_flags() {
    echo "-g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined"
    echo "-I$ui/linux -I$ui/linux/third_party -I$ui/mac"
    for unit in shell wgpu text a11y protocols; do echo "$ui/linux/${unit}_linux.c"; done
    pkg-config --cflags --libs egl gl wayland-client wayland-server xkbcommon xcb xcb-randr harfbuzz fontconfig freetype2 dbus-1
    echo "-lm -pthread"
}

extra_flags() {
    case "$1" in
    video_surface)
        echo "-I$out $out/linux-dmabuf-protocol.c"
        host_flags
        ;;
    pick)
        echo "-g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined -I$root/engine $root/engine/pick.c"
        pkg-config --cflags --libs gio-2.0
        ;;
    engine)
        echo "-I$root/engine $root/engine/engine.c"
        host_flags
        pkg-config --cflags --libs mpv
        for call in mpv_client_api_version eglGetProcAddress pthread_create blood_linux_video_open blood_linux_video_publish; do
            echo "-Wl,--wrap=$call"
        done
        ;;
    esac
}

# Mesa and Fontconfig keep process-lifetime allocations, which are not leaks of ours.
export ASAN_OPTIONS=detect_leaks=0

failed=0
[ $# -gt 0 ] || set -- $(basename -s .c "$root"/tests/*.c)
for name; do
    src=$root/tests/$name.c
    flags=$(extra_flags "$name")
    # shellcheck disable=SC2086 # $flags is a list
    if clang -std=gnu23 -Wall -Wextra -Werror -I"$wgpu/include" "$src" -o "$out/$name" $flags \
        -L"$wgpu/lib" -Wl,-rpath,"$wgpu/lib" -lwgpu_native && "$out/$name" "$out"; then
        echo "PASS $name"
    else
        echo "FAIL $name"
        failed=1
    fi
done
exit $failed
