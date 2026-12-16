#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
"""What Key 3's training reads of each song, one FEATURES/<id>.npz per song (numbers only, no audio):

  logspec   the network's input: 5 frames a second, 2 bands a semitone from 6 semitones under C2 to
            6 over C7 (144 bands, the network reads 12..131), log1p(1000 * magnitude), as float16
  pic, shift, frames60   Key 2's picture of the 60 notes, its tuning (fifteenths of a semitone) and
            each long frame's share of the notes (harmonic part, frames summed to one, the too quiet
            ones zero)
  mid60     shorter frames (4096 samples, 1024 apart, at about 11 kHz) of the harmonic part, peak
            magnitudes per note, as float16
  ep        the percussive energy per 23 ms frame (median-filter HPSS)

The library computes the same in C++ (src/key.cpp); the float16 caches are why the Python reference
and the library differ on a handful of near ties.

    key3_extract.py ROWS.tsv FEATURES [--jobs N]

ROWS.tsv is key3_data.py's table. Songs already in FEATURES are kept. Needs numpy, scipy, ffmpeg.
"""
import argparse
import os
import subprocess
import sys
import time

os.environ.setdefault('OMP_NUM_THREADS', '1')
os.environ.setdefault('OPENBLAS_NUM_THREADS', '1')
import numpy as np  # noqa: E402
from scipy.ndimage import median_filter  # noqa: E402
from scipy.signal import butter, istft, sosfilt, stft  # noqa: E402

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import key3_data  # noqa: E402

FR, ST = 16384, 4096
C2 = 440.0 * 2 ** (-33 / 12)
WIN = np.array([0.5] * 5 + [1.0] * 5 + [0.5] * 5)


def decode(path):
    def probe(entry):
        return subprocess.run(['ffprobe', '-v', 'error', '-select_streams', 'a:0', '-show_entries', f'stream={entry}',
                               '-of', 'default=nw=1:nk=1', path], capture_output=True, text=True).stdout.split()[0]
    rate, ch = int(probe('sample_rate')), int(probe('channels'))
    af = ['-af', 'pan=mono|c0=0.5*c0+0.5*c1'] if ch == 2 else ['-ac', '1']
    raw = subprocess.run(['ffmpeg', '-v', 'error', '-i', path] + af + ['-f', 'f32le', '-'], capture_output=True).stdout
    return np.frombuffer(raw, dtype=np.float32).astype(np.float64), rate


def thin(x, rate):
    step = max(1, round(rate / 11025.0))
    r = rate / step
    if step > 1:
        x = sosfilt(butter(8, 0.4 * r, fs=rate, output='sos'), x)
    return x[::step], r


def peaks(m, low, high, binhz):
    """parabolic peaks of magnitude rows m: (row, fifteenth from C2, magnitude) of those within 900 fifteenths."""
    a, b, c = m[:, low - 1:high - 1], m[:, low:high], m[:, low + 1:high + 1]
    fi, pk = np.nonzero((b > a) & (b >= c))
    la, lb, lc = np.log(a[fi, pk] + 1e-9), np.log(b[fi, pk] + 1e-9), np.log(c[fi, pk] + 1e-9)
    d = np.clip(0.5 * (la - lc) / (la - 2 * lb + lc - 1e-12), -0.5, 0.5)
    hz = (low + pk + d) * binhz
    g = np.floor(180 * np.log2(hz / C2) + 7.5).astype(int)
    ok = (g >= 0) & (g < 900)
    return fi[ok], g[ok], b[fi, pk][ok]


def bin_range(frame, r):
    binhz = r / frame
    low = max(int(np.ceil(C2 * 2 ** (-0.5 / 12) / binhz)), 2)
    high = min(int(np.ceil(C2 * 32 * 2 ** (0.5 / 12) / binhz)), frame // 2 - 1)
    return low, high, binhz


def fine_frames(y, r):
    """per long frame: peak magnitudes at 1/180 octave from C2 (900 bins)."""
    n = 0 if len(y) < FR else 1 + (len(y) - FR) // ST
    low, high, binhz = bin_range(FR, r)
    win = np.hanning(FR)
    out = np.zeros((n, 900), np.float32)
    for i in range(n):
        m = np.abs(np.fft.rfft(y[i * ST:i * ST + FR] * win))[None]
        _, g, v = peaks(m, low, high, binhz)
        np.add.at(out[i], g, v)
    return out


def mid_frames(y, r, frame=4096, step=1024):
    n = 0 if len(y) < frame else 1 + (len(y) - frame) // step
    low, high, binhz = bin_range(frame, r)
    win = np.hanning(frame)
    out = np.zeros((n, 900), np.float32)
    for c0 in range(0, n, 512):
        idx = np.arange(c0, min(n, c0 + 512))
        seg = np.stack([y[i * step:i * step + frame] for i in idx]) * win
        fi, g, v = peaks(np.abs(np.fft.rfft(seg, axis=1)), low, high, binhz)
        np.add.at(out, (idx[fi], g), v)
    return out


def hpss(y, r):
    """median-filter HPSS (Fitzgerald 2010) on 93 ms frames below 2.4 kHz, a soft harmonic mask: the harmonic
    signal back by inverse STFT, and the percussive energy per short frame."""
    f, t, Z = stft(y, fs=r, nperseg=1024, noverlap=768, window='hann')
    band = f < 2400
    S = np.abs(Z[band])
    H = median_filter(S, size=(1, 17), mode='nearest')
    P = median_filter(S, size=(17, 1), mode='nearest')
    H2, P2 = H ** 2, P ** 2
    both = H2 + P2
    mh = np.divide(H2, both, out=np.zeros_like(both), where=both > 0)
    Zh = np.zeros_like(Z)
    Zh[band] = Z[band] * mh
    _, yh = istft(Zh, fs=r, nperseg=1024, noverlap=768, window='hann')
    out = np.zeros(len(y))
    out[:min(len(y), len(yh))] = yh[:len(y)]
    return out, ((S * (1 - mh)) ** 2).sum(0)


def logspec(y, r):
    nfft, hop = 8192, int(round(r / 5))
    n = 0 if len(y) < nfft else 1 + (len(y) - nfft) // hop
    fr = np.fft.rfftfreq(nfft, 1 / r)
    win = np.hanning(nfft)
    edges = C2 * 2 ** ((np.arange(146) / 2 - 6.5) / 12)
    fb = np.zeros((144, len(fr)))
    for j in range(144):
        lo, ce, hi = edges[j], edges[j + 1], edges[j + 2]
        fb[j] = np.clip(np.minimum((fr - lo) / (ce - lo), (hi - fr) / (hi - ce)), 0, None)
        if fb[j].sum() == 0:
            fb[j, np.argmin(np.abs(fr - ce))] = 1
    fb /= fb.sum(1, keepdims=True)
    S = np.stack([np.abs(np.fft.rfft(y[i * hop:i * hop + nfft] * win)) for i in range(n)]) if n else np.zeros((0, len(fr)))
    return np.log1p(1000 * (S @ fb.T)).astype(np.float16)


def fine_shift(tot):
    ph = np.arange(900) % 15
    x = np.angle((tot * np.exp(2j * np.pi * (ph - 7) / 15)).sum()) / (2 * np.pi) * 15
    if x >= 7.5:
        x -= 15
    s = int(np.round(x))
    return 7 if s == -8 else s


def note_matrix(s):
    """900 fifteenths -> 60 notes at tuning shift s (zeros past both ends)."""
    M = np.zeros((900, 60))
    for k in range(60):
        for j in range(15):
            g = 15 * k + s + j
            if 0 <= g < 900:
                M[g, k] += WIN[j]
    return M


def extract(path):
    x, rate = decode(path)
    y, r = thin(x, rate)
    del x
    yh, ep = hpss(y, r)
    F = fine_frames(yh, r).astype(np.float64)
    sF = F.sum(1)
    Fn = np.divide(F, sF[:, None], out=np.zeros_like(F), where=sF[:, None] > 0)
    if (sF > 0).any():
        e = np.frexp(sF)[1]
        Fn[e < e[sF > 0].max() - 20] = 0
    tot = Fn.sum(0)
    s = fine_shift(tot) if len(F) else 0
    M = note_matrix(s)
    return dict(frames60=(Fn @ M).astype(np.float32), shift=s, pic=Fn.sum(0) @ M,
                mid60=(mid_frames(yh, r).astype(np.float64) @ M).astype(np.float16), ep=ep.astype(np.float32),
                logspec=logspec(y, r), rate=r, nsamp=len(y))


def work(job):
    tid, path, out = job
    dst = os.path.join(out, tid + '.npz')
    if os.path.exists(dst):
        return 'kept'
    np.savez(dst + '.tmp.npz', **extract(path))
    os.replace(dst + '.tmp.npz', dst)
    return 'made'


if __name__ == '__main__':
    import multiprocessing as mp
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument('rows')
    a.add_argument('features')
    a.add_argument('--jobs', type=int, default=os.cpu_count())
    o = a.parse_args()
    os.makedirs(o.features, exist_ok=True)
    jobs = [(r['id'], r['path'], o.features) for r in key3_data.read(o.rows)]
    c = {}
    t0 = time.time()
    with mp.Pool(o.jobs, maxtasksperchild=50) as pool:
        for k, st in enumerate(pool.imap_unordered(work, jobs, chunksize=2)):
            c[st] = c.get(st, 0) + 1
            if k % 200 == 0:
                print(k, c, f'{time.time() - t0:.0f} s', flush=True)
    print(c, f'{time.time() - t0:.0f} s')
