<!--
SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>

SPDX-License-Identifier: CC-BY-SA-4.0
-->

# Rebuilding the key's trained numbers

`src/key_weights.hpp` holds what KeyRevision 3 decides with: a small
network and the weights of the rerank of the 24 keys. These scripts make
it again from the public key sets (see "The key's trained numbers" in
`../README.md` for the sets and their licenses). They need Python 3 with
numpy, scipy and torch, and ffmpeg. Nothing they write belongs in the
repository but the header.

1. The songs and their halves, by rule (seeds and grouping in the script):

       key3_data.py --giantsteps GS --mtg MTG --fmak FMAK \
           --fma-metadata FMA_METADATA rows.tsv

   `GS` and `MTG` are checkouts of the two GiantSteps key repositories
   with their audio fetched, `FMAK` the Zenodo record unpacked,
   `FMA_METADATA` the Free Music Archive's `fma_metadata.zip` unpacked
   (for the genre each FMAK half is balanced on). Expect GiantSteps 302
   tuning and 302 held-back songs, GiantSteps MTG 584 and 575, FMAK 2,744
   and 2,745.

2. What is read of each song, one numbers file per song (an hour and a
   half with 6 processes on an AMD Ryzen 7 3800X):

       key3_extract.py rows.tsv features --jobs 6

3. The network, out of fold for the rerank and once on all tuning songs
   (about four hours on 4 cores of the same machine):

       key3_train.py oof rows.tsv features work
       key3_train.py final rows.tsv features work

4. The header:

       export_key_weights.py rows.tsv features work/cnn-final.pt \
           work/cnn-oof.tsv ../src/key_weights.hpp

Step 4 alone, from the shipped model and its out-of-fold probabilities,
gives the header byte for byte. Training again (step 3) gives a close
network, not the same one: torch's arithmetic differs between versions
and machines.

`key3_features.py` is the rerank's reading of a song and its fit, which
`src/key.cpp` computes the same way. The library and this Python
reference agree on the key of all but 4 of 7,252 songs, all near ties:
the rest of the difference comes from the features this code caches as
float16 (`logspec`, `mid60`), where the library keeps them as float or
double.
