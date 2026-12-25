import sys
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path

workspace = Path(sys.argv[1])


class ObjectHandler(BaseHTTPRequestHandler):
    attempts = 0

    def do_GET(self):
        if self.path.split("?", 1)[0] != f"/{sys.argv[2]}/releases/retry-v1/app":
            self.send_error(404)
            return
        ObjectHandler.attempts += 1
        (workspace / "attempts").write_text(str(self.attempts), encoding="ascii")
        if self.attempts <= 2:
            self.send_error(503)
            return
        self.send_response(200)
        self.send_header("Content-Length", "3")
        self.end_headers()
        self.wfile.write(b"abc")

    def log_message(self, *args):
        pass


with HTTPServer(("127.0.0.1", 0), ObjectHandler) as server:
    (workspace / "port").write_text(str(server.server_port), encoding="ascii")
    server.serve_forever()
