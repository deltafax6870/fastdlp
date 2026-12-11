<p align="center">
  <picture>
    <source media="(prefers-color-scheme: light)" srcset="assets/wordmark-light.svg">
    <img src="assets/wordmark-dark.svg" alt="fastdlp" width="340">
  </picture>
</p>

<p align="center"><strong>Download media. Choose your format. Keep control.</strong></p>
<p align="center">A native Linux downloader and media converter built with C, GTK4, yt-dlp, and FFmpeg.</p>
<p align="center"><a href="#preview">Preview</a> · <a href="#build-and-run">Build</a> · <a href="#quality-and-formats">Quality and formats</a> · <a href="docs/DEVELOPMENT.md">Development</a></p>

## Preview

![fastdlp showing its download queue, output formats, and quality controls](screenshot.png)

<p align="center"><a href="screenshot-narrow.png">Compact layout</a> · <a href="screenshot-converting.png">Conversion in progress</a></p>

## What it does

- **Queue multiple links.** Paste one URL per line, review validation, and add them with `Ctrl+Enter`.
- **Choose the output.** Keep the original streams, remux without re-encoding, or convert video and audio with format presets.
- **Control quality.** Select maximum available resolution, conversion quality, and video or audio bitrate targets.
- **Follow every job.** See download and conversion progress, speed, errors, output paths, and encoder details.
- **Manage the queue.** Cancel work, retry failures, open finished files in their folder, and clear finished rows.
- **Keep settings per job.** Each queued item saves its own output settings, so later changes apply to new jobs.

<p align="center"><img src="assets/features.svg" alt="Bulk queues, flexible output formats, and accelerated conversion" width="100%"></p>

## Build and run

Install a C compiler, Git, Meson, Ninja, Python 3, FFmpeg with ffprobe, and development packages for **GTK4 4.12 or newer** and **GIO Unix**. Meson finds the libraries through `pkg-config`.

```sh
git clone --recurse-submodules https://github.com/deltafax6870/fastdlp.git
cd fastdlp
meson setup build
meson compile -C build
./build/fastdlp
```

If you already cloned the repository, initialize its pinned download engine first:

```sh
git submodule update --init --recursive
```

### Install for your user

```sh
meson configure build --prefix="$HOME/.local"
meson install -C build
```

The installation includes the executable, yt-dlp, an application-menu launcher, and the fastdlp icon. Make sure `$HOME/.local/bin` is in your `PATH`.

The SVG application icon is also embedded in the executable with GResource. The build-tree app can load it directly, and the installed desktop launcher uses the same icon identity.

## Use the app

1. Paste video or audio URLs, one per line.
2. Choose a format and destination folder.
3. Set the download resolution, conversion quality, or bitrate targets.
4. Select **Add to queue**, then **Start queue**.

Use **Advanced** to choose a container, video encoder, audio encoder, and acceleration mode. Job details explain failures and any software fallback. Closing the app stops its running jobs.

## Quality and formats

| Setting | Choices |
| --- | --- |
| Download resolution | Maximum available, or limits from 480p through 4320p |
| Conversion quality | Very high, High, Balanced |
| Video bitrate | Automatic quality control, or 2, 5, 10, 20, 40, 80 Mb/s |
| Audio bitrate | Automatic, or 128, 192, 256, 320 kb/s |
| Video presets | MP4 H.264, MP4 HEVC, MKV, WebM |
| Audio presets | MP3, AAC/M4A, FLAC, Opus |
| Stream handling | Original/best quality, stream copy, custom conversion |

**Maximum available** selects the highest resolution offered by the source. Conversion preserves the downloaded dimensions and frame rate. An explicit bitrate target overrides automatic quality control for that stream. Lossless and copied streams retain their own encoding rules.

Use **Original / best quality** to keep the downloaded streams without re-encoding. Use **Very high** quality with automatic video bitrate when converting for quality rather than a fixed bitrate target.

## Command line

Download and convert without opening a window:

```sh
./build/fastdlp --run-url URL --out ./downloads --preset mp4 \
  --max-height max --quality maximum --video-bitrate auto --audio-bitrate 320
```

Process a file containing one URL per line:

```sh
./build/fastdlp --run-queue urls.txt --out ./downloads --preset original
```

[Development and validation commands](docs/DEVELOPMENT.md) cover the local fixture suite, engine regressions, format checks, and sanitizer builds.

## Under the hood

GTK4 provides the native interface. yt-dlp handles downloads, FFmpeg handles conversion, and ffprobe checks finished media before publication. Jobs use isolated temporary directories, and filename collisions preserve existing files.

The yt-dlp checkout is pinned as a Git submodule. fastdlp locates it in the source tree or installation, with a system `yt-dlp` fallback. See the [development guide](docs/DEVELOPMENT.md) for executable overrides and repository layout.
