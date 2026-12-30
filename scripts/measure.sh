#!/bin/sh
# Measures Bleedeo and plain mpv on the same file, one after the other, and prints one report.
# The windows have to stay visible and the computer otherwise idle: --quick, the default, takes about
# two minutes in all, and --full plays ten minutes in each player.
set -eu

usage() {
    echo "usage: sh scripts/measure.sh [--quick|--full] [--fullscreen] <file of at least 11 minutes>" >&2
    exit 2
}

full=no fullscreen=no file=
for arg; do
    case "$arg" in
    --quick) full=no ;;
    --full) full=yes ;;
    --fullscreen) fullscreen=yes ;;
    -*) usage ;;
    *) [ -z "$file" ] || usage; file=$arg ;;
    esac
done
[ -f "$file" ] || usage
file=$(realpath "$file")

cd "$(dirname "$0")/.."
sh scripts/deps.sh
. scripts/env.sh
blood build >&2

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM
: >"$work/reasons"

check_lock() { # when
    case "$(loginctl show-session "${XDG_SESSION_ID:-auto}" -p LockedHint --value 2>/dev/null)" in
    no) ;;
    yes) echo "the screen was locked $1" >>"$work/reasons" ;;
    *) echo "nobody knows whether the screen was locked $1" >>"$work/reasons" ;;
    esac
}

run() { # player, command...
    player=$1
    shift
    echo "measure.sh: measuring $player" >&2
    check_lock "before $player ran"
    if ! "$@"; then
        echo "measure.sh: no numbers for $player, so no report" >&2
        cat "$work"/*.json >&2
        exit 1
    fi
    check_lock "after $player ran"
}

measure_bleedeo() {
    set -- "$file"
    [ $fullscreen = no ] || set -- --fullscreen "$@"
    [ $full = no ] || set -- --full "$@"
    ./bleedeo --measure "$@" >"$work/bleedeo.json"
}

# The engine draws with mpv's OpenGL renderer and these options, and neither player shows controls.
# The app id and title are Bleedeo's, so that the desktop's window rules treat both alike: a rule for mpv
# could open it on a hidden workspace.
measure_mpv() {
    size=$(sed 's/.*"width":\([0-9]*\),"height":\([0-9]*\).*/\1x\2/' "$work/bleedeo.json")
    app_id=$(printf %s "$file" | LC_ALL=C tr 'A-Z ' 'a-z-') # as blood's ui makes it from the title
    mpv --no-config --vo=gpu --gpu-api=opengl --gpu-context=wayland --hwdec=vaapi --keep-open=yes --mute=yes \
        --ytdl=no --osc=no --load-scripts=no --really-quiet --no-hidpi-window-scale --geometry="$size" \
        --wayland-app-id="$app_id" --title="\$>$file" \
        --script=scripts/measure.lua --script-opts="measure-to=$work/mpv.json,measure-full=$full,measure-fullscreen=$fullscreen" \
        -- "$file" && [ -s "$work/mpv.json" ]
}

run bleedeo measure_bleedeo
run mpv measure_mpv

echo
echo "$(basename "$file"), $([ $full = yes ] && echo full || echo quick) run"
echo
set --
while read -r reason; do set -- "$@" "$reason"; done <"$work/reasons"
./bleedeo --report "$work/bleedeo.json" "$work/mpv.json" "$@"
