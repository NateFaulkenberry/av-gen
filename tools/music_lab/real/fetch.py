#!/usr/bin/env python3
"""Download and verify the real test music listed in sources.json into <lab>/downloads/<item>/.

    python3 fetch.py <lab-folder> [--item ID ...] [--check]

Resumable (curl -C -). A file whose size or sha256 does not match is deleted and refused. Nothing is unpacked here, but a
file entry with `member` is read out of a remote zip on its own."""
import argparse
import hashlib
import io
import json
import os
import shutil
import subprocess
import sys
import urllib.request
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
UA = "music-lab-fetch/1.0"


class ChecksumMismatch(Exception):
    pass


def sha256_of(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            b = f.read(1 << 22)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def verify_file(path, sha256, size):
    return os.path.isfile(path) and os.path.getsize(path) == size and sha256_of(path) == sha256


def fetch_one(url, folder, name, sha256, size, referer=None):
    os.makedirs(folder, exist_ok=True)
    dest = os.path.join(folder, name)
    if verify_file(dest, sha256, size):
        return True
    cmd = ["nice", "-n", "10", "curl", "-sSL", "-C", "-", "-A", UA, "-o", dest]
    if referer:
        cmd += ["-e", referer]
    cmd.append(url)
    rc = subprocess.call(cmd)
    if rc != 0:
        raise RuntimeError("curl failed (%d) for %s" % (rc, name))
    if not verify_file(dest, sha256, size):
        os.remove(dest)
        raise ChecksumMismatch("%s: size or sha256 does not match sources.json; file removed" % name)
    return True


class Ranged(io.RawIOBase):
    """A file on a server that answers byte ranges, so that one song can be read out of a very large zip."""
    def __init__(self, url):
        self.url, self.pos = url, 0
        self.size = int(self._get(0, 0).headers["Content-Range"].split("/")[1])

    def _get(self, first, last):
        return urllib.request.urlopen(urllib.request.Request(
            self.url, headers={"User-Agent": UA, "Range": "bytes=%d-%d" % (first, last)}))

    def readable(self):
        return True

    def seekable(self):
        return True

    def tell(self):
        return self.pos

    def seek(self, offset, whence=0):
        self.pos = {0: 0, 1: self.pos, 2: self.size}[whence] + offset
        return self.pos

    def readinto(self, buf):
        if self.pos >= self.size:
            return 0
        data = self._get(self.pos, min(self.size, self.pos + len(buf)) - 1).read()
        buf[:len(data)] = data
        self.pos += len(data)
        return len(data)


def fetch_member(url, member, folder, name, sha256, size):
    """One file from inside a remote zip, checked like any other. `name` is ours; the zip's own path is never used."""
    dest = os.path.join(folder, name)
    if verify_file(dest, sha256, size):
        return True
    os.makedirs(os.path.dirname(dest), exist_ok=True)
    with zipfile.ZipFile(io.BufferedReader(Ranged(url), 1 << 20)) as z, z.open(member) as src, open(dest, "wb") as out:
        shutil.copyfileobj(src, out, 1 << 20)
    if not verify_file(dest, sha256, size):
        os.remove(dest)
        raise ChecksumMismatch("%s: size or sha256 does not match sources.json; file removed" % name)
    return True


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("lab")
    ap.add_argument("--item", action="append")
    ap.add_argument("--check", action="store_true", help="verify files already there, download nothing")
    a = ap.parse_args(argv)
    src = json.load(open(os.path.join(HERE, "sources.json")))
    bad = 0
    for it in src["items"]:
        if a.item and it["id"] not in a.item:
            continue
        folder = os.path.join(a.lab, "downloads", it["id"])
        for f in it["files"]:
            dest = os.path.join(folder, f["name"])
            if a.check:
                ok = verify_file(dest, f["sha256"], f["bytes"])
                print("%-4s %s/%s" % ("ok" if ok else "BAD", it["id"], f["name"]))
                bad += 0 if ok else 1
            elif "member" in f:
                fetch_member(f["url"], f["member"], folder, f["name"], f["sha256"], f["bytes"])
                print("ok   %s/%s" % (it["id"], f["name"]))
            else:
                fetch_one(f["url"], folder, f["name"], f["sha256"], f["bytes"], f.get("referer"))
                print("ok   %s/%s" % (it["id"], f["name"]))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
