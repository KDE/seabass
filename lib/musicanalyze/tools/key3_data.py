#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
"""The songs Key 3 was trained and checked on: the three public key sets, each cut into a tuning
half (everything is fitted on it) and a held-back half (scored once, at the end).

    key3_data.py --giantsteps DIR --mtg DIR --fmak DIR (--fma-metadata DIR | --fmak-genres TSV) OUT.tsv

--giantsteps  a checkout of github.com/GiantSteps/giantsteps-key-dataset (annotations/key/*.key,
              audio/*.mp3 fetched by its own audio_dl.sh)
--mtg         a checkout of github.com/GiantSteps/giantsteps-mtg-key-dataset
              (annotations/annotations.txt, audio/*.mp3)
--fmak        FMAK, Zenodo record 10719860: fma_keys_metadata.csv and the audio unpacked into
              audio/NNN/NNNNNN.mp3
--fma-metadata  FMA's own metadata (fma_metadata.zip unpacked: tracks.csv, genres.csv), for the genre
              the FMAK halves are balanced on; or
--fmak-genres a table of track id TAB genre already derived by the same rule (fmak_genres below)

OUT.tsv gets one line per song used: id, set (GS, MTG, FMAK), tonic (0 = C), minor (0/1), half,
audio path. The order matters to the training (it seeds the shuffles) and is the one the shipped
weights were made in: GiantSteps by file name, MTG in its annotation file's order, FMAK by track id.

The halves are fixed by rule, not by list:
  GiantSteps and MTG (every song with a single key, whatever MTG's confidence): within each set,
    grouped by the key, each group's ids sorted and shuffled by one numpy default_rng(20261213) shared
    by all groups (GiantSteps first, then MTG; groups in key order); the first half of each shuffled
    group is tuning; an odd group gives its extra song to tuning and to held-back by turns.
  FMAK: the same, grouped by (FMA root genre, mode), track ids sorted as numbers, default_rng(20261214).
Only MTG's sure songs (confidence 2) are used afterwards.
"""
import argparse
import ast
import collections
import csv
import os
import sys

import numpy as np

PC = {'C': 0, 'C#': 1, 'Db': 1, 'D': 2, 'D#': 3, 'Eb': 3, 'E': 4, 'F': 5, 'F#': 6, 'Gb': 6, 'G': 7, 'G#': 8,
      'Ab': 8, 'A': 9, 'A#': 10, 'Bb': 10, 'B': 11}
SETS = ('GS', 'MTG', 'FMAK')


def parse_long(k):
    """'D# minor' -> (3, 1); anything but one key -> None."""
    p = k.strip().split()
    if len(p) != 2 or p[1] not in ('major', 'minor') or p[0] not in PC:
        return None
    return (PC[p[0]], int(p[1] == 'minor'))


def giantsteps_mtg(gs, mtg):
    """(id, set, key text, confidence, audio) for both GiantSteps sets, in the order the halves were drawn in."""
    out = []
    for f in sorted(os.listdir(os.path.join(gs, 'annotations', 'key'))):
        stem = f.split('.')[0]
        with open(os.path.join(gs, 'annotations', 'key', f)) as fh:
            out.append(('gs' + stem, 'giantsteps', fh.read(), '', os.path.join(gs, 'audio', stem + '.LOFI.mp3')))
    with open(os.path.join(mtg, 'annotations', 'annotations.txt')) as fh:
        for line in list(fh)[1:]:
            p = line.rstrip('\n').split('\t')
            out.append(('mtg' + p[0], 'mtg', p[1], p[2].strip(), os.path.join(mtg, 'audio', p[0] + '.LOFI.mp3')))
    return out


def halves_giantsteps_mtg(rows):
    rows = [r for r in rows if parse_long(r[2])]
    rng = np.random.default_rng(20261213)
    half = {}
    for s in ('giantsteps', 'mtg'):
        by = collections.defaultdict(list)
        for r in rows:
            if r[1] == s:
                by[parse_long(r[2])].append(r[0])
        flip = 0
        for k in sorted(by):
            ids = sorted(by[k])
            rng.shuffle(ids)
            n = len(ids) // 2 + (len(ids) % 2) * flip
            flip ^= len(ids) % 2
            for i, t in enumerate(ids):
                half[t] = 'tuning' if i < n else 'heldback'
    return half


def fmak_truth(fmak):
    truth = {}
    with open(os.path.join(fmak, 'fma_keys_metadata.csv')) as fh:
        for r in csv.DictReader(fh):
            t, m = r['key_and_mode'].split()
            truth[int(r['track_id'])] = (PC[t], int(m == 'minor'))
    return truth


def fmak_genres(fma_metadata, ids):
    """FMA root genre per track: FMA's genre_top when it gives one, else the root of the first genre in
    track.genres, else 'None'."""
    with open(os.path.join(fma_metadata, 'genres.csv')) as fh:
        G = {r['genre_id']: r for r in csv.DictReader(fh)}

    def top(g):
        return G[str(G[str(g)]['top_level'])]['title']

    with open(os.path.join(fma_metadata, 'tracks.csv')) as fh:
        r = csv.reader(fh)
        h1, h2 = next(r), next(r)
        next(r)
        cols = [f'{a}.{b}' for a, b in zip(h1, h2)]
        gi, gl = cols.index('track.genre_top'), cols.index('track.genres')
        T = {row[0]: row for row in r}
    out = {}
    for i in ids:
        row = T[str(i)]
        roots = []
        for g in ast.literal_eval(row[gl]):
            t = top(g)
            if t not in roots:
                roots.append(t)
        out[i] = row[gi] if row[gi] else (roots[0] if roots else 'None')
    return out


def halves_fmak(truth, genre):
    rng = np.random.default_rng(20261214)
    by = collections.defaultdict(list)
    for i in truth:
        by[(genre[i], truth[i][1])].append(i)
    half, flip = {}, 0
    for k in sorted(by):
        ids = sorted(by[k])
        rng.shuffle(ids)
        n = len(ids) // 2 + (len(ids) % 2) * flip
        flip ^= len(ids) % 2
        for j, t in enumerate(ids):
            half[t] = 'tuning' if j < n else 'heldback'
    return half


def build(gs, mtg, fmak, genre):
    """genre: FMAK track id -> FMA root genre."""
    raw = giantsteps_mtg(gs, mtg)
    half = halves_giantsteps_mtg(raw)
    out = []
    for tid, s, key, conf, path in raw:
        k = parse_long(key)
        if not k or (s == 'mtg' and conf != '2'):
            continue
        out.append(dict(id=tid, set='GS' if s == 'giantsteps' else 'MTG', key=k, half=half[tid], path=path))
    truth = fmak_truth(fmak)
    if set(genre) != set(truth):
        sys.exit(f'FMAK genres for {len(genre)} tracks, keys for {len(truth)}')
    fh = halves_fmak(truth, genre)
    for i in sorted(truth):
        out.append(dict(id=f'fma{i}', set='FMAK', key=truth[i], half=fh[i],
                        path=os.path.join(fmak, 'audio', f'{i // 1000:03d}', f'{i:06d}.mp3')))
    return out


def write(rows, fn):
    with open(fn, 'w') as f:
        for r in rows:
            f.write(f"{r['id']}\t{r['set']}\t{r['key'][0]}\t{r['key'][1]}\t{r['half']}\t{r['path']}\n")


def read(fn):
    """The songs from a table key3_data.py wrote, in its order."""
    out = []
    with open(fn) as f:
        for line in f:
            tid, s, t, m, h, p = line.rstrip('\n').split('\t')
            out.append(dict(id=tid, set=s, key=(int(t), int(m)), half=h, path=p))
    return out


if __name__ == '__main__':
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument('--giantsteps', required=True)
    a.add_argument('--mtg', required=True)
    a.add_argument('--fmak', required=True)
    g = a.add_mutually_exclusive_group(required=True)
    g.add_argument('--fma-metadata')
    g.add_argument('--fmak-genres')
    a.add_argument('out')
    o = a.parse_args()
    ids = list(fmak_truth(o.fmak))
    if o.fma_metadata:
        genre = fmak_genres(o.fma_metadata, ids)
    else:
        with open(o.fmak_genres) as fh:
            genre = {int(p[0]): p[1] for p in (line.rstrip('\n').split('\t') for line in fh) if p[0].isdigit()}
    rows = build(o.giantsteps, o.mtg, o.fmak, genre)
    write(rows, o.out)
    c = collections.Counter((r['set'], r['half']) for r in rows)
    print(', '.join(f'{s} {h} {c[(s, h)]}' for s in SETS for h in ('tuning', 'heldback')))
