# Development

## Repository layout

| Path | Purpose |
| --- | --- |
| `src/main.c` | GTK interface, job queue, and subprocess pipeline |
| `meson.build` | Build, resources, installation, and regression targets |
| `data/` | GResource manifest and desktop launcher |
| `assets/` | Application icon and repository graphics |
| `vendor/yt-dlp` | Pinned download-engine submodule |
| `tests/` | Local fixtures, engine regressions, and media checks |
| `screenshot*.png` | Reviewed application previews |

## Build

```sh
git submodule update --init --recursive
meson setup build
meson compile -C build
```

GTK4 4.12 or newer, GIO Unix, Python 3, FFmpeg, and ffprobe are required. The SVG application icon is compiled into both the application and GUI regression executable. Changing the icon or resource manifest causes Meson to regenerate the resource source.

The installed launcher is `io.github.fastdlp.desktop`; its icon name and the GTK application ID are both `io.github.fastdlp`.

## Validation

Engine and GUI regressions:

```sh
meson test -C build --print-errorlogs
```

The GUI regression is enabled when `xvfb-run` is available. It runs in a virtual display.

Local download/conversion checks:

```sh
bash tests/run_tests.sh ./build/fastdlp
python3 tests/check_quality.py ./build/fastdlp
```

The fixture script generates synthetic media with FFmpeg and serves it locally. These checks cover conversion, cancellation, retrying, filename handling, bitrate choices, and resolution preservation.

Sanitizer build:

```sh
meson setup build-asan -Db_sanitize=address,undefined
meson compile -C build-asan
ASAN_OPTIONS=detect_leaks=0 meson test -C build-asan --print-errorlogs
```

## Useful command-line checks

```sh
./build/fastdlp --version
./build/fastdlp --check-urls urls.txt
./build/fastdlp --check-combo --muxer mp4 --venc libx264 --aenc aac
```

`--max-height` accepts `max`, `auto`, `0`, or an offered resolution limit. `--quality` accepts `maximum`, `high`, or `balanced`. Video and audio bitrate values are in kb/s; `auto` or `0` selects automatic behavior.

## Executable discovery

For custom installations, the application supports `FASTDLP_YTDLP_DIR`, `FASTDLP_YTDLP_MAIN`, `FASTDLP_FFMPEG`, `FASTDLP_FFPROBE`, and `FASTDLP_PYTHON`. Values are local configuration and should stay outside commits.

## Working on the UI

Use the preview switches to set a window size, output folder, preset, and demo URLs. Generate previews with synthetic local media and a neutral destination path. Published screenshots should show the actual interface and contain no personal paths, accounts, or device details.

Keep generated fixtures, build products, logs, local configuration, and scratch output out of version control. Do not add private files when updating screenshots or changing the resource manifest.
