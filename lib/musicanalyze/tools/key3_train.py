#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
"""Trains Key 3's small network on the tuning halves (held-back songs are never loaded).

    key3_train.py oof   ROWS.tsv FEATURES WORK   4 folds over the tuning rows: train on 3, log
                                                 probabilities for the 4th -> WORK/cnn-oof.tsv (the
                                                 rerank is fitted on these)
    key3_train.py final ROWS.tsv FEATURES WORK   one network on all tuning rows -> WORK/cnn-final.pt

The network: five 2-D convolutions over time and 120 bands (8 channels, kernels 5, 3, 3, 3, 3, each
with batch normalization and ELU), dropout 0.3, a dense layer of 48 and one of 24, averaged over
time. Input: key3_extract.py's logspec bands 12..131, less one mean, over one spread (both over the
training songs). Training: Adam 1e-3, weight decay 1e-4, cosine schedule over 40 epochs, batches of
16 random 60 s crops, each song moved by a random -6..5 semitones (band window and key label moved
together); the epoch kept is the best on an inner 15 % of the training songs. Seeds: folds 10..13,
final 20. Training on a CPU takes some hours; torch's results can differ between versions and machines,
so a retrained network is close to, not the same as, the shipped one. Needs numpy and torch.
"""
import collections
import os
import sys
import time

import numpy as np
import torch
import torch.nn as nn

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import key3_data  # noqa: E402

EPOCHS = 40


class Net(nn.Module):
    def __init__(self, ch=8, F=120):
        super().__init__()
        layers = []
        c = 1
        for k in (5, 3, 3, 3, 3):
            layers += [nn.Conv2d(c, ch, k, padding=k // 2), nn.BatchNorm2d(ch), nn.ELU()]
            c = ch
        self.conv = nn.Sequential(*layers)
        self.drop = nn.Dropout(0.3)
        self.fc1 = nn.Linear(ch * F, 48)
        self.fc2 = nn.Linear(48, 24)

    def forward(self, x):
        h = self.conv(x[:, None]).permute(0, 2, 1, 3).flatten(2)
        return self.fc2(self.drop(nn.functional.elu(self.fc1(self.drop(h))))).mean(1)


def lab(k):
    return k[0] + 12 * k[1]


def strat_folds(rows, k, seed=7):
    """fold number per row, balanced within each (set, key) group."""
    rng = np.random.default_rng(seed)
    f = np.zeros(len(rows), int)
    g = collections.defaultdict(list)
    for i, r in enumerate(rows):
        g[(r['set'], lab(r['key']))].append(i)
    for key in sorted(g):
        idx = np.array(g[key])
        rng.shuffle(idx)
        f[idx] = (np.arange(len(idx)) + rng.integers(k)) % k
    return f


def shifted(y, sh):
    return (y % 12 - sh) % 12 + 12 * (y // 12)


def train(ids, labels, spec, seed, log):
    rng = np.random.default_rng(seed)
    torch.manual_seed(seed)
    mu = float(np.mean([spec[t].mean() for t in ids]))
    sd = float(np.mean([spec[t].std() for t in ids]))
    perm = rng.permutation(len(ids))
    nval = len(ids) * 15 // 100
    val = [ids[i] for i in perm[:nval]]
    tr = [ids[i] for i in perm[nval:]]

    def crop(t, sh, T=None):
        x = spec[t]
        st = 12 + 2 * sh
        x = x[:, st:st + 120]
        if T and len(x) > T:
            a = rng.integers(len(x) - T)
            x = x[a:a + T]
        return (x - mu) / sd

    def pred(net, vs):
        net.eval()
        out = {}
        with torch.no_grad():
            for t in vs:
                out[t] = int(net(torch.tensor(crop(t, 0))[None]).argmax(1))
        net.train()
        return out
    net = Net()
    opt = torch.optim.Adam(net.parameters(), 1e-3, weight_decay=1e-4)
    sched = torch.optim.lr_scheduler.CosineAnnealingLR(opt, EPOCHS)
    best = (-1, 0, None)
    for ep in range(EPOCHS):
        t0 = time.time()
        order = list(tr)
        rng.shuffle(order)
        tot = 0
        for i in range(0, len(order), 16):
            b = order[i:i + 16]
            sh = rng.integers(-6, 6, len(b))
            xs = [crop(t, s, 300) for t, s in zip(b, sh)]
            Tm = min(len(x) for x in xs)
            x = torch.tensor(np.stack([x[:Tm] for x in xs]))
            y = torch.tensor([shifted(labels[t], s) for t, s in zip(b, sh)])
            loss = nn.functional.cross_entropy(net(x), y)
            opt.zero_grad()
            loss.backward()
            opt.step()
            tot += float(loss.detach()) * len(b)
        sched.step()
        pv = pred(net, val)
        acc = np.mean([pv[t] == labels[t] for t in val])
        print(f'  epoch {ep + 1:3d} loss {tot / len(tr):.3f} inner-val {100 * acc:5.1f} ({time.time() - t0:.0f} s)', file=log, flush=True)
        if acc > best[0]:
            best = (acc, ep + 1, {k: v.clone() for k, v in net.state_dict().items()})
    net.load_state_dict(best[2])
    net.eval()
    print(f'  chosen epoch {best[1]} inner-val {100 * best[0]:.1f}', file=log, flush=True)
    return net, mu, sd


def logprobs(net, mu, sd, spec, ids):
    out = {}
    with torch.no_grad():
        for t in ids:
            x = (spec[t][:, 12:132] - mu) / sd
            out[t] = torch.log_softmax(net(torch.tensor(x)[None]), 1)[0].numpy()
    return out


if __name__ == '__main__':
    if len(sys.argv) != 5 or sys.argv[1] not in ('oof', 'final'):
        sys.exit(__doc__)
    mode, rows_fn, feat, work = sys.argv[1:]
    torch.set_num_threads(4)
    os.makedirs(work, exist_ok=True)
    log = open(os.path.join(work, f'cnn-{mode}.log'), 'a')
    rs = [r for r in key3_data.read(rows_fn) if r['half'] == 'tuning']
    ids = [r['id'] for r in rs]
    labels = {r['id']: lab(r['key']) for r in rs}
    spec = {t: np.load(os.path.join(feat, t + '.npz'))['logspec'].astype(np.float32) for t in ids}
    print(mode, 'tuning rows', len(ids), dict(collections.Counter(r['set'] for r in rs)), file=log, flush=True)
    if mode == 'oof':
        f = strat_folds(rs, 4)
        lp = {}
        for i in range(4):
            print(f'fold {i}', file=log, flush=True)
            tr = [t for t, g in zip(ids, f) if g != i]
            te = [t for t, g in zip(ids, f) if g == i]
            net, mu, sd = train(tr, labels, spec, 10 + i, log)
            lp.update(logprobs(net, mu, sd, spec, te))
        with open(os.path.join(work, 'cnn-oof.tsv'), 'w') as fh:
            for t, v in lp.items():
                fh.write(t + '\t' + '\t'.join(f'{x:.5f}' for x in v) + '\n')
    else:
        net, mu, sd = train(ids, labels, spec, 20, log)
        torch.save(dict(state=net.state_dict(), mu=mu, sd=sd), os.path.join(work, 'cnn-final.pt'))
        print('params', sum(p.numel() for p in net.parameters()), file=log, flush=True)
