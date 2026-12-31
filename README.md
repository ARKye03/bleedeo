# Bleedeo

Bleedeo is a native video player for Linux, inspired by PotPlayer: quick to respond, driven from the keyboard, and able to jump through long files without a wait. It is written in [Blood](https://github.com/anomalyco/blood) and plays files through libmpv, with VA-API hardware decoding when your GPU supports it.

It is at an early stage. Today it opens one file in a window and offers the keys below. Subtitle and image controls, a file queue and a proper interface are still to come.

## Build

You need a Wayland session and:

- Blood 0.0.28 and Clang 16 or newer
- libmpv with client API 2.6 or newer
- Rust 1.87 or newer, to build the patched `wgpu-native`
- the EGL, Wayland client and GLib development files

```sh
sh scripts/deps.sh      # slow the first time, then cached in ~/.cache/bleedeo
. scripts/env.sh
blood build
./bleedeo video.mkv     # without a file, it asks for one
```

## Keys

| Key | Action |
|---|---|
| Space | Pause or resume, or replay at the end |
| Left / Right | Jump 5 seconds back or forward |
| Ctrl + Left / Right | Jump 30 seconds |
| Shift + Left / Right | Jump 1 minute, to the nearest keyframe |
| Up / Down | Volume up or down by 5% |
| M | Mute or unmute |
| F | Toggle fullscreen |
| Esc | Quit |

## Test and measure

Run `blood test bleedeo` for the unit tests and `sh tests/run_native.sh` for the engine and GPU tests.

`scripts/measure.sh` plays the same file in Bleedeo and in plain mpv, then compares dropped frames, jump times, CPU and memory. The file must be at least 11 minutes long; `sh scripts/make_clips.sh` generates suitable ones. Keep both windows visible and the computer otherwise idle, because other work skews the numbers.

## License

[MIT](LICENSE)
