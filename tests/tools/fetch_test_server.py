#!/usr/bin/env python3
"""A local HTTPS server for the reference.fetch_image, reference.fetch_file and web.read_page tests: never the real internet.

usage: fetch_test_server.py CERT KEY FILES_DIR PORT_FILE LOG_FILE

Listens on 127.0.0.1 on a free port (written to PORT_FILE once listening). Serves FILES_DIR's files by name, plus:
  /redirect?to=URL       302 to URL
  /chain/N               302 to /chain/N+1, for ever
  /setcookie             302 to /ok.png with a Set-Cookie header (the client must not send it back)
  /big                   30 MB streamed with no Content-Length
  /big-declared          a Content-Length of 30 MB
  /as?type=T&file=NAME   NAME with exactly the Content-Type T ("" sends none)
  /slow                  headers, and then a byte a second
  /zip/KIND              a .zip made here (reference.fetch_file): ok, slip (an entry "../evil.bvh"), abs (an entry
                         "/tmp/evil.bvh"), nomodel (text only)
Every request's path and headers are appended to LOG_FILE as one JSON line.
"""

import http.server
import io
import json
import ssl
import sys
import struct
import time
import urllib.parse
import zipfile
import zlib

BVH = (b"HIERARCHY\nROOT hip\n{\nOFFSET 0 0 0\nCHANNELS 6 Xposition Yposition Zposition Zrotation Xrotation Yrotation\n"
       b"End Site\n{\nOFFSET 0 10 0\n}\n}\nMOTION\nFrames: 2\nFrame Time: 0.0333333\n0 0 0 0 0 0\n0 0 1 0 0 0\n")


def tiny_png(w=4, h=4, v=128):
    """A valid small grey PNG."""
    raw = b"".join(b"\x00" + bytes([v]) * (w * 3) for _ in range(h))

    def chunk(kind, data):
        body = kind + data
        return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF)

    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))


EXR = b"\x76\x2f\x31\x01" + b"\x02\x00\x00\x00" + b"\0" * 24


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
        elif kind == "tex":
            # ambientCG's layout: one flat set, both normal conventions, and the extras its zips carry.
            for suffix in ("Color", "NormalGL", "NormalDX", "Roughness", "AmbientOcclusion", "Displacement", "Metalness"):
                z.writestr("Moss001_2K-PNG_%s.png" % suffix, tiny_png())
            z.writestr("Moss001_2K-PNG_Extra.exr", EXR)
            z.writestr("Moss001_2K-PNG.usdc", b"PXR-USDC")
            z.writestr("Moss001_2K-PNG.mtlx", b"<materialx/>")
            z.writestr("Moss001.png", b"#!/bin/sh\necho not a picture\n")
            z.writestr("preview.mp4", b"\0\0\0\x18ftypmp42")
            z.writestr("license.txt", b"CC0\n")
            z.writestr("run.sh", b"#!/bin/sh\ntrue\n")
        elif kind == "texdx":
            for suffix in ("Color", "NormalDX", "Roughness"):
                z.writestr("Brick_%s.png" % suffix, tiny_png())
        elif kind == "texslip":
            z.writestr("Moss_Color.png", tiny_png())
            z.writestr("../evil.png", tiny_png())
        elif kind == "texnone":
            z.writestr("license.txt", b"CC0\n")
            z.writestr("preview.mp4", b"\0\0\0\x18ftypmp42")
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
            elif path == "/as":
                want = urllib.parse.parse_qs(url.query, keep_blank_values=True)
                with open(files_dir + "/" + want["file"][0].replace("/", ""), "rb") as f:
                    body = f.read()
                try:
                    self.send(200, body, {"Content-Type": want["type"][0]} if want["type"][0] else {})
                except (BrokenPipeError, ConnectionResetError, ssl.SSLError):
                    self.close_connection = True  # a client that wants no more of it
            elif path == "/slow":
                self.send_response(200)
                self.send_header("Content-Type", "text/html")
                self.send_header("Connection", "close")
                self.end_headers()
                try:
                    for _ in range(60):
                        self.wfile.write(b"<p>")
                        time.sleep(1)
                except (BrokenPipeError, ConnectionResetError, ssl.SSLError):
                    pass
                self.close_connection = True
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
