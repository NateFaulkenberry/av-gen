#!/usr/bin/env python3
"""Encode a rendered frame sequence into a video with the project's audio (ADR-2492).

A long hybrid render is written as a PNG sequence so `avgen --hybrid ... --resume` can go on where a stopped run left
off; a sequence carries no sound. This turns the folder into the deliverable: the frames at the render's rate, and the
project's mix (its `assets.audio`, relative to the project file) cut from the range's start, so picture and sound line up
as they do in `avgen --hybrid out.mp4` / `--render out.mp4`.

    tools/encode_sequence.py --project P.json --frames DIR --fps 30 --start 0 --out film.mp4 [--crf 14]

It refuses a folder with a gap in its numbering (a resumed render that is not finished), so a partial film is never
encoded by accident. Needs ffmpeg on PATH.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--project", required=True, help="the project the frames were rendered from (for its audio)")
    ap.add_argument("--frames", required=True, help="the sequence folder (frame_000000.png, ...)")
    ap.add_argument("--fps", type=float, required=True, help="the render's frame rate")
    ap.add_argument("--start", type=float, default=0.0, help="the range's start, seconds (the audio is cut from here)")
    ap.add_argument("--out", required=True, help="the video file to write (.mp4 / .mov)")
    ap.add_argument("--crf", type=int, default=14, help="x264 quality (lower is better; 14 is visually lossless)")
    ap.add_argument("--pattern", default="frame_%06d.png", help="the frame file pattern, ffmpeg style")
    ap.add_argument("--no-audio", action="store_true", help="picture only")
    a = ap.parse_args()

    if shutil.which("ffmpeg") is None:
        print("encode_sequence: ffmpeg is not on PATH", file=sys.stderr)
        return 2
    rx = re.compile("^" + re.sub(r"%0(\d+)d", lambda m: r"(\d{%s})" % m.group(1), re.escape(a.pattern).replace(r"\%", "%")) + "$")
    numbers = sorted(int(m.group(1)) for f in os.listdir(a.frames) if (m := rx.match(f)))
    if not numbers:
        print(f"encode_sequence: no frames matching {a.pattern} in {a.frames}", file=sys.stderr)
        return 2
    if numbers[0] != 0 or numbers[-1] != len(numbers) - 1:
        missing = sorted(set(range(numbers[-1] + 1)) - set(numbers))
        print(f"encode_sequence: the sequence has gaps ({len(missing)} missing, first {missing[:5]}); finish the render "
              "(avgen --hybrid ... --resume) before encoding", file=sys.stderr)
        return 2

    cmd = ["ffmpeg", "-y", "-loglevel", "error", "-framerate", repr(a.fps), "-i", os.path.join(a.frames, a.pattern)]
    if not a.no_audio:
        with open(a.project) as f:
            project = json.load(f)
        audio = project.get("assets", {}).get("audio")
        if not audio:
            print("encode_sequence: the project names no assets.audio; pass --no-audio for picture only", file=sys.stderr)
            return 2
        audio = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(a.project)), audio))
        if not os.path.exists(audio):
            print(f"encode_sequence: the project's audio {audio} is missing", file=sys.stderr)
            return 2
        # -map_chapters -1: a WAV's cue/chapter markers would otherwise become a text track in the mp4
        cmd += ["-ss", repr(a.start), "-i", audio, "-map", "0:v", "-map", "1:a", "-map_chapters", "-1", "-c:a", "aac",
                "-b:a", "256k", "-shortest"]
    cmd += ["-c:v", "libx264", "-crf", str(a.crf), "-preset", "slow", "-pix_fmt", "yuv420p", "-movflags", "+faststart",
            a.out]
    r = subprocess.run(cmd)
    if r.returncode != 0:
        return r.returncode
    print(f"encode_sequence: {len(numbers)} frame(s) at {a.fps:g} fps -> {a.out}"
          + ("" if a.no_audio else f", audio from {a.start:g} s"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
