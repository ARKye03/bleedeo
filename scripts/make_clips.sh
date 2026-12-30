#!/bin/sh
# Writes the clips that scripts/measure.sh is meant for, 12 minutes each, to ~/.cache/bleedeo/clips.
set -eu

dir=$HOME/.cache/bleedeo/clips
loop=20 # seconds that are encoded, then repeated
times=36

mkdir -p "$dir"
work=$(mktemp -d "$dir/new.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM

for fps in 24 60; do
    clip=$dir/4k$fps.mkv
    [ ! -e "$clip" ] || continue
    echo "make_clips.sh: encoding $clip" >&2
    # The noise keeps the encoder from finishing far below the bitrate.
    nice ffmpeg -nostdin -y -v error -f lavfi -i "testsrc2=size=3840x2160:rate=$fps,noise=alls=12:allf=t" -t "$loop" \
        -c:v libx265 -preset superfast -b:v 8M -maxrate 12M -bufsize 16M -g $((fps * 5)) -x265-params log-level=error \
        -pix_fmt yuv420p -colorspace bt709 -color_primaries bt709 -color_trc bt709 -color_range tv "$work/loop.mkv"
    ffmpeg -nostdin -y -v error -stream_loop $((times - 1)) -i "$work/loop.mkv" -f lavfi -i anullsrc=r=48000:cl=stereo \
        -map 0:v -map 1:a -c:v copy -c:a aac -t $((loop * times)) "$work/clip.mkv"
    mv "$work/clip.mkv" "$clip"
done
ls -lh "$dir"/4k*.mkv
