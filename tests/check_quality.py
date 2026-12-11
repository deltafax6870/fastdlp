#!/usr/bin/env python3
"""Local end-to-end checks for bitrate choices and source-resolution preservation."""
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import json
import subprocess
import sys
import tempfile
import threading

ROOT = Path(__file__).resolve().parent
BINARY = Path(sys.argv[1] if len(sys.argv) > 1 else 'build/fastdlp').resolve()

class QuietHandler(SimpleHTTPRequestHandler):
    def log_message(self, *args):
        pass


def probe(path):
    return json.loads(subprocess.check_output([
        'ffprobe', '-v', 'error', '-show_streams', '-of', 'json', str(path)
    ]))['streams']


def run(url, destination, *options):
    result = subprocess.run([str(BINARY), '--run-url', url, '--out', str(destination),
                             '--accel', 'cpu', *options], capture_output=True, text=True, timeout=90)
    assert result.returncode == 0, result.stdout + result.stderr
    return next(path for path in destination.iterdir() if path.is_file())


def check_format_selection():
    # Exercise the bundled engine against advertised 8K/4K/HD formats without a network request.
    sys.path.insert(0, str(ROOT.parent / 'vendor' / 'yt-dlp'))
    from yt_dlp import YoutubeDL
    with YoutubeDL({'quiet': True, 'format_sort': ['res', 'fps', 'br']}) as ydl:
        info = {'formats': [
            {'format_id': str(height), 'url': 'https://example.com/video', 'ext': 'mp4',
             'vcodec': 'av01', 'acodec': 'none', 'height': height, 'width': height * 16 // 9,
             'fps': 30, 'tbr': 1000} for height in (1080, 2160, 4320)
        ] + [{'format_id': 'audio', 'url': 'https://example.com/audio', 'ext': 'm4a',
              'vcodec': 'none', 'acodec': 'aac', 'abr': 256}]}
        ydl.sort_formats(info)
        for selector, height in [('bv*+ba/best', 4320),
                                 ('bv*[height<=?2160]+ba/best[height<=?2160]', 2160)]:
            result = ydl._select_formats(info['formats'], ydl.build_format_selector(selector))
            assert result[-1]['height'] == height, result
        print('PASS: maximum selects advertised 8K; 2160p cap selects 4K', flush=True)


def main():
    check_format_selection()
    server = ThreadingHTTPServer(('127.0.0.1', 0), partial(QuietHandler, directory=str(ROOT / 'fixture')))
    worker = threading.Thread(target=server.serve_forever, daemon=True)
    worker.start()
    try:
        url = f'http://127.0.0.1:{server.server_port}/clip%20one.mp4'
        source = next(s for s in probe(ROOT / 'fixture' / 'clip one.mp4') if s['codec_type'] == 'video')
        with tempfile.TemporaryDirectory(prefix='fastdlp-quality-') as folder:
            root = Path(folder)
            for name, options in [
                ('auto', ['--preset', 'mp4', '--quality', 'maximum']),
                ('capped', ['--preset', 'mp4', '--max-height', '1080']),
                ('target', ['--preset', 'mp4', '--video-bitrate', '5000', '--audio-bitrate', '256']),
                ('webm', ['--preset', 'webm', '--quality', 'high']),
            ]:
                dest = root / name
                dest.mkdir()
                output = run(url, dest, *options)
                streams = probe(output)
                video = next(s for s in streams if s['codec_type'] == 'video')
                assert (video['width'], video['height']) == (source['width'], source['height']), streams
                print(f'PASS: {name} conversion preserves {video["width"]}x{video["height"]}', flush=True)
            for bitrate in (128, 320):
                dest = root / f'mp3-{bitrate}'
                dest.mkdir()
                output = run(url, dest, '--preset', 'mp3', '--audio-bitrate', str(bitrate))
                stream = probe(output)[0]
                assert int(stream['bit_rate']) == bitrate * 1000, stream
                print(f'PASS: MP3 output uses {bitrate} kb/s', flush=True)
            result = subprocess.run([str(BINARY), '--check-combo', '--video-bitrate', '-1'], capture_output=True)
            assert result.returncode == 2
            print('PASS: invalid bitrate rejected', flush=True)
    finally:
        server.shutdown()
        server.server_close()
        worker.join()

if __name__ == '__main__':
    main()
