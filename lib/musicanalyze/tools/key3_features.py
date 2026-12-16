#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
"""Key 3's rerank: what it reads of a song, per candidate key, and how it is fitted. Used by
export_key_weights.py; src/key.cpp computes the same.

Per song, from key3_extract.py's FEATURES/<id>.npz (all in pitch classes from C):
  k2        Key 2's 24 scores (its picture, scored with Key 1's weights read from ../src/key.cpp)
  ks, ke    the same for the first and last 80 long frames that count (about 30 s each)
  p12       the picture folded to 12 pitch classes
  bass_all, bass_on  the 12 bass pitch classes of the short frames (C2 to B3, each frame's low part
            summed to one), over all frames and weighted by the percussive onset at the frame
  triad     the share of short frames whose best major or minor triad (smoothed over 5 frames) is each of 24
  tstart, tend  the same over the first and last 108 frames with a triad
  trans     24 x 24 changes from one held triad (at least 3 frames) to the next, as shares

The rerank is a conditional logit over all 24 keys: each candidate's features (the groups base, rel
and fifth below, every one weighted apart for major and minor candidates) plus the network's log
probability for it, z-scored over the training rows, L2 penalty 0.01, every set weighing the same.
"""
import collections
import os
import re

import numpy as np
from scipy.optimize import minimize

HERE = os.path.dirname(os.path.abspath(__file__))
KEY_CPP = os.path.join(HERE, '..', 'src', 'key.cpp')


def key1_weights(path=KEY_CPP):
    """Key 1's profile weights and biases, as src/key.cpp holds them (Key 2 scores its picture with them)."""
    with open(path) as f:
        s = f.read()

    def arr(name):
        body = s[s.index(name):]
        body = body[body.index('{') + 1:body.index('}')]
        return np.array([float(v) for v in re.findall(r'-?\d+\.\d+(?:e-?\d+)?', body)])
    maj, mnr = arr('MajorWeights{'), arr('MinorWeights{')
    mb = float(re.search(r'MajorBias = (-?[\d.e-]+);', s).group(1))
    nb = float(re.search(r'MinorBias = (-?[\d.e-]+);', s).group(1))
    assert len(maj) == 60 and len(mnr) == 60
    return np.stack([maj, mnr]), np.array([mb, nb])


W1, B1 = key1_weights()


def norm(v):
    return v / (v.sum() + 1e-9)


def key2_scores(pic):
    """24 scores, the major keys from C, then the minor ones."""
    X = np.log1p(60 * np.stack([np.roll(norm(pic).reshape(5, 12), -t, axis=1).reshape(-1) for t in range(12)]))
    return np.concatenate([X @ W1[0] + B1[0], X @ W1[1] + B1[1]])


TRI = np.zeros((24, 12))
for _t in range(12):
    TRI[_t, [_t, (_t + 4) % 12, (_t + 7) % 12]] = 1
    TRI[12 + _t, [_t, (_t + 3) % 12, (_t + 7) % 12]] = 1
TRI -= TRI.mean(1, keepdims=True)


def triad_seq(ch):
    """ch: n x 12 frames (each summing to one or zero). Smoothed over 5 frames; best triad per frame or -1."""
    if len(ch) == 0:
        return np.zeros(0, int)
    k = np.ones(5) / 5
    sm = np.stack([np.convolve(ch[:, j], k, mode='same') for j in range(12)], 1)
    lab = (sm @ TRI.T).argmax(1)
    lab[sm.sum(1) < 0.5] = -1
    return lab


def hist(lab):
    h = np.bincount(lab[lab >= 0], minlength=24).astype(float)
    return h / max(1, h.sum())


def song(path):
    """What the rerank reads of one song, from its features file."""
    d = np.load(path)
    F = d['frames60'].astype(np.float64)
    Fa = F[F.sum(1) > 0]
    pic = d['pic']
    M = d['mid60'].astype(np.float64)
    M[~np.isfinite(M)] = 0
    tot = M.sum(1)
    on = tot > 1e-3 * (np.quantile(tot, 0.95) if len(tot) else 0)
    ch = M.reshape(len(M), 5, 12).sum(1)
    ch = np.divide(ch, tot[:, None], out=np.zeros_like(ch), where=on[:, None])
    low = M[:, :24].reshape(len(M), 2, 12).sum(1)
    ls = low.sum(1)
    lowon = on & (ls > 0.05 * tot)
    lown = np.divide(low, ls[:, None], out=np.zeros_like(low), where=lowon[:, None])
    # onsets: rise of the log percussive energy (23 ms frames), the largest within 46 ms of the short frame's centre
    ep = np.log(d['ep'].astype(np.float64) + 1e-9)
    o = np.maximum(0, np.diff(ep, prepend=ep[:1]))
    w = np.array([o[max(0, j - 2):j + 3].max() if j - 2 < len(o) else 0 for j in 4 * np.arange(len(M)) + 8])
    lab = triad_seq(ch)
    act = np.nonzero(lab >= 0)[0]
    tr = np.zeros((24, 24))
    runs = []
    if len(lab):
        cuts = np.nonzero(np.diff(lab))[0] + 1
        st, en = np.concatenate([[0], cuts]), np.concatenate([cuts, [len(lab)]])
        runs = [lab[a] for a, b in zip(st, en) if lab[a] >= 0 and b - a >= 3]
    for a, b in zip(runs[:-1], runs[1:]):
        if a != b:
            tr[a, b] += 1
    k2 = key2_scores(pic)
    return dict(k2=k2, ks=key2_scores(norm(Fa[:80].sum(0))), ke=key2_scores(norm(Fa[-80:].sum(0))),
                p12=norm(pic).reshape(5, 12).sum(0), tri=hist(lab), ts=hist(lab[act[:108]]), te=hist(lab[act[-108:]]),
                bo=norm((lown * w[:, None]).sum(0)), ba=norm(lown.sum(0)), tr=tr / max(1.0, tr.sum()))


GROUPS = {
    'base': ['k2', 'minor'],
    'rel': ['triad', 'tstart', 'tend', 'bass_on0', 'bass_all0', 'bass_on7', 'kstart', 'kend'],
    'fifth': ['lead', 'subt', 'pc0', 'pc5', 'pc7', 'VI', 'IVI', 'into', 'outof'],
}
NAMES = GROUPS['base'] + GROUPS['rel'] + GROUPS['fifth']


def candidate(d, c, names=NAMES):
    """Features of candidate key c (tonic + 12 * minor); every one but the minor bias apart for major and minor."""
    t, m = c % 12, c // 12

    def r(v):
        return np.roll(v, -t)
    p = r(d['p12'])
    p = p / (p.sum() + 1e-9)
    dom = (t + 7) % 12
    sub = (t + 5) % 12 + 12 * m
    v = dict(k2=d['k2'][c], minor=float(m), triad=d['tri'][c], tstart=d['ts'][c], tend=d['te'][c],
             bass_on0=r(d['bo'])[0], bass_all0=r(d['ba'])[0], bass_on7=r(d['bo'])[7], kstart=d['ks'][c], kend=d['ke'][c],
             lead=p[11], subt=p[10], pc0=p[0], pc5=p[5], pc7=p[7], VI=d['tr'][dom, c], IVI=d['tr'][sub, c],
             into=d['tr'][:, c].sum(), outof=d['tr'][c, :].sum())
    x = [v[n] for n in names]
    return np.array([x[i] * (1 - m) for i in range(len(x)) if names[i] != 'minor'] + [x[i] * m for i in range(len(x))])


class Rerank:
    """Conditional logit over the 24 keys; features plus the network's log probability, z-scored on the training rows."""

    def __init__(self, songs, logprob, lam=1e-2):
        self.songs, self.lp, self.lam = songs, logprob, lam

    def _X(self, tid):
        d = self.songs[tid]
        return np.stack([np.concatenate([candidate(d, c), [self.lp[tid][c]]]) for c in range(24)])

    def fit(self, rows):
        """rows: dicts with id, set and key (tonic, minor)."""
        cnt = collections.Counter(r['set'] for r in rows)
        sw = np.array([len(rows) / (len(cnt) * cnt[r['set']]) for r in rows])
        Xs = [self._X(r['id']) for r in rows]
        idx = [r['key'][0] + 12 * r['key'][1] for r in rows]
        allX = np.concatenate(Xs)
        self.mu = allX.mean(0)
        self.sd = allX.std(0) + 1e-9
        Xs = [(X - self.mu) / self.sd for X in Xs]
        L = np.array([len(X) for X in Xs])
        Xc = np.concatenate(Xs)
        seg = np.repeat(np.arange(len(Xs)), L)
        off = np.concatenate([[0], np.cumsum(L)[:-1]])

        def f(w):
            sc = Xc @ w
            mx = np.maximum.reduceat(sc, off)
            e = np.exp(sc - mx[seg])
            Z = np.add.reduceat(e, off)
            nll = -(sw * (sc[off + idx] - mx - np.log(Z))).sum() / sw.sum()
            p = e / Z[seg] * sw[seg]
            g = Xc.T @ p
            g -= (Xc[off + idx] * sw[:, None]).sum(0)
            g /= sw.sum()
            return nll + 0.5 * self.lam * w @ w, g + self.lam * w
        w0 = np.zeros(Xc.shape[1])
        w0[0] = 1.0
        self.w = minimize(f, w0, jac=True, method='L-BFGS-B').x
        return self

    def predict(self, tid):
        c = int(np.argmax(((self._X(tid) - self.mu) / self.sd) @ self.w))
        return c % 12, c // 12


def levels(path):
    """A song's loudest network input frame (the sum of bands 12..131 of the magnitudes) and its loudest
    percussive frame: the library compares a song's own against the medians of the training songs."""
    d = np.load(path)
    ls = d['logspec'].astype(np.float64)
    loud = float((np.expm1(ls[:, 12:132]) / 1000).sum(1).max()) if len(ls) else 0.0
    ep = d['ep']
    return loud, float(ep.max()) if len(ep) else 0.0


def read_logprobs(fn):
    """id TAB 24 log probabilities, as key3_train.py writes them."""
    out = {}
    with open(fn) as f:
        for line in f:
            a = line.split('\t')
            out[a[0]] = np.array([float(x) for x in a[1:]])
    return out
