"""Shared helpers for the real-music tools: safe unzip, audio reading, the activity rule, mixes, lag and gain.
Untrusted archives and audio go through here; nothing from a download is ever executed."""
import math
import os
import zipfile

import numpy as np
import soundfile as sf

PEAK_DBFS = -1.0
WINDOW_S = 0.020
FLOOR_DB = -60.0      # absolute: 20 ms RMS above this, relative to full scale
RANGE_DB = 45.0       # relative: within this of the stem's loudest window
JOIN_GAP_S = 1.0
MIN_BURST_S = 0.25


class UnsafeArchive(Exception):
    pass


def _junk(name):
    parts = name.split("/")
    return parts[0] == "__MACOSX" or parts[-1] in (".DS_Store",) or parts[-1].startswith("._")


def safe_members(z):
    """Names to extract. Refuses absolute paths, '..' parts and backslashes; skips Mac resource junk."""
    out = []
    for info in z.infolist():
        n = info.filename
        if n.startswith("/") or "\\" in n or ":" in n.split("/")[0] or ".." in n.split("/"):
            raise UnsafeArchive("unsafe member name: %r" % n)
        if (info.external_attr >> 16) & 0o170000 == 0o120000:
            raise UnsafeArchive("symbolic link in archive: %r" % n)
        if _junk(n) or n.endswith("/"):
            continue
        out.append(n)
    return out


def list_zip(path):
    with zipfile.ZipFile(path) as z:
        return [(i.filename, i.file_size) for i in z.infolist()]


def safe_unzip(zip_path, dest, only=None):
    """Extract into a new or empty folder. `only` is an optional predicate on the member name."""
    if os.path.isdir(dest) and os.listdir(dest):
        raise UnsafeArchive("destination is not empty: %s" % dest)
    os.makedirs(dest, exist_ok=True)
    root = os.path.realpath(dest)
    done = []
    with zipfile.ZipFile(zip_path) as z:
        names = safe_members(z)
        for n in names:
            if only and not only(n):
                continue
            target = os.path.realpath(os.path.join(root, n))
            if not target.startswith(root + os.sep):
                raise UnsafeArchive("escapes destination: %r" % n)
            os.makedirs(os.path.dirname(target), exist_ok=True)
            with z.open(n) as src, open(target, "wb") as dst:
                while True:
                    b = src.read(1 << 20)
                    if not b:
                        break
                    dst.write(b)
            done.append(n)
    return done


def info(path):
    i = sf.info(path)
    return {"rate": i.samplerate, "frames": i.frames, "channels": i.channels, "seconds": i.frames / i.samplerate}


def window_rms_db(path, window_s=WINDOW_S):
    """RMS in dB re full scale for consecutive 20 ms windows of a file (all channels pooled), streamed."""
    i = sf.info(path)
    w = max(1, int(round(window_s * i.samplerate)))
    out = []
    with sf.SoundFile(path) as f:
        while True:
            blk = f.read(w * 500, dtype="float64", always_2d=True)
            if len(blk) == 0:
                break
            n = (len(blk) // w) * w
            if n:
                e = np.mean(blk[:n].reshape(-1, w, blk.shape[1]) ** 2, axis=(1, 2))
                out.append(e)
            if len(blk) % w:
                # tail shorter than a window: keep the file's position honest by reading it as its own window
                t = blk[n:]
                out.append(np.array([np.mean(t ** 2)]))
    e = np.concatenate(out) if out else np.zeros(0)
    with np.errstate(divide="ignore"):
        return 10 * np.log10(np.maximum(e, 1e-20)), w / i.samplerate, i.frames / i.samplerate


def spans_from_db(db, hop, duration, floor_db=FLOOR_DB, range_db=RANGE_DB, join_s=JOIN_GAP_S, min_s=MIN_BURST_S):
    if len(db) == 0:
        return []
    top = float(np.max(db))
    if top <= floor_db:
        return []
    on = (db > floor_db) & (db >= top - range_db)
    spans = []
    i, n = 0, len(on)
    while i < n:
        if on[i]:
            j = i
            while j < n and on[j]:
                j += 1
            spans.append([i * hop, min(j * hop, duration)])
            i = j
        else:
            i += 1
    joined = []
    for s in spans:
        if joined and s[0] - joined[-1][1] < join_s:
            joined[-1][1] = s[1]
        else:
            joined.append(s)
    return [[round(a, 4), round(b, 4)] for a, b in joined if b - a >= min_s]


def activity_spans(x, rate):
    """The activity rule on an in-memory array (frames x channels). Used by tests; files use window_rms_db."""
    x = np.asarray(x, dtype="float64")
    if x.ndim == 1:
        x = x[:, None]
    w = max(1, int(round(WINDOW_S * rate)))
    n = (len(x) // w) * w
    e = np.mean(x[:n].reshape(-1, w, x.shape[1]) ** 2, axis=(1, 2)) if n else np.zeros(0)
    if len(x) % w:
        e = np.append(e, np.mean(x[n:] ** 2))
    with np.errstate(divide="ignore"):
        db = 10 * np.log10(np.maximum(e, 1e-20))
    return spans_from_db(db, w / rate, len(x) / rate)


def activity_for_file(path):
    db, hop, dur = window_rms_db(path)
    return spans_from_db(db, hop, dur)


def peak_of_sum(paths, block=1 << 20):
    files = [sf.SoundFile(p) for p in paths]
    try:
        n = max(f.frames for f in files)
        ch = max(f.channels for f in files)
        peak, pos = 0.0, 0
        while pos < n:
            acc = np.zeros((min(block, n - pos), ch))
            for f in files:
                b = f.read(len(acc), dtype="float64", always_2d=True)
                acc[:len(b), :b.shape[1]] += b
                if b.shape[1] == 1 and ch > 1:
                    acc[:len(b), 1:] += b
            peak = max(peak, float(np.max(np.abs(acc))))
            pos += len(acc)
        return peak
    finally:
        for f in files:
            f.close()


def write_sum_mix(stem_paths, mix_path, peak_dbfs=PEAK_DBFS, scaled_stem_dir=None, subtype="PCM_24", out_names=None):
    """Mix = plain sum of the stems scaled to a peak of -1 dBFS. If scaled_stem_dir is given, the same scale is
    applied to rewritten copies of the stems there. Returns the scale."""
    peak = peak_of_sum(stem_paths)
    scale = (10 ** (peak_dbfs / 20.0)) / peak if peak > 0 else 1.0
    rate = sf.info(stem_paths[0]).samplerate
    files = [sf.SoundFile(p) for p in stem_paths]
    ch = max(f.channels for f in files)
    n = max(f.frames for f in files)
    for f in files:
        if f.samplerate != rate:
            raise ValueError("stems differ in rate")
    with sf.SoundFile(mix_path, "w", rate, ch, subtype=subtype, format="WAV") as out:
        pos = 0
        while pos < n:
            m = min(1 << 20, n - pos)
            acc = np.zeros((m, ch))
            for f in files:
                b = f.read(m, dtype="float64", always_2d=True)
                acc[:len(b), :b.shape[1]] += b
                if b.shape[1] == 1 and ch > 1:
                    acc[:len(b), 1:] += b
            out.write(acc * scale)
            pos += m
    for f in files:
        f.close()
    if scaled_stem_dir:
        os.makedirs(scaled_stem_dir, exist_ok=True)
        for i, p in enumerate(stem_paths):
            name = out_names[i] if out_names else os.path.basename(p)
            with sf.SoundFile(p) as f, sf.SoundFile(os.path.join(scaled_stem_dir, name), "w", rate,
                                                    f.channels, subtype=subtype, format="WAV") as o:
                while True:
                    b = f.read(1 << 20, dtype="float64", always_2d=True)
                    if len(b) == 0:
                        break
                    o.write(b * scale)
    return scale


def sum_to_file(stem_paths, out_path, subtype="FLOAT", length=None):
    """Plain sum of stems (no scale, no clipping: float) as a group stem."""
    files = [sf.SoundFile(p) for p in stem_paths]
    rate = files[0].samplerate
    ch = max(f.channels for f in files)
    n = length or max(f.frames for f in files)
    with sf.SoundFile(out_path, "w", rate, ch, subtype=subtype, format="WAV") as out:
        pos = 0
        while pos < n:
            m = min(1 << 20, n - pos)
            acc = np.zeros((m, ch))
            for f in files:
                b = f.read(m, dtype="float64", always_2d=True)
                acc[:len(b), :b.shape[1]] += b
                if b.shape[1] == 1 and ch > 1:
                    acc[:len(b), 1:] += b
            out.write(acc)
            pos += m
    for f in files:
        f.close()


def lag_gain(master, stem_sum, max_lag=None):
    """How far `master` is delayed against `stem_sum` (samples; positive = master later) and the least-squares gain
    master ~ gain * shifted stem_sum. Mono arrays."""
    a = np.asarray(master, dtype="float64")
    b = np.asarray(stem_sum, dtype="float64")
    n = min(len(a), len(b))
    a, b = a[:n], b[:n]
    size = 1 << int(math.ceil(math.log2(2 * n)))
    fa, fb = np.fft.rfft(a, size), np.fft.rfft(b, size)
    c = np.fft.irfft(fa * np.conj(fb), size)
    lim = min(max_lag or n - 1, n - 1)
    cand = np.concatenate([c[:lim + 1], c[-lim:]]) if lim else c[:1]
    idx = np.concatenate([np.arange(0, lim + 1), np.arange(-lim, 0)]) if lim else np.array([0])
    lag = int(idx[int(np.argmax(cand))])
    if lag >= 0:
        aa, bb = a[lag:], b[:n - lag]
    else:
        aa, bb = a[:n + lag], b[-lag:]
    gain = float(np.dot(aa, bb) / max(np.dot(bb, bb), 1e-30))
    return lag, gain


def aligned_correlation(master, stem_sum, lag):
    """Pearson correlation between master and stem sum once `lag` samples are removed."""
    a, b = np.asarray(master, dtype="float64"), np.asarray(stem_sum, dtype="float64")
    if lag >= 0:
        aa, bb = a[lag:], b[:len(a) - lag]
    else:
        aa, bb = a[:len(a) + lag], b[-lag:]
    n = min(len(aa), len(bb))
    if n < 2:
        return 0.0
    return float(np.corrcoef(aa[:n], bb[:n])[0, 1])


def cut_excerpt(src, dst, start_s, length_s, subtype="PCM_24"):
    """Write seconds [start, start+length) of src to dst (zero-padded if the source ends early)."""
    with sf.SoundFile(src) as f:
        rate = f.samplerate
        f.seek(int(round(start_s * rate)))
        n = int(round(length_s * rate))
        x = f.read(n, dtype="float64", always_2d=True)
        if len(x) < n:
            x = np.vstack([x, np.zeros((n - len(x), x.shape[1]))])
        ch = f.channels
    with sf.SoundFile(dst, "w", rate, ch, subtype=subtype, format="WAV") as o:
        o.write(x)


def mono_of(path, max_seconds=None):
    with sf.SoundFile(path) as f:
        x = f.read(frames=int(max_seconds * f.samplerate) if max_seconds else -1, dtype="float64", always_2d=True)
    return x.mean(axis=1), sf.info(path).samplerate


def stem_sum_mono(paths):
    acc, rate = None, None
    for p in paths:
        m, r = mono_of(p)
        if acc is None:
            acc, rate = m.copy(), r
        else:
            k = min(len(acc), len(m))
            acc[:k] += m[:k]
            if len(m) > len(acc):
                acc = np.concatenate([acc, m[len(acc):]])
    return acc, rate
