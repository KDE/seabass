<!--
SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>

SPDX-License-Identifier: CC-BY-SA-4.0
-->

# My Tags: three exports of one small library

Three tracks and the 31 rows of rekordbox's My Tag vocabulary (4 categories,
27 tags), exported three times to the same stick by rekordbox 7.2.18 on
2026-12-28 (#369). Made from the real exports by `tools/make-mytag-fixture.py`;
`tools/check-fixture-deidentified.py` finds nothing of the originals in them.
No analysis files, no covers, no audio.

A name keeps its length and says which tag it is: "Tag 009" and "Ta09x" are
both tag 9, shorter names have the shorter form. Category ids are 1 to 4.

| Tag id | Category | export1, export2 | export3 |
|---|---|---|---|
| 2382471205 | 1, `Ca01x` | `Ta18x`, position 7 | position 8 |
| 2226801761 | 1, `Ca01x` | `Tag 015`, position 8 | position 7 |
| 1374247041 | 4, `Ca04xxx` | `Ta09x` | renamed to `Tag 009` |

| Track | export1 | export2 | export3 |
|---|---|---|---|
| 1 | 2382471205, 1374247041 | the same | the same |
| 2 | 2382471205 | the same | 2382471205, 1374247041 |
| 3 | 2226801761 | none: its row in exportExt.pdb is there with its presence bit clear | none |

exportExt.pdb and exportLibrary.db agree in each export, tag ids included.
The tag pages of all three hold deleted rows, and export2's live rows are in
another order than the tags.
