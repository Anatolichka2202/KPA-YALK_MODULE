"""Local fixtures for a release server that cuts or stalls the ZIP transfer."""

import functools
import http.server
from pathlib import Path
import sys
import time


class Handler(http.server.SimpleHTTPRequestHandler):
    def do_GET(self):
        stalled = self.path.startswith("/stall/")
        self.path = self.path.removeprefix("/stall") if stalled else self.path
        if not self.path.endswith(".zip"):
            return super().do_GET()
        source = Path(self.translate_path(self.path))
        self.send_response(200)
        self.send_header("Content-Length", str(source.stat().st_size))
        self.end_headers()
        with source.open("rb") as stream:
            self.wfile.write(stream.read(256 * 1024))
            self.wfile.flush()
        if stalled:
            Path(sys.argv[3]).touch()
            time.sleep(15)
        self.close_connection = True


with http.server.ThreadingHTTPServer(
    ("127.0.0.1", 0), functools.partial(Handler, directory=sys.argv[1])
) as httpd:
    Path(sys.argv[2]).write_text(str(httpd.server_port))
    httpd.serve_forever()
