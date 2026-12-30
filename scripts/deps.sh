#!/bin/sh
# Builds the pinned, patched dependencies in ~/.cache/bleedeo and stages them in third_party/.
set -eu
# Git hooks and `rebase --exec` export GIT_DIR, which would aim the git commands below at this repo.
unset $(git rev-parse --local-env-vars)

WGPU_URL=https://github.com/gfx-rs/wgpu-native.git
WGPU_COMMIT=6aed50955d934ac36049ba8d002034841633ae02 # v29.0.1.1
BLOOD_URL=https://github.com/anomalyco/blood.git
BLOOD_COMMIT=c3b7430d145ebedb7248e0b92a86780d14c8c211 # v0.0.28
MIN_RUST_MINOR=87
RECIPE=2 # bump when the build or staging steps below change what lands in the cache

root=$(cd "$(dirname "$0")/.." && pwd)
cache=$HOME/.cache/bleedeo
third_party=$root/third_party

die() {
    echo "deps.sh: $*" >&2
    exit 1
}

key() { # commit, patch folder
    {
        echo "$RECIPE $1"
        for patch in "$root/patches/$2"/*.patch; do
            [ ! -e "$patch" ] || { basename "$patch"; cat "$patch"; }
        done
    } | sha256sum | cut -c1-16
}

fetch() { # url, commit, folder, git fetch options...
    url=$1 commit=$2 dir=$3
    shift 3
    git init -q "$dir"
    git -C "$dir" remote add origin "$url"
    git -C "$dir" fetch -q --depth 1 "$@" origin "$commit" || die "cannot fetch $commit from $url"
}

apply_patches() { # patch folder, checkout
    for patch in "$root/patches/$1"/*.patch; do
        [ -e "$patch" ] || continue
        git -C "$2" apply "$patch" || die "${patch#"$root/"} does not apply to the pinned $1"
    done
}

rust_minor() { # command printing the rustc version...
    "$@" 2>/dev/null | sed -n 's/^rustc 1\.\([0-9]*\)\..*/\1/p'
}

pick_toolchain() {
    if ! command -v rustup >/dev/null; then
        minor=$(rust_minor rustc --version)
        [ "${minor:-0}" -lt "$MIN_RUST_MINOR" ] || echo system
        return 0
    fi
    rustup toolchain list | cut -d' ' -f1 | while read -r name; do
        minor=$(rust_minor rustup run "$name" rustc --version)
        if [ "${minor:-0}" -ge "$MIN_RUST_MINOR" ]; then
            echo "$name"
            break
        fi
    done
}

build_wgpu() { # output folder
    # rustup would otherwise download the toolchain that wgpu-native asks for.
    export RUSTUP_AUTO_INSTALL=0
    toolchain=$(pick_toolchain)
    [ -n "$toolchain" ] || die "needs Rust 1.$MIN_RUST_MINOR or newer, from rustup or the system"
    src=$work/wgpu-native
    fetch "$WGPU_URL" "$WGPU_COMMIT" "$src"
    git -C "$src" checkout -q --detach FETCH_HEAD
    git -C "$src" submodule update -q --init --depth 1 ffi/webgpu-headers
    apply_patches wgpu-native "$src"
    rm "$src/rust-toolchain.toml"
    (
        cd "$src" &&
            CARGO_HOME=$cache/cargo CARGO_TARGET_DIR=$work/target RUSTUP_TOOLCHAIN=$toolchain \
                cargo build --release --locked
    ) || die "wgpu-native did not build"
    mkdir -p "$1/include/webgpu" "$1/lib"
    cp "$src/ffi/webgpu-headers/webgpu.h" "$src/ffi/wgpu.h" "$1/include/webgpu/"
    cp "$work/target/release/libwgpu_native.so" "$1/lib/"
    cp "$src/LICENSE.MIT" "$1/"
}

build_blood() { # output folder
    src=$work/blood
    fetch "$BLOOD_URL" "$BLOOD_COMMIT" "$src" --filter=blob:none
    git -C "$src" sparse-checkout set --no-cone /pkg/abi/ /pkg/color/ /pkg/gpu/ /pkg/motion/ /pkg/ui/ /pkg/verify/
    git -C "$src" checkout -q --detach FETCH_HEAD
    apply_patches blood "$src"
    mkdir -p "$1"
    cp -R "$src/pkg" "$1/"
}

stage() { # name, key
    built=$cache/$1-$2
    staged=$third_party/$1
    if [ "$(cat "$staged/.key" 2>/dev/null)" = "$2" ]; then return; fi
    if [ ! -d "$built" ]; then
        echo "deps.sh: building $1 ($2)" >&2
        "build_$1" "$work/out-$1"
        echo "$2" >"$work/out-$1/.key"
        mv "$work/out-$1" "$built"
    fi
    rm -rf "$staged" "$staged.new"
    cp -R "$built" "$staged.new"
    mv "$staged.new" "$staged"
}

mkdir -p "$cache" "$third_party"
exec 9>"$cache/lock"
flock 9
work=$(mktemp -d "$cache/build.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM

wgpu_key=$(key "$WGPU_COMMIT" wgpu-native)
stage wgpu "$wgpu_key"
stage blood "$(key "$BLOOD_COMMIT" blood)"

cat >"$work/wgpu-clang" <<WRAPPER
#!/bin/sh
# wgpu $wgpu_key
exec clang -DUI_LINUX_HAS_WGPU=1 -I"$third_party/wgpu/include" -L"$third_party/wgpu/lib" -Wl,-rpath,"$third_party/wgpu/lib" "\$@"
WRAPPER
chmod +x "$work/wgpu-clang"
cmp -s "$work/wgpu-clang" "$third_party/wgpu-clang" || mv "$work/wgpu-clang" "$third_party/wgpu-clang"
