#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

"""Clone Stick does not speak of a backup its person never made (#641).

A clone writes its target with restore_stick_backup.cpp. Each text there that
speaks of a backup or a restore is said through forRun("as a restore", "as a
copy"), or it is in NOT_BY_A_CLONE or OF_THE_ARCHIVE below, with the reason.
This reads the source and names

- a text with such a word that is neither,
- the copy half of a pair that still has such a word, but for COPY_MAY_SAY,
- a pair whose halves are the same, and
- a line of the lists below that no text has any more.

A new text fails here. Give it its other half, or look whether a clone can
show it and add it to a list.
"""

import re
import sys
from pathlib import Path

SOURCE = Path(__file__).resolve().parent.parent / "src/application/use_cases/restore_stick_backup.cpp"
WORDS = re.compile(r"\b(restor\w*|back(?:s|ed|ing)?[ -]?ups?)\b", re.I)

# A part of a text that is right in a copy too.
COPY_MAY_SAY = [
    "earlier restore or copy",  # what lies there can be of either
    "earlier restores or copies",
    "placed by a restore or copy",
    "so a backup of the stick may take the database without it",  # one made later
    "before you back the stick up",
    "the backup's manifest",  # the archive that a clone makes on its way
    "the backup of the source stick",
]

# The archive itself, which a clone has as well.
OF_THE_ARCHIVE = [
    "the backup is read only here",
    "the backup is shorter than its journaled pre-update length",
    "could not open the backup: ",
    "the backup file is empty",
    "the backup is unreadable: ",
    "the backup's manifest is missing or damaged: ",
    "backup data for ",
    "could not lock the backup: ",
    "Seabass/backups/.write.lock",  # a path
    "not everything an earlier restore or copy wrote reached this USB Stick",
]

NOT_BY_A_CLONE = [
    # A target that is no stick; a clone's always is.
    "Restore to another drive.",
    # extrasStayReason(): a run that is a copy says it of the source stick.
    "the backup was stopped before it had read the whole stick",
    "the backup could not read every library",
    "the backup left out a library that was too large",
    "the backup could not read the whole stick",
    # logNoteSentence(): only on Restore's page, before it starts.
    ", and eject it properly before you restore.",
    "The restore puts the backup's library in its place, and ",
    "The restore leaves this library as it is, because ",
    "The backup does not hold this library, so this exact restore removes it, with ",
    "The backup does not hold this library, so the restore leaves it as it is. ",
    # targetPartlyRestored, which only a restore is given.
    "still only partly restored from the restore that stopped earlier",
    # confirmedExtras, likewise.
    "files that are not in the backup were added to the drive",
    # keptAsChanged() has its own two words.
    "restore",
]


def tokens(text):
    """The code as (kind, value, line): strings unescaped, comments gone."""
    pattern = re.compile(r'//[^\n]*|/\*.*?\*/|"((?:\\.|[^"\\])*)"|\'(?:\\.|[^\'\\])*\'|\w+|[^\s\w]', re.S)
    for found in pattern.finditer(text):
        value = found.group(0)
        if value.startswith("//") or value.startswith("/*"):
            continue
        line = text.count("\n", 0, found.start()) + 1
        if value.startswith('"'):
            yield "text", found.group(1).replace('\\"', '"'), line
        else:
            yield "code", value, line


def texts(source):
    """Every text, literals that stand together as one: (halves, line)."""
    code = re.sub(r"^\s*#\s*include[^\n]*", "", source, flags=re.M)
    joined = []
    for kind, value, line in tokens(code):
        if kind == "text" and joined and joined[-1][0] == "text":
            joined[-1] = ("text", joined[-1][1] + value, joined[-1][2])
        else:
            joined.append((kind, value, line))
    at = 0
    while at < len(joined):
        kind, value, line = joined[at]
        shape = [one[0] if one[0] == "text" else one[1] for one in joined[at:at + 6]]
        if shape == ["forRun", "(", "text", ",", "text", ")"]:
            yield (joined[at + 2][1], joined[at + 4][1]), line
            at += 6
            continue
        if kind == "code" and value == "forRun" and shape[1:2] == ["("]:
            yield (None, None), line
        elif kind == "text":
            yield (value,), line
        at += 1


def main():
    wrong = []
    pairs = 0
    used = set()
    for halves, line in texts(SOURCE.read_text(encoding="utf-8")):
        where = f"{SOURCE.name}:{line}: "
        if halves == (None, None):
            wrong.append(where + "forRun() takes two texts of the source, and nothing else")
        elif len(halves) == 2:
            pairs += 1
            restore, copy = halves
            if restore == copy:
                wrong.append(where + f'both halves say "{copy}"')
            if not WORDS.search(restore):
                wrong.append(where + f'no word of a backup or a restore in "{restore}"')
            rest = copy
            for allowed in COPY_MAY_SAY:
                if allowed in rest:
                    used.add(allowed)
                    rest = rest.replace(allowed, "")
            if WORDS.search(rest):
                wrong.append(where + f'a copy would say "{copy}"')
        elif WORDS.search(halves[0]):
            known = [one for one in OF_THE_ARCHIVE + NOT_BY_A_CLONE
                     if (halves[0] == one if one == "restore" else one in halves[0])]
            used.update(known)
            if not known:
                wrong.append(where + f'no other half for a copy: "{halves[0]}"')
    for one in COPY_MAY_SAY + OF_THE_ARCHIVE + NOT_BY_A_CLONE:
        if one not in used:
            wrong.append(f'no text has this of the lists any more: "{one}"')
    if pairs == 0:
        wrong.append("no pair of texts was found")
    for one in wrong:
        print(one)
    print(f"{'FAILED' if wrong else 'ok'}: {pairs} texts with a half for a copy, {len(wrong)} wrong")
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
