#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

"""Takes real data out of the committed test libraries, in place.

  python3 tools/clean-library-fixtures.py [--check]

--check changes nothing and exits 1 when something is left to do. A second
run finds nothing to do.

tests/fixtures/anonymized_library was exported by Seabass 0.6, whose
anonymizer left the album, genre and label names, some artists, and every
overwritten or deleted text in the files (#563). They get what today's
anonymizer writes, without changing what the tests count on: every string
keeps its length and encoding, every row its id and place, deleted rows
stay deleted rows (their texts are replaced, a deleted track still names a
file of its own), and export.pdb's sequence numbers stay. The writer of the
app cannot do this: each commit raises those. An ISRC goes from the present
rows too, My Tags are called "Tag 000" and on, and what tells one library from
another becomes what the anonymizer writes (#598): the number each track has
in rekordbox's database, the ids of the Engine library, the label of the
stick in the links of covers.

tests/fixtures/cue-offsets has seven click tracks among a hundred rows of a
real library. Those get names made from their ids, alike in export.pdb,
exportLibrary.db and m.db and as long as they were; what had one name still
has one. The click tracks and the playlists, which are made up, stay.

The My Tags of three more libraries are called "Tag 000" and on as well, in
exportExt.pdb and exportLibrary.db alike; a name too short for that gets a T and
its number. And each Engine library there gets a neutral id of its own.

In every library fixture, the number of the rekordbox database it came from
becomes 1 where there is one and stays 0 where there is none (#596): each
track's master_db_id in export.pdb, masterDbId and myTagMasterDBID in
exportLibrary.db.

Prints counts and file names, never a text it found. Works on copies: a file
is replaced only when what it holds, apart from what was meant to change,
reads back as before. Needs SQLCipher.
"""

import hashlib
import importlib.util
import os
import pathlib
import re
import shutil
import sqlite3
import struct
import sys
import tempfile

sys.dont_write_bytecode = True
TOOLS = pathlib.Path(__file__).resolve().parent
FIXTURES = TOOLS.parent / "tests" / "fixtures"
ANONYMIZED = FIXTURES / "anonymized_library"
CUE_OFFSETS = FIXTURES / "cue-offsets/stick"
CLICK = "beats-"
NEUTRAL = 1
# This library is there for its -wal: a copy of it that is opened without one
# is another test. Three transactions, as rekordbox left them.
LOGGED = FIXTURES / "onelibrary_playlist_tree/0-base/PIONEER/rekordbox/exportLibrary.db"
LOG_BYTES = 32 + 3 * (24 + 4096)
# Where exportExt.pdb and exportLibrary.db have the same tags.
TAGGED = [CUE_OFFSETS / "PIONEER/rekordbox", FIXTURES / "testshark_t73/stick/PIONEER/rekordbox"]
# Which number an Engine library's neutral id ends in. What was another
# library stays another one.
LIBRARY_IDS = {
    CUE_OFFSETS / "Engine Library/Database2/m.db": 10,
    CUE_OFFSETS / "Engine Library/Database2/hm.db": 11,
    CUE_OFFSETS / "Engine Library/Database2/sm.db": 12,
    CUE_OFFSETS / "Engine Library/Database2/stm.db": 13,
    FIXTURES / "one_stick_two_catalogs/engine/Database2/m.db": 20,
    FIXTURES / "duplicate_engine_library/Database2/m.db": 30,
    # One library, four times.
    FIXTURES / "testshark_t73/engine/m-before-R3.db": 40,
    FIXTURES / "testshark_t73/engine/m-after-R3c-save1.db": 40,
    FIXTURES / "testshark_t73/engine/m-after-R3d.db": 40,
    FIXTURES / "testshark_t73/engine/m-after-R1b.db": 40,
}


def tool(name):
    spec = importlib.util.spec_from_file_location(name.replace("-", "_"), TOOLS / (name + ".py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


# --- export.pdb ---------------------------------------------------------

PAGE = 4096
GROUP = 0x24
HEAP = 0x28
TRACKS, GENRES, ARTISTS, ALBUMS, LABELS, PLAYLISTS = 0, 1, 2, 3, 4, 7
WORDS = {GENRES: "Genre", ARTISTS: "Artist", ALBUMS: "Album", LABELS: "Label", PLAYLISTS: "Playlist"}
# exportLibrary.db has numbers of its own from 0 on: a genre there was never
# called as the same track's in export.pdb, and tests count on that.
FIRST = {GENRES: 100, LABELS: 100, ALBUMS: 2000}
MASTER_CONTENT_ID = 0x14
MASTER_DB_ID = 0x18
TRACK_ID = 0x48
TRACK_STRINGS = 0x5E
TRACK_STRING_COUNT = 21
TRACK_HEADER = TRACK_STRINGS + 2 * TRACK_STRING_COUNT
# Slots of a track row that hold a text someone typed or a tag gave.
# A tag in exportExt.pdb.
TAGS = 3
TAG_ROW = 0x0680
TAG_ID = 0x14
TAG_NAME = 0x1D
EMPTIED = {0, 1, 4, 12}  # ISRC, texter, message, mix name
COMMENT, TITLE, FILE_NAME, FILE_PATH = 16, 17, 19, 20
# What the other slots hold: numbers, dates, ON, an analysis file's path.
HARMLESS = re.compile(r"[\d\-:. ]*|ON|OFF|/PIONEER/USBANLZ/P[0-9A-F]{3}/[0-9A-F]{8}/ANLZ[0-9A-F]{4}\.DAT")


def u16(data, at):
    return struct.unpack_from("<H", data, at)[0]


def u32(data, at):
    return struct.unpack_from("<I", data, at)[0]


class Text:
    """One device_sql_string: where its characters are, and how wide."""

    def __init__(self, data, at, bound):
        kind = data[at]
        self.at = at
        if kind in (0x40, 0x90):
            self.end = at + u16(data, at + 1)
            self.start = at + 4
        elif kind & 1:
            self.end = at + (kind >> 1)
            self.start = at + 1
        else:
            raise ValueError("no string here")
        self.wide = kind == 0x90
        self.room = (self.end - self.start) // (2 if self.wide else 1)
        if self.end < self.start or self.end > bound:
            raise ValueError("a string past the end of its row")

    def read(self, data):
        raw = bytes(data[self.start:self.end])
        return raw.decode("utf-16-le", "replace") if self.wide else raw.decode("latin-1")

    def write(self, data, text):
        fitted = text[:self.room].ljust(self.room)
        raw = fitted.encode("utf-16-le" if self.wide else "ascii")
        data[self.start:self.start + len(raw)] = raw


def data_pages(data):
    """(table type, offset) of every data page in every table's chain."""
    for table in range(u32(data, 8)):
        kind, _, page, last = struct.unpack_from("<IIII", data, 0x1C + 16 * table)
        seen = set()
        while page not in seen and (page + 1) * PAGE <= len(data):
            seen.add(page)
            base = page * PAGE
            if not data[base + 0x1B] & 0x40:
                yield kind, base
            if page == last:
                break
            page = u32(data, base + 12)


def slots(data, base):
    """(row's offset in the file, present) for every slot the page has given out."""
    count = u32(data, base + 0x18) & 0x1FFF
    for i in range(count):
        group = base + PAGE - (i // 16) * GROUP
        yield base + HEAP + u16(data, group - 6 - 2 * (i % 16)), bool(u16(data, group - 4) >> (i % 16) & 1)


def name_at(data, kind, row):
    if kind == ARTISTS:
        return row + (u16(data, row + 0x0A) if u16(data, row) & 4 else data[row + 9])
    if kind == ALBUMS:
        return row + (u16(data, row + 0x16) if u16(data, row) & 4 else data[row + 0x15])
    return row + (20 if kind == PLAYLISTS else 4)


def name_header(data, kind, row):
    if kind == ARTISTS:
        return 0x0C if u16(data, row) & 4 else 0x0A
    if kind == ALBUMS:
        return 0x18 if u16(data, row) & 4 else 0x16
    return 20 if kind == PLAYLISTS else 4


def is_name_placeholder(text, word):
    """What placeholder() writes, or the start of it where the field is short."""
    text = text.rstrip()
    return bool(re.fullmatch("(?:%s |%s)" % (word, word[0]) + r"\d+", text)) or (word + " ").startswith(text)


class Names:
    """The next number of each kind that no row of the file has yet."""

    def __init__(self, data):
        self.taken = {kind: set() for kind in WORDS}
        for kind, base in data_pages(data):
            if kind not in WORDS:
                continue
            for row, present in slots(data, base):
                if present:
                    found = re.fullmatch(WORDS[kind] + r" (\d+)\s*", Text(data, name_at(data, kind, row), base + PAGE).read(data))
                    if found:
                        self.taken[kind].add(int(found.group(1)))

    def next(self, kind):
        number = FIRST.get(kind, 0)
        while number in self.taken[kind]:
            number += 1
        self.taken[kind].add(number)
        return "%s %03d" % (WORDS[kind], number)


def clean_deleted_track(data, row, bound, stems):
    """Placeholders in a deleted track's row; returns what of it is kept."""
    if row + TRACK_HEADER > bound:
        raise ValueError("no room for a track row")
    texts = {}
    for slot in range(TRACK_STRING_COUNT):
        at = row + u16(data, row + TRACK_STRINGS + 2 * slot)
        if at >= row + TRACK_HEADER:
            texts[slot] = Text(data, at, bound)
    # Named after the row, not after what it was called: two deleted rows
    # of one file go on naming one file.
    path = texts[FILE_PATH].read(data)
    if re.fullmatch(r"/Contents/d[0-9a-f]{5}\.\w+\s*", path):
        stem = path[len("/Contents/"):].split(".")[0]
    else:
        stem = stems.setdefault(path, "d%05x" % (u32(data, row + TRACK_ID) & 0xFFFFF))
    dot = path.rstrip().rfind(".")
    file = stem + (path.rstrip()[dot:].lower() if re.fullmatch(r"\.\w{2,4}", path.rstrip()[dot:]) else ".mp3")
    for slot, text in texts.items():
        if slot in EMPTIED:
            text.write(data, "")
        elif slot == COMMENT:
            text.write(data, stem + " Comment")
        elif slot == TITLE:
            text.write(data, stem + " Track")
        elif slot == FILE_NAME:
            text.write(data, file)
        elif slot == FILE_PATH:
            text.write(data, "/Contents/" + file)
        elif not HARMLESS.fullmatch(text.read(data)):
            text.write(data, "")
    if u32(data, row + MASTER_CONTENT_ID):
        data[row + MASTER_CONTENT_ID:row + MASTER_CONTENT_ID + 4] = data[row + TRACK_ID:row + TRACK_ID + 4]
    return [(row, row + TRACK_HEADER)] + [(t.at, t.end) for t in texts.values()]


def track_path(data, row, bound):
    return Text(data, row + u16(data, row + TRACK_STRINGS + 2 * FILE_PATH), bound).read(data)


def string_extent(data, at, bound):
    return (at, Text(data, at, bound).end)


def clean_texts(data, told, made_up=(), files=()):
    """Everything readable in an export.pdb that no present row needs, the
    names in those that do, and in a track what EMPTIED says. The present
    names of the kinds in made_up stay, and so do deleted rows of a track in
    files, by path, which are called as its present row is."""
    names = Names(data)
    stems = {}
    for kind, base in list(data_pages(data)):
        rows = list(slots(data, base))
        groups = (len(rows) + 15) // 16
        last = len(rows) - (groups - 1) * 16 if rows else 0
        # Rows may fill the page right up to the last slot given out.
        index = base + PAGE - ((groups - 1) * GROUP + 4 + 2 * last if rows else 0)
        starts = sorted({row for row, _ in rows})
        live = {row for row, present in rows if present}
        keep = []
        for row in sorted(live) + [row for row in starts if row not in live]:
            bound = min([s for s in starts if s > row] + [index])
            if row in live:
                if kind == TRACKS:
                    keep.append((row, row + TRACK_HEADER))
                    if u32(data, row + MASTER_CONTENT_ID):
                        data[row + MASTER_CONTENT_ID:row + MASTER_CONTENT_ID + 4] = data[row + TRACK_ID:row + TRACK_ID + 4]
                    for slot in range(TRACK_STRING_COUNT):
                        at = row + u16(data, row + TRACK_STRINGS + 2 * slot)
                        if at >= row + TRACK_HEADER:
                            keep.append(string_extent(data, at, bound))
                            text = Text(data, at, bound)
                            # "1" as the message says nothing; what an
                            # export has there is empty all the same.
                            if slot in EMPTIED and text.read(data).strip() and not (files and HARMLESS.fullmatch(text.read(data))):
                                text.write(data, "")
                                told["emptied"] += 1
                elif kind in WORDS:
                    at = name_at(data, kind, row)
                    text = Text(data, at, bound)
                    if kind not in made_up and not is_name_placeholder(text.read(data), WORDS[kind]):
                        text.write(data, names.next(kind))
                        told["names"] += 1
                    keep += [(row, row + name_header(data, kind, row)), (at, text.end)]
                else:
                    keep.append((row, bound))
                continue
            # A deleted row. One that no longer reads as a row (its space
            # was used again) is free space.
            if any(start < bound and end > row for start, end in keep):
                told["dropped"] += 1
                continue
            before = bytes(data[row:bound])
            try:
                if kind == TRACKS and track_path(data, row, bound) in files:
                    keep += [(row, row + TRACK_HEADER)] + [
                        string_extent(data, row + u16(data, row + TRACK_STRINGS + 2 * slot), bound) for slot in range(TRACK_STRING_COUNT)]
                elif kind == TRACKS:
                    keep += clean_deleted_track(data, row, bound, stems)
                elif kind in WORDS:
                    at = name_at(data, kind, row)
                    if at < row + name_header(data, kind, row):
                        raise ValueError("no name")
                    text = Text(data, at, bound)
                    if not is_name_placeholder(text.read(data), WORDS[kind]):
                        text.write(data, names.next(kind))
                    keep += [(row, row + name_header(data, kind, row)), (at, text.end)]
                elif not re.search(rb"[A-Za-z]{3}|(?:[A-Za-z]\0){3}", before):
                    keep.append((row, bound))
            except (ValueError, KeyError, IndexError, struct.error):
                data[row:bound] = before
                told["dropped"] += 1
            told["deleted"] += bytes(data[row:bound]) != before
        cursor = base + HEAP
        for start, end in sorted(keep) + [(index, index)]:
            if start > cursor:
                told["freed"] += sum(1 for b in data[cursor:start] if b)
                data[cursor:start] = bytes(start - cursor)
            cursor = max(cursor, end)


def neutral_track_numbers(data):
    changed = set()
    count = 0
    for kind, base in data_pages(data):
        if kind != TRACKS:
            continue
        for row in {row for row, _ in slots(data, base)}:
            if row + MASTER_DB_ID + 4 <= base + PAGE and u32(data, row + MASTER_DB_ID) not in (0, NEUTRAL):
                changed.add(u32(data, row + MASTER_DB_ID))
                struct.pack_into("<I", data, row + MASTER_DB_ID, NEUTRAL)
                count += 1
    for number in changed:
        if data.count(struct.pack("<I", number)):
            raise SystemExit("the database number still stands somewhere else in the file; look at where, nothing was written")
    return count


def live_rows(data, changing=()):
    """What a reader gets of the present rows, without their names and the
    track texts in changing."""
    result = []
    for kind, base in data_pages(data):
        for i, (row, present) in enumerate(slots(data, base)):
            if not present:
                result.append((kind, base, i, row, None))
            elif kind == TRACKS:
                head = bytearray(data[row:row + TRACK_HEADER])
                head[MASTER_DB_ID:MASTER_DB_ID + 4] = b"\0\0\0\0" if u32(head, MASTER_DB_ID) == 0 else b"\1\0\0\0"
                if changing and u32(head, MASTER_CONTENT_ID):
                    head[MASTER_CONTENT_ID:MASTER_CONTENT_ID + 4] = b"\1\0\0\0"
                texts = []
                for slot in range(TRACK_STRING_COUNT):
                    at = row + u16(data, row + TRACK_STRINGS + 2 * slot)
                    if at < row + TRACK_HEADER:
                        texts.append(None)
                    else:
                        text = Text(data, at, base + PAGE)
                        texts.append((text.at, text.end, None if slot in changing else text.read(data)))
                result.append((kind, base, i, row, bytes(head), texts))
            elif kind in WORDS:
                at = name_at(data, kind, row)
                text = Text(data, at, base + PAGE)
                result.append((kind, base, i, row, bytes(data[row:row + name_header(data, kind, row)]), at, text.end))
            else:
                result.append((kind, base, i, row))
    return result


def deleted_files(data):
    """As deletedTrackFilePaths() counts them."""
    live, dead = set(), set()
    for kind, base in data_pages(data):
        if kind != TRACKS:
            continue
        for row, present in slots(data, base):
            try:
                path = Text(data, row + u16(data, row + TRACK_STRINGS + 2 * FILE_PATH), base + PAGE).read(data).rstrip()
            except (ValueError, IndexError, struct.error):
                continue
            (live if present else dead).add(path)
    return len({path for path in dead - live if path.startswith("/")})


def clean_pdb(path, texts, check):
    before = path.read_bytes()
    data = bytearray(before)
    told = {"names": 0, "deleted": 0, "dropped": 0, "freed": 0, "emptied": 0}
    changing = EMPTIED if texts else ()
    if texts:
        clean_texts(data, told)
    numbers = neutral_track_numbers(data)
    if bytes(data) == before:
        return False
    if len(data) != len(before) or live_rows(before, changing) != live_rows(data, changing) or deleted_files(before) != deleted_files(data):
        raise SystemExit("%s would read back differently, so it was left as it was" % path)
    print("%s: %d track rows with a database number%s" % (
        path.relative_to(FIXTURES), numbers,
        ", %d names, %d texts such as an ISRC, %d deleted rows (%d more were no rows any more), %d bytes of free space"
        % (told["names"], told["emptied"], told["deleted"], told["dropped"], told["freed"]) if texts else ""))
    if not check:
        replace(path, bytes(data))
    return True


# --- the databases -------------------------------------------------------

def replace(path, data):
    beside = path.with_name(path.name + ".new")
    beside.write_bytes(data)
    os.replace(beside, path)


def decoded(raw):
    return raw.decode("utf-8", "surrogateescape")


def contents(db):
    """Every table's rows with their rowids, and the schema."""
    found = {"": db.execute("SELECT type, name, tbl_name, sql FROM sqlite_master ORDER BY type, name").fetchall()}
    for (name,) in db.execute("SELECT name FROM sqlite_master WHERE type = 'table'").fetchall():
        columns = [c[1] for c in db.execute('PRAGMA table_info("%s")' % name)]
        found[name] = (columns, db.execute('SELECT rowid, * FROM "%s" ORDER BY rowid' % name).fetchall())
    return found


def without(tables, changing):
    """contents() without the columns in changing: {table: {column}}."""
    result = {}
    for name, was in tables.items():
        if name in changing:
            keep = [0] + [i + 1 for i, c in enumerate(was[0]) if c not in changing[name]]
            was = [[row[i] for i in keep] for row in was[1]]
        result[name] = was
    return result


def neutral_id(number):
    return "00000000-0000-4000-8000-%012d" % number


def rename_overviews(folder, own, check):
    """The folders of overviews are called after the ids of libraries."""
    found = sorted(p.name for p in folder.iterdir() if p.is_dir()) if folder.is_dir() else []
    others = [name for name in found if name not in (own, neutral_id(0)) and not name.startswith("00000000-0000-4000-8000-")]
    renamed = {own: neutral_id(0)} if own in found and own != neutral_id(0) else {}
    renamed.update({name: neutral_id(i + 1) for i, name in enumerate(others)})
    for name, neutral in renamed.items():
        if (folder / neutral).exists():
            raise SystemExit("%s is there already; its folder was left as it was" % (folder / neutral))
        print("%s: a folder with a neutral id" % folder.relative_to(FIXTURES))
        if not check:
            (folder / name).rename(folder / neutral)
    return bool(renamed)


def clean_engine(path, scratch, check):
    copy = scratch / "m.db"
    shutil.copyfile(path, copy)
    db = sqlite3.connect(copy)
    db.text_factory = decoded
    before = contents(db)
    pragmas = [db.execute("PRAGMA " + p).fetchone() for p in ("user_version", "application_id", "page_size", "journal_mode")]
    own = db.execute("SELECT uuid FROM Information").fetchone()[0]
    for table, column in (("Information", "uuid"), ("Track", "originDatabaseUuid"), ("PlaylistEntity", "databaseUuid")):
        db.execute("UPDATE %s SET %s = ? WHERE %s = ?" % (table, column, column), (neutral_id(0), own))
        if db.execute("SELECT count(*) FROM %s WHERE %s NOT IN ('', ?)" % (table, column), (neutral_id(0),)).fetchone()[0]:
            raise SystemExit("%s has rows of another library, which nobody thought of; it was left as it was" % path)
    db.execute("UPDATE Track SET albumArtSourceHash = NULL WHERE albumArtSourceHash IS NOT NULL")
    link = b"image://fileart//media/"
    for row_id, value in db.execute("SELECT id, CAST(hash AS BLOB) FROM AlbumArt WHERE hash IS NOT NULL").fetchall():
        if value.startswith(link):
            db.execute("UPDATE AlbumArt SET hash = ? WHERE id = ?", (link + b"STICK" + value[value.index(b"/PIONEER/"):], row_id))
    db.commit()
    db.execute("VACUUM")
    changing = {"Information": {"uuid"}, "Track": {"originDatabaseUuid", "albumArtSourceHash"},
                "PlaylistEntity": {"databaseUuid"}, "AlbumArt": {"hash"}}
    same = without(before, changing) == without(contents(db), changing) and pragmas == [
        db.execute("PRAGMA " + p).fetchone() for p in ("user_version", "application_id", "page_size", "journal_mode")]
    db.close()
    if not same:
        raise SystemExit("%s would read back differently, so it was left as it was" % path)
    # The first page holds counters that move with every VACUUM.
    old, new = path.read_bytes(), copy.read_bytes()
    renamed = rename_overviews(path.parent / "OverviewData", own, check)
    if old[100:] == new[100:]:
        return renamed
    print("%s: compacted, %d bytes less" % (path.relative_to(FIXTURES), len(old) - len(new)))
    if not check:
        replace(path, new)
    return True


def clean_library_id(path, number, scratch, check):
    """An Engine database of another test library: its id and nothing else."""
    copy = scratch / "id.db"
    shutil.copyfile(path, copy)
    db = sqlite3.connect(copy)
    db.text_factory = decoded
    before = contents(db)
    own = db.execute("SELECT uuid FROM Information").fetchone()[0]
    changing = {"Information": {"uuid"}, "Track": {"originDatabaseUuid"}, "PlaylistEntity": {"databaseUuid"}}
    for table, columns in changing.items():
        column, = columns
        if table not in before:
            continue
        if db.execute("SELECT count(*) FROM %s WHERE %s NOT IN ('', ?)" % (table, column), (own,)).fetchone()[0]:
            raise SystemExit("%s has rows of another library, which nobody thought of; it was left as it was" % path)
        db.execute("UPDATE %s SET %s = ? WHERE %s = ?" % (table, column, column), (neutral_id(number), own))
    if own == neutral_id(number):
        db.close()
        return False
    pragmas = ("user_version", "application_id", "page_size", "journal_mode")
    was = [db.execute("PRAGMA " + p).fetchone() for p in pragmas]
    db.commit()
    db.execute("VACUUM")
    same = without(before, changing) == without(contents(db), changing) \
        and was == [db.execute("PRAGMA " + p).fetchone() for p in pragmas]
    db.close()
    new = copy.read_bytes()
    if not same or own.encode() in new:
        raise SystemExit("%s would read back differently, so it was left as it was" % path)
    print("%s: a neutral id for the library" % path.relative_to(FIXTURES))
    if not check:
        replace(path, new)
    return True


def clean_tags(path, check):
    """The names of the My Tags in an exportExt.pdb, deleted rows too. Returns
    whether something was to do, and what each tag is called by its id."""
    before = path.read_bytes()
    data = bytearray(before)
    rows = []
    for kind, base in data_pages(data):
        for row, present in slots(data, base):
            if kind != TAGS:
                continue
            if u16(data, row) != TAG_ROW:
                raise SystemExit("%s has a tag of a kind nobody thought of; it was left as it was" % path)
            rows.append((u32(data, row + TAG_ID), Text(data, row + data[row + TAG_NAME], base + PAGE), present))
    order = sorted({identity for identity, _, _ in rows})
    old, new = set(), {}
    for identity, text, present in rows:
        number = order.index(identity)
        name = "Tag %03d" % number if text.room >= 7 else "T" + str(number).zfill(text.room - 1)
        if text.room < 3 or new.setdefault(identity, name) != name:
            raise SystemExit("%s has a name with no room for another; it was left as it was" % path)
        if text.read(data).strip() != name:
            old.add(bytes(data[text.start:text.end]))
        text.write(data, name)
    if any(name in data for name in old):
        raise SystemExit("%s has the name of a tag outside its rows; it was left as it was" % path)
    if data == before:
        return False, new
    print("%s: %d names of tags" % (path.relative_to(FIXTURES), len(new)))
    if not check:
        replace(path, bytes(data))
    return True, new


def clean_one_library(path, scratch, texts, check, called=None):
    """`called`: what to call its My Tags by id; {} for "Tag 000" and on."""
    decrypt = tool("check-fixture-deidentified").decrypt_sqlcipher
    database = tool("make-mytag-fixture").Database
    work = scratch / "onelibrary"
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir()
    copy = work / path.name
    log = path.with_name(path.name + "-wal")
    has_log = path == LOGGED
    log_lost = has_log and (not log.exists() or log.stat().st_size != LOG_BYTES)

    def plain(name):
        # On a copy: a connection that closes takes the log away.
        there = work / name
        there.mkdir()
        for end in ("", "-wal"):
            if os.path.exists(str(copy) + end):
                shutil.copyfile(str(copy) + end, str(there / copy.name) + end)
        why = decrypt(there / copy.name, there / "plain.db")
        if why:
            raise SystemExit("%s: %s; it was left as it was" % (path, why))
        db = sqlite3.connect(there / "plain.db")
        db.text_factory = decoded
        return db

    shutil.copyfile(path, copy)
    if log.exists():
        shutil.copyfile(log, str(copy) + "-wal")
    old = plain("before")
    number = "typeof(%s) <> 'null' AND %s NOT IN (0, 1)"
    tracks = old.execute("SELECT count(*) FROM content WHERE " + number % (("masterDbId",) * 2)).fetchone()[0]
    tags = old.execute("SELECT count(*) FROM property WHERE " + number % (("myTagMasterDBID",) * 2)).fetchone()[0]
    typed = "isrc <> '' OR (djComment <> '' AND djComment NOT GLOB '* Comment')"
    fields = old.execute("SELECT count(*) FROM content WHERE " + typed).fetchone()[0] if texts else 0
    tagged = texts or called is not None
    ids = [row[0] for row in old.execute("SELECT myTag_id FROM myTag ORDER BY myTag_id")] if tagged else []
    names = {identity: (called or {}).get(identity, "Tag %03d" % i) for i, identity in enumerate(ids)}
    words = sum(names[identity] != name for identity, name in old.execute("SELECT myTag_id, name FROM myTag")) if tagged else 0
    if called and set(called) != set(ids):
        raise SystemExit("%s has other tags than exportExt.pdb; it was left as it was" % path)
    numbers = old.execute("SELECT count(*) FROM content WHERE masterContentId NOT IN (0, content_id)").fetchone()[0] if texts else 0
    if tracks + tags + fields + words + numbers == 0 and not log_lost:
        return False
    before = contents(old)
    old.close()

    db = database(copy)
    db.run("UPDATE content SET masterDbId = %d WHERE masterDbId <> 0" % NEUTRAL)
    db.run("UPDATE property SET myTagMasterDBID = %d WHERE myTagMasterDBID <> 0" % NEUTRAL)
    if texts:
        # As the title: "<number> Track".
        db.run("UPDATE content SET djComment = substr(title, 1, instr(title, ' ')) || 'Comment' "
               "WHERE djComment <> '' AND djComment NOT GLOB '* Comment'")
        db.run("UPDATE content SET isrc = NULL WHERE isrc IS NOT NULL")
        db.run("UPDATE content SET masterContentId = content_id WHERE masterContentId <> 0")
    for identity, name in names.items():
        db.run("UPDATE myTag SET name = '%s' WHERE myTag_id = %d" % (name, identity))
    db.run("VACUUM")
    db.run("PRAGMA wal_checkpoint(TRUNCATE)")
    db.close()
    if has_log:
        # What rekordbox's own log held: the tags taken out, the same tags
        # put back, the categories written again.
        db = database(copy)
        db.run("PRAGMA wal_autocheckpoint = 0")
        db.run("CREATE TEMP TABLE kept AS SELECT * FROM myTag")
        db.run("DELETE FROM myTag")
        db.run("INSERT INTO myTag SELECT * FROM kept")
        db.run("CREATE TEMP TABLE kinds AS SELECT * FROM category")
        db.run("BEGIN; DELETE FROM category; INSERT INTO category SELECT * FROM kinds; COMMIT")
        kept = work / "kept"
        kept.mkdir()
        for end in ("", "-wal"):
            shutil.copyfile(str(copy) + end, str(kept / copy.name) + end)
        db.close()
        for end in ("", "-wal"):
            shutil.copyfile(str(kept / copy.name) + end, str(copy) + end)
        if os.path.getsize(str(copy) + "-wal") != LOG_BYTES:
            raise SystemExit("%s: its new -wal is not three pages long; nothing was written" % path)

    new = plain("after")
    after = contents(new)
    new.close()
    changing = {"content": {"masterDbId"} | ({"isrc", "djComment", "masterContentId"} if texts else set()),
                "property": {"myTagMasterDBID"}, "myTag": {"name"} if tagged else set()}
    if without(before, changing) != without(after, changing):
        raise SystemExit("%s would read back differently, so it was left as it was" % path)
    print("%s: %d tracks and %d tag lists with a database number%s%s%s" % (
        path.relative_to(FIXTURES), tracks, tags, ", its -wal made again" if has_log else "",
        ", %d tracks with an ISRC or a comment, %d with their number" % (fields, numbers) if texts else "",
        ", %d tags" % words if tagged else ""))
    if not check:
        # Read before the log goes back: opening this copy again would
        # take the log into the database.
        replace(path, copy.read_bytes())
        if has_log:
            replace(log, pathlib.Path(str(copy) + "-wal").read_bytes())
    return True


# --- cue-offsets ----------------------------------------------------------

class NewNames:
    """What every row of cue-offsets is called, from its id on. Of the old
    text only the length and which rows share it go in, so what this makes of
    a cleaned library is the same again."""

    TABLES = {GENRES: "genre", ARTISTS: "artist", ALBUMS: "album"}
    ID_AT = {GENRES: 0, ARTISTS: 4, ALBUMS: 12}

    def __init__(self, data):
        self.places = []  # (Text, what it becomes)
        self.names = {}  # (kind, id) -> name
        self.tracks = {}  # id -> what its texts become, by slot
        self.ids = {}  # the path a track had -> its id
        rows = [(kind, row, base + PAGE) for kind, base in data_pages(data) for row, present in slots(data, base) if present]
        # Numbered by length: a name of two letters has one place for it.
        called, counted = {}, {}
        for kind, row, bound in rows:
            if kind not in self.TABLES:
                continue
            text = Text(data, name_at(data, kind, row), bound)
            old = text.read(data)
            word = WORDS[kind] + " " if len(old) >= len(WORDS[kind]) + 4 else WORDS[kind][0]
            if (kind, old) not in called:
                number = counted[kind, len(old)] = counted.get((kind, len(old)), -1) + 1
                called[kind, old] = word + str(number).zfill(len(old) - len(word))
            identity = u32(data, row + self.ID_AT[kind])
            self.names[kind, identity] = called[kind, old]
            self.places.append((text, called[kind, old]))
        folders, titles = {}, {}
        for kind, row, bound in rows:
            if kind != TRACKS:
                continue
            identity = u32(data, row + TRACK_ID)
            texts = {slot: Text(data, row + u16(data, row + TRACK_STRINGS + 2 * slot), bound)
                     for slot in (COMMENT, TITLE, FILE_NAME, FILE_PATH)}
            old = {slot: text.read(data) for slot, text in texts.items()}
            new = dict(old)
            if not old[FILE_NAME].startswith(CLICK):
                stem = hashlib.sha1(b"cue-offsets %d" % identity).hexdigest()[:6]
                folder, file = old[FILE_PATH].rsplit("/", 1)
                if file != old[FILE_NAME]:
                    self.stop("a path does not end in the name of its file")
                end = file[file.rindex("."):]
                new[FILE_NAME] = stem.ljust(len(file) - len(end), "0") + end
                number = folders.setdefault(folder, len(folders))
                new[FILE_PATH] = "/Contents/%s/%s" % (str(number).zfill(len(folder) - len("/Contents/")), new[FILE_NAME])
                if old[TITLE] not in titles:
                    room = texts[TITLE].room
                    titles[old[TITLE]] = (stem + " Track")[:room].rstrip().ljust(room, "0")
                new[TITLE] = titles[old[TITLE]]
                if old[COMMENT].strip():
                    room = texts[COMMENT].room
                    new[COMMENT] = (stem + " Comment")[:room].rstrip().ljust(room, "0")
            self.places += [(texts[slot], new[slot]) for slot in texts]
            self.ids[old[FILE_PATH]] = self.ids[new[FILE_PATH]] = identity
            new[ARTISTS] = self.names.get((ARTISTS, u32(data, row + 0x44)), "")
            self.tracks[identity] = new
        # What a track was before rekordbox wrote it anew.
        for kind, base in data_pages(data):
            for row, present in slots(data, base):
                if kind != TRACKS or present:
                    continue
                try:
                    texts = {slot: Text(data, row + u16(data, row + TRACK_STRINGS + 2 * slot), base + PAGE)
                             for slot in (COMMENT, TITLE, FILE_NAME, FILE_PATH)}
                    identity = self.ids.get(texts[FILE_PATH].read(data))
                except (ValueError, IndexError, struct.error):
                    continue
                if identity is not None:
                    for slot, text in texts.items():
                        self.places.append((text, self.tracks[identity][slot].ljust(text.room, "0")
                                            if text.read(data).strip() else text.read(data)))
        for text, new in self.places:
            if len(new) != text.room and new != text.read(data):
                self.stop("a text would not keep its length")
        if len({new[FILE_PATH] for new in self.tracks.values()}) != len(self.tracks) \
                or len(set(titles.values())) != len(titles) or len({(k, n) for (k, _), n in called.items()}) != len(called):
            self.stop("two names would become one")

    @staticmethod
    def stop(why):
        raise SystemExit("cue-offsets: %s; nothing was written" % why)


def clean_cue_offsets(scratch, check):
    pdb = CUE_OFFSETS / "PIONEER/rekordbox/export.pdb"
    mirror = CUE_OFFSETS / "PIONEER/rekordbox/exportLibrary.db"
    engine = CUE_OFFSETS / "Engine Library/Database2/m.db"
    cleaned = {}

    before = pdb.read_bytes()
    data = bytearray(before)
    new = NewNames(data)
    for text, name in new.places:
        text.write(data, name)
    clean_texts(data, {"names": 0, "deleted": 0, "dropped": 0, "freed": 0, "emptied": 0}, {PLAYLISTS}, {track[FILE_PATH] for track in new.tracks.values()})
    changing = EMPTIED | {COMMENT, TITLE, FILE_NAME, FILE_PATH}
    if live_rows(before, changing) != live_rows(data, changing) or deleted_files(before) != deleted_files(data):
        new.stop("export.pdb would read back differently")
    if data != before:
        cleaned[pdb] = bytes(data)

    # The databases, by the ids and the paths that export.pdb has.
    work = scratch / "cue-offsets"
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir()
    copy = work / mirror.name
    shutil.copyfile(mirror, copy)

    def plain(name):
        why = tool("check-fixture-deidentified").decrypt_sqlcipher(copy, work / name)
        if why:
            new.stop(why)
        db = sqlite3.connect(work / name)
        db.text_factory = decoded
        return db

    old = plain("before.db")
    updates = []
    for identity, title, path, file, comment in old.execute("SELECT content_id, title, path, fileName, djComment FROM content"):
        track = new.tracks[identity]
        if new.ids.get(path) != identity:
            new.stop("exportLibrary.db has a track that export.pdb has not")
        wanted = (track[TITLE], track[FILE_PATH], track[FILE_NAME], track[COMMENT] if comment else comment)
        if wanted != (title, path, file, comment):
            updates.append("UPDATE content SET title = '%s', path = '%s', fileName = '%s' WHERE content_id = %d"
                           % (*wanted[:3], identity))
            if comment:
                updates.append("UPDATE content SET djComment = '%s' WHERE content_id = %d" % (wanted[3], identity))
    for kind, table in NewNames.TABLES.items():
        for identity, name in old.execute("SELECT %s_id, name FROM %s" % (table, table)):
            if new.names[kind, identity] != name:
                updates.append("UPDATE %s SET name = '%s' WHERE %s_id = %d" % (table, new.names[kind, identity], table, identity))
    was = contents(old)
    old.close()
    if updates:
        db = tool("make-mytag-fixture").Database(copy)
        for update in updates + ["VACUUM", "PRAGMA wal_checkpoint(TRUNCATE)"]:
            db.run(update)
        db.close()
        now = plain("after.db")
        changing = {"content": {"title", "path", "fileName", "djComment"}, "genre": {"name"}, "artist": {"name"}, "album": {"name"}}
        if without(was, changing) != without(contents(now), changing):
            new.stop("exportLibrary.db would read back differently")
        now.close()
        cleaned[mirror] = copy.read_bytes()

    copy = work / engine.name
    shutil.copyfile(engine, copy)
    db = sqlite3.connect(copy)
    db.text_factory = decoded
    was = contents(db)
    changed = False
    for row_id, path, file, title, artist, comment, edited in db.execute(
            "SELECT id, path, filename, title, artist, comment, lastEditTime FROM Track").fetchall():
        if not path.startswith("../") or path[2:] not in new.ids:
            new.stop("m.db has a track that export.pdb has not")
        track = new.tracks[new.ids[path[2:]]]
        wanted = (".." + track[FILE_PATH], track[FILE_NAME], track[TITLE], track[ARTISTS] if artist else artist,
                  track[COMMENT] if comment else comment)
        if wanted != (path, file, title, artist, comment):
            changed = True
            db.execute("UPDATE Track SET path = ?, filename = ?, title = ?, artist = ?, comment = ? WHERE id = ?", (*wanted, row_id))
            # A trigger of Engine's puts the time of today there.
            db.execute("UPDATE Track SET lastEditTime = ? WHERE id = ?", (edited, row_id))
    db.commit()
    if changed:
        db.execute("VACUUM")
        changing = {"Track": {"path", "filename", "title", "artist", "comment"}}
        if without(was, changing) != without(contents(db), changing):
            new.stop("m.db would read back differently")
    db.close()
    if changed:
        cleaned[engine] = copy.read_bytes()

    for path, data in cleaned.items():
        print("%s: names made from the ids of its rows" % path.relative_to(FIXTURES))
    if not check:
        for path, data in cleaned.items():
            replace(path, data)
    return bool(cleaned)


def main():
    if sys.argv[1:] not in ([], ["--check"]):
        raise SystemExit("usage: clean-library-fixtures.py [--check]")
    check = sys.argv[1:] == ["--check"]
    changed = False
    with tempfile.TemporaryDirectory() as scratch:
        scratch = pathlib.Path(scratch)
        changed |= clean_cue_offsets(scratch, check)
        called = {LOGGED: {}}
        for folder in TAGGED:
            touched, called[folder / "exportLibrary.db"] = clean_tags(folder / "exportExt.pdb", check)
            changed |= touched
        for path, number in LIBRARY_IDS.items():
            changed |= clean_library_id(path, number, scratch, check)
        for path in sorted(FIXTURES.rglob("*")):
            texts = ANONYMIZED in path.parents
            if path.suffix == ".pdb" and not path.name.startswith("exportExt"):
                changed |= clean_pdb(path, texts, check)
            elif path.name == "exportLibrary.db":
                changed |= clean_one_library(path, scratch, texts, check, called.get(path))
            elif texts and path.name == "m.db":
                changed |= clean_engine(path, scratch, check)
    if not changed:
        print("nothing to do")
    return 1 if check and changed else 0


if __name__ == "__main__":
    sys.exit(main())
