#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

"""Makes tests/fixtures/mytags from real rekordbox exports (#369).

    tools/make-mytag-fixture.py --out tests/fixtures/mytags EXPORT...

Each EXPORT is the PIONEER folder of one export of the same small library,
in the order they were made; they become export1, export2, ... Only
export.pdb, exportExt.pdb and exportLibrary.db are taken, never an analysis
file, a cover, a settings file or anything else on the stick. The originals
are read, never written.

In all of them, and alike in all of them, so that the same track and the
same tag still read as the same:

  * every title, artist, album, genre, label, playlist, comment, file name,
    path and My Tag name becomes a placeholder of the SAME LENGTH, so no row
    moves and the pages stay as rekordbox laid them out. Rows whose presence
    bit is clear are rewritten too: they still hold their old text;
  * the ids of the rekordbox database the export came from (masterDbId,
    masterContentId, myTagMasterDBID) become 1 or the track's own id;
  * dates, file sizes and the analysis file paths (which are computed from
    the song's path) become fixed values.

Tag ids, track ids, positions, tempo, length and key stay: they are what the
fixture is for.

It knows the rows that a small library has. A string of a kind it does not
know stops it, and what it wrote is then checked with

    tools/check-fixture-deidentified.py --source <stick> --candidate <exportN>

which is what says that nothing was left. Needs libsqlcipher.
"""

import argparse
import ctypes
import ctypes.util
import importlib.util
import re
import shutil
import sys
import tempfile
from pathlib import Path

sys.dont_write_bytecode = True
_spec = importlib.util.spec_from_file_location("check_fixture", Path(__file__).with_name("check-fixture-deidentified.py"))
check = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(check)

FILES = ("export.pdb", "exportExt.pdb", "exportLibrary.db")
DATE = "2026-01-01"
HEAP = 0x28


def u2(d, at):
    return int.from_bytes(d[at:at + 2], "little")


def u4(d, at):
    return int.from_bytes(d[at:at + 4], "little")


def put4(d, at, value):
    d[at:at + 4] = value.to_bytes(4, "little")


def placeholder(kind, number, length):
    """"Track 001xxx", or "T1xx" where that does not fit; always `length` long."""
    if length == 0:
        return ""
    for text in ("%s %03d" % (kind, number), "%s%02d" % (kind[:2], number), "%s%d" % (kind[0], number)):
        if len(text) <= length:
            return text + "x" * (length - len(text))
    sys.exit("a %s of %d characters is too short for a placeholder" % (kind, length))


def file_name_placeholder(number, name):
    dot = name.rfind(".")
    ending = name[dot:] if 0 < dot and len(name) - dot <= 5 else ""
    return placeholder("File", number, len(name) - len(ending)) + ending


def path_placeholder(number, path):
    """/Contents/xxx.../<file name>, the folders run together into one."""
    folder, slash, name = path.rpartition("/")
    if not folder.startswith("/Contents/") or not slash:
        sys.exit("a track path that does not start with /Contents/")
    return "/Contents/" + "x" * (len(folder) - len("/Contents/")) + "/" + file_name_placeholder(number, name)


def analysis_placeholder(number, path):
    if not path:
        return ""
    made = "/PIONEER/USBANLZ/P%03d/%08X/ANLZ0000.DAT" % (number, number)
    if len(made) != len(path):
        sys.exit("an analysis file path of an unknown shape")
    return made


def tag_placeholder(tag_id, name, number_of):
    # A category's id is its number, 1 and up; a tag's is a large number.
    return placeholder("Category" if tag_id < 256 else "Tag", number_of[tag_id], len(name))


# --- the two .pdb files ------------------------------------------------------

def string_at(d, at):
    """(where the text starts, its bytes, its encoding), None for one that is
    not a DeviceSQL string."""
    kind = d[at]
    if kind & 1:
        return at + 1, (kind >> 1) - 1, "ascii"
    if kind in (0x40, 0x90):
        return at + 4, u2(d, at + 1) - 4, "ascii" if kind == 0x40 else "utf-16-le"
    return None


def read_string(d, at):
    found = string_at(d, at)
    if found is None:
        sys.exit("no string at %#x" % at)
    start, size, encoding = found
    return bytes(d[start:start + size]).decode(encoding)


def write_string(d, at, text):
    start, size, encoding = string_at(d, at)
    made = text.encode(encoding)
    if len(made) != size:
        sys.exit("a placeholder of another length than the text it replaces")
    d[start:start + size] = made


def slots(d):
    """(page type, where the row starts, present) of every row slot in use."""
    page_len = u4(d, 4)
    for page in range(page_len, len(d) - page_len + 1, page_len):
        if d[page + 0x1B] & 0x40:
            continue
        count = int.from_bytes(d[page + 0x18:page + 0x1B], "little") & 0x1FFF
        for index in range(count):
            group, row = divmod(index, 16)
            base = page + page_len - group * 0x24
            yield u4(d, page + 8), page + HEAP + u2(d, base - 6 - 2 * row), bool(u2(d, base - 4) >> row & 1)


def clear_left_over(d, names_at):
    """Zeroes what follows a row's last string, up to the next row: rekordbox
    writes a shorter row into a deleted one's place and leaves the end of the
    old name behind it. `names_at` gives each row's last string by table."""
    page_len = u4(d, 4)
    starts = {}
    for _table, row, _present in slots(d):
        starts.setdefault(row // page_len, set()).add(row)
    for table, row, _present in slots(d):
        if table not in names_at:
            continue
        page = row // page_len
        after = [s for s in starts[page] if s > row]
        end_of_heap = page * page_len + HEAP + u2(d, page * page_len + 0x1E)
        start, size, _encoding = string_at(d, names_at[table](d, row))
        # A tag row's second string, empty, is the one byte 03 behind its name.
        first = start + size + (1 if d[start + size] == 0x03 else 0)
        for at in range(first, min(after) if after else end_of_heap):
            d[at] = 0


def scrub_track(d, row):
    if u2(d, row) != 0x24:
        sys.exit("a track row of an unknown shape")
    number = u4(d, row + 0x48)
    put4(d, row + 0x10, 1000000 + number)  # file_size
    put4(d, row + 0x14, number)            # the master database's content id
    put4(d, row + 0x18, 1)                 # and that database's own id
    for i in range(21):
        at = row + u2(d, row + 0x5E + 2 * i)
        text = read_string(d, at)
        if text == "" or re.fullmatch(r"\d{1,2}|ON", text):
            continue  # nothing, a counter, or the on switch
        if i in (10, 15) and re.fullmatch(r"\d{4}-\d\d-\d\d", text):
            made = DATE
        elif i == 14:
            made = analysis_placeholder(number, text)
        elif i == 16:
            made = placeholder("Comment", number, len(text))
        elif i == 17:
            made = placeholder("Track", number, len(text))
        elif i == 19:
            made = file_name_placeholder(number, text)
        elif i == 20:
            made = path_placeholder(number, text)
        else:
            sys.exit("track string %d holds text this does not know" % i)
        write_string(d, at, made)


def scrub_named(kind, id_at, name_at):
    def scrub(d, row):
        at = row + (name_at(d, row) if callable(name_at) else name_at)
        write_string(d, at, placeholder(kind, u4(d, row + id_at), len(read_string(d, at))))
    return scrub


def near_or_far(near, far):
    return lambda d, row: u2(d, row + far) if u2(d, row) & 4 else d[row + near]


def scrub_history_date(d, row):
    if d[row + 12] != 0x17:
        sys.exit("a history row of an unknown shape")
    write_string(d, row + 12, DATE)


PDB_TABLES = {
    0: scrub_track,
    1: scrub_named("Genre", 0, 4),
    2: scrub_named("Artist", 4, near_or_far(0x09, 0x0A)),
    3: scrub_named("Album", 12, near_or_far(0x15, 0x16)),
    4: scrub_named("Label", 0, 4),
    7: scrub_named("Playlist", 12, 0x14),
    19: scrub_history_date,
    # Format vocabulary, or numbers only.
    5: None, 6: None, 8: None, 13: None, 16: None, 17: None, 18: None,
}


def scrub_pdb(d):
    for table, row, _present in slots(d):
        if table not in PDB_TABLES:
            sys.exit("export.pdb: rows in table %d, which this does not know" % table)
        if PDB_TABLES[table]:
            PDB_TABLES[table](d, row)
    clear_left_over(d, {
        0: lambda d, row: row + u2(d, row + 0x5E + 2 * 20),
        1: lambda d, row: row + 4,
        2: lambda d, row: row + near_or_far(0x09, 0x0A)(d, row),
        3: lambda d, row: row + near_or_far(0x15, 0x16)(d, row),
        4: lambda d, row: row + 4,
        7: lambda d, row: row + 0x14,
    })


def tag_rows(d):
    for table, row, present in slots(d):
        if table == 3:
            yield row, u4(d, row + 20), row + near_or_far(0x1D, 0x1E)(d, row), present


def scrub_ext(d, number_of):
    for table, row, _present in slots(d):
        if table == 7:
            put4(d, row + 24, 1)  # the id of the database the tags came from
        elif table not in (3, 4):
            sys.exit("exportExt.pdb: rows in table %d, which this does not know" % table)
    for _row, tag_id, at, _present in tag_rows(d):
        write_string(d, at, tag_placeholder(tag_id, read_string(d, at), number_of))
    clear_left_over(d, {3: lambda d, row: row + near_or_far(0x1D, 0x1E)(d, row)})


# --- exportLibrary.db --------------------------------------------------------

class Database:
    """An SQLCipher database, through the library: Python has no module for it."""

    def __init__(self, path):
        self.lib = ctypes.CDLL(ctypes.util.find_library("sqlcipher") or "libsqlcipher.so.1")
        self.lib.sqlite3_open_v2.argtypes = [ctypes.c_char_p, ctypes.POINTER(ctypes.c_void_p), ctypes.c_int, ctypes.c_char_p]
        self.lib.sqlite3_close.argtypes = [ctypes.c_void_p]
        self.callback = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(ctypes.c_char_p),
                                         ctypes.POINTER(ctypes.c_char_p))
        self.lib.sqlite3_exec.argtypes = [ctypes.c_void_p, ctypes.c_char_p, self.callback, ctypes.c_void_p,
                                          ctypes.POINTER(ctypes.c_char_p)]
        self.db = ctypes.c_void_p()
        if self.lib.sqlite3_open_v2(str(path).encode(), ctypes.byref(self.db), 0x2, None) != 0:
            sys.exit("exportLibrary.db did not open")
        self.run("PRAGMA key = '%s'" % check.onelibrary_key())

    def run(self, sql):
        rows = []

        def row(_context, count, values, _names):
            rows.append([values[i].decode() if values[i] is not None else None for i in range(count)])
            return 0

        error = ctypes.c_char_p()
        if self.lib.sqlite3_exec(self.db, sql.encode(), self.callback(row), None, ctypes.byref(error)) != 0:
            sys.exit("exportLibrary.db: %s" % (error.value or b"").decode(errors="replace"))
        return rows

    def set(self, table, id_column, row_id, column, value):
        self.run('UPDATE "%s" SET "%s" = \'%s\' WHERE "%s" = %s' % (table, column, value.replace("'", "''"), id_column, row_id))

    def close(self):
        self.lib.sqlite3_close(self.db)


# Text the formats write themselves.
KEPT_TEXT = {("key", "name"), ("color", "name"), ("menuItem", "name"), ("image", "path"),
             ("property", "dbVersion"), ("myTag", "name")}  # myTag is rewritten on its own below


def scrub_database(path, number_of):
    db = Database(path)
    for table, _sql in db.run("SELECT name, sql FROM sqlite_master WHERE type = 'table'"):
        text_columns = [c[1] for c in db.run('PRAGMA table_info("%s")' % table) if c[2].lower().startswith("varchar")]
        id_column = db.run('PRAGMA table_info("%s")' % table)[0][1]
        for column in text_columns:
            if (table, column) in KEPT_TEXT:
                continue
            # An empty text stays empty, as NULL stays NULL.
            for row_id, text in db.run('SELECT "%s", "%s" FROM "%s" WHERE "%s" <> \'\'' % (id_column, column, table, column)):
                number = int(row_id) if table != "property" else 0
                if table == "property":
                    db.run('UPDATE property SET "%s" = \'%s\'' % (column, DATE if column == "createdDate" else "Device"))
                    continue
                if table == "content":
                    if column in ("dateCreated", "dateAdded", "releaseDate"):
                        made = DATE
                    elif column in ("title", "titleForSearch"):
                        made = placeholder("Track", number, len(text))
                    elif column == "djComment":
                        made = placeholder("Comment", number, len(text))
                    elif column == "path":
                        made = path_placeholder(number, text)
                    elif column == "fileName":
                        made = file_name_placeholder(number, text)
                    elif column == "analysisDataFilePath":
                        made = analysis_placeholder(number, text)
                    else:
                        sys.exit("content.%s holds text this does not know" % column)
                elif table in ("artist", "album", "genre", "label", "playlist"):
                    made = placeholder(table.capitalize(), number, len(text))
                else:
                    sys.exit("%s.%s holds text this does not know" % (table, column))
                db.set(table, id_column, row_id, column, made)
    for tag_id, name in db.run("SELECT myTag_id, name FROM myTag"):
        db.set("myTag", "myTag_id", tag_id, "name", tag_placeholder(int(tag_id), name, number_of))
    db.run("UPDATE content SET masterDbId = 1, masterContentId = content_id, fileSize = 1000000 + content_id")
    db.run("UPDATE property SET myTagMasterDBID = 1")
    # rekordbox numbers the covers itself; the name says nothing, but it is a
    # file name of the source stick, which the check looks for.
    db.run("UPDATE image SET path = 'Artwork/removed.jpg'")
    db.run("VACUUM")  # no old text in free pages
    db.close()


def main():
    parser = argparse.ArgumentParser(description="Makes tests/fixtures/mytags from real rekordbox exports.")
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("exports", nargs="+", type=Path, metavar="EXPORT", help="the PIONEER folder of one export")
    args = parser.parse_args()

    read = [bytearray((e / "rekordbox" / "exportExt.pdb").read_bytes()) for e in args.exports]
    names = {}
    for d in read:
        for _row, tag_id, at, _present in tag_rows(d):
            names.setdefault(tag_id, set()).add(read_string(d, at))
    # Categories by their id, tags in the order of theirs.
    number_of = {tag_id: tag_id for tag_id in names if tag_id < 256}
    number_of.update({tag_id: i + 1 for i, tag_id in enumerate(sorted(t for t in names if t >= 256))})
    for tag_id, had in names.items():
        if len({tag_placeholder(tag_id, name, number_of) for name in had}) != len(had):
            sys.exit("a tag was renamed to a name of the same length: the rename would not show")

    with tempfile.TemporaryDirectory(prefix="mytag-fixture-") as scratch:
        for n, export in enumerate(args.exports, 1):
            made = Path(scratch) / ("export%d" % n) / "PIONEER" / "rekordbox"
            made.mkdir(parents=True)
            pdb = bytearray((export / "rekordbox" / "export.pdb").read_bytes())
            scrub_pdb(pdb)
            (made / "export.pdb").write_bytes(pdb)
            scrub_ext(read[n - 1], number_of)
            (made / "exportExt.pdb").write_bytes(read[n - 1])
            shutil.copyfile(export / "rekordbox" / "exportLibrary.db", made / "exportLibrary.db")
            scrub_database(made / "exportLibrary.db", number_of)
            for left in made.iterdir():
                if left.name not in FILES:
                    sys.exit("%s was left beside the database" % left.name)
        args.out.mkdir(parents=True, exist_ok=True)
        for n in range(1, len(args.exports) + 1):
            shutil.copytree(Path(scratch) / ("export%d" % n), args.out / ("export%d" % n), dirs_exist_ok=True)
    print("made %d export(s) in %s; now check each with tools/check-fixture-deidentified.py" % (len(args.exports), args.out))


if __name__ == "__main__":
    main()
