#!/usr/bin/env python3
"""Local fixture server: static files + throttled /slow* paths for cancel tests."""
import http.server, socketserver, sys, time, os

ROOT = sys.argv[2] if len(sys.argv) > 2 else "tests/fixture"
PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8765

class H(http.server.SimpleHTTPRequestHandler):
    def __init__(self, *a, **kw):
        super().__init__(*a, directory=ROOT, **kw)
    def log_message(self, fmt, *args):
        sys.stderr.write("[serve] " + fmt % args + "\n")
    def do_GET(self):
        if "/slow" in self.path:
            # throttle: stream big-slow.mp4 at ~150 KiB/s
            path = os.path.join(ROOT, "big-slow.mp4")
            if not os.path.exists(path):
                self.send_error(404); return
            size = os.path.getsize(path)
            rng = self.headers.get("Range")
            start, end = 0, size - 1
            code = 200
            if rng and rng.startswith("bytes="):
                spec = rng[6:].split(",")[0]
                a, _, b = spec.partition("-")
                if a: start = int(a)
                if b: end = int(b)
                code = 206
            length = end - start + 1
            self.send_response(code)
            self.send_header("Content-Type", "video/mp4")
            self.send_header("Content-Length", str(length))
            self.send_header("Accept-Ranges", "bytes")
            if code == 206:
                self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
            self.end_headers()
            try:
                with open(path, "rb") as f:
                    f.seek(start)
                    remaining = length
                    while remaining > 0:
                        chunk = f.read(min(16384, remaining))
                        if not chunk: break
                        self.wfile.write(chunk)
                        remaining -= len(chunk)
                        time.sleep(0.11)  # ~150 KiB/s
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        return super().do_GET()

class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True

if __name__ == "__main__":
    with Server(("127.0.0.1", PORT), H) as srv:
        print(f"serving {ROOT} on http://127.0.0.1:{PORT}", flush=True)
        srv.serve_forever()
