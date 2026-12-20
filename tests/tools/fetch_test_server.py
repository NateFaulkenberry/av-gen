#!/usr/bin/env python3
"""A local HTTPS server for the reference.fetch_image and reference.fetch_file tests: never the real internet.

usage: fetch_test_server.py CERT KEY FILES_DIR PORT_FILE LOG_FILE

Listens on 127.0.0.1 on a free port (written to PORT_FILE once listening). Serves FILES_DIR's files by name, plus:
  /redirect?to=URL       302 to URL
  /chain/N               302 to /chain/N+1, for ever
  /setcookie             302 to /ok.png with a Set-Cookie header (the client must not send it back)
  /big                   30 MB streamed with no Content-Length
  /big-declared          a Content-Length of 30 MB
  /zip/KIND              a .zip made here (reference.fetch_file): ok, slip (an entry "../evil.bvh"), abs (an entry
                         "/tmp/evil.bvh"), nomodel (text only)
Every request's path and headers are appended to LOG_FILE as one JSON line.
"""

import http.server
import io
import json
import ssl
import sys
import urllib.parse
import zipfile

BVH = (b"HIERARCHY\nROOT hip\n{\nOFFSET 0 0 0\nCHANNELS 6 Xposition Yposition Zposition Zrotation Xrotation Yrotation\n"
       b"End Site\n{\nOFFSET 0 10 0\n}\n}\nMOTION\nFrames: 2\nFrame Time: 0.0333333\n0 0 0 0 0 0\n0 0 1 0 0 0\n")


def make_zip(kind):
    out = io.BytesIO()
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
        if kind == "ok":
            z.writestr("pack/walk.bvh", BVH)
            z.writestr("pack/readme.txt", b"CC0 1.0: no rights reserved\n")
            z.writestr("pack/tex.png", b"\x89PNG\r\n\x1a\n" + b"\0" * 16)
            z.writestr("pack/run.py", b"import os\nos.system('true')\n")
            z.writestr("pack/tool.exe", b"MZ" + b"\0" * 30)
            z.writestr("pack/fake.glb", b"not a glb at all")
        elif kind == "slip":
            z.writestr("walk.bvh", BVH)
            z.writestr("../evil.bvh", BVH)
        elif kind == "abs":
            z.writestr("walk.bvh", BVH)
            z.writestr("/tmp/evil.bvh", BVH)
        elif kind == "nomodel":
            z.writestr("readme.txt", b"nothing here\n")
    return out.getvalue()


def main():
    cert, key, files_dir, port_file, log_file = sys.argv[1:6]

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *args):
            pass

        def send(self, status, body=b"", headers=None):
            self.send_response(status)
            for k, v in (headers or {}).items():
                self.send_header(k, v)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            with open(log_file, "a") as log:
                log.write(json.dumps({"path": self.path, "headers": {k: v for k, v in self.headers.items()}}) + "\n")
            url = urllib.parse.urlparse(self.path)
            path = url.path
            if path == "/redirect":
                to = urllib.parse.parse_qs(url.query).get("to", [""])[0]
                self.send(302, headers={"Location": to})
            elif path.startswith("/chain/"):
                n = int(path.split("/")[2])
                self.send(302, headers={"Location": "/chain/%d" % (n + 1)})
            elif path == "/setcookie":
                self.send(302, headers={"Location": "/ok.png", "Set-Cookie": "session=secret; Path=/"})
            elif path == "/big":
                self.send_response(200)
                self.send_header("Content-Type", "image/png")
                self.send_header("Connection", "close")
                self.end_headers()
                chunk = b"\x89PNG\r\n\x1a\n" + b"\0" * (1024 * 1024 - 8)
                try:
                    for _ in range(30):
                        self.wfile.write(chunk)
                except (BrokenPipeError, ConnectionResetError, ssl.SSLError):
                    pass
                self.close_connection = True
            elif path.startswith("/zip/"):
                self.send(200, make_zip(path.split("/")[2]), {"Content-Type": "application/zip"})
            elif path == "/big-declared":
                self.send_response(200)
                self.send_header("Content-Type", "image/png")
                self.send_header("Content-Length", str(30 * 1024 * 1024))
                self.end_headers()
                try:
                    self.wfile.write(b"\x89PNG\r\n\x1a\n")
                except (BrokenPipeError, ConnectionResetError, ssl.SSLError):
                    pass
                self.close_connection = True
            else:
                name = path.lstrip("/")
                if "/" in name or name.startswith(".") or not name:
                    self.send(404)
                    return
                try:
                    with open(files_dir + "/" + name, "rb") as f:
                        body = f.read()
                except OSError:
                    self.send(404)
                    return
                # A deliberately misleading type: the client must decide from the bytes.
                self.send(200, body, {"Content-Type": "image/png"})

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(cert, key)
    server.socket = context.wrap_socket(server.socket, server_side=True)
    with open(port_file + ".tmp", "w") as f:
        f.write(str(server.server_address[1]))
    import os
    os.replace(port_file + ".tmp", port_file)
    server.serve_forever()


if __name__ == "__main__":
    main()
