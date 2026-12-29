// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The verifier is the last thing between a DJ's real library metadata and
// a zip they upload to a stranger. Until now the only thing exercising it
// was the `verify_anonymized_export` tool pointed at the committed
// fixture -- which is already clean, so the tool had only ever run its
// happy path. Nothing had ever shown it refusing anything.
//
// A gate that has never been seen to close is not known to close. So each
// case here plants a specific leak in a copy of the fixture and asserts
// the verifier catches that leak, plus one case asserting the clean copy
// still passes.
//
// The fixture itself has to pass: nothing in it but what the anonymizer
// writes, in the rows and in the bytes no row uses. It came from Seabass
// 0.6, which left real names in it; tools/clean-library-fixtures.py took
// them out (#563, #598).
#include <cassert>

#if !defined(_WIN32)
#include <unistd.h>
#endif
#include <cstdint>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

#include "infrastructure/anonymization_placeholder.hpp"
#include "infrastructure/anonymization_byte_sweep.hpp"
#include "infrastructure/anonymization_export_layout.hpp"
#include "infrastructure/anonymization_verifier.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/generated/rekordbox_pdb.h"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/little_endian.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"

// Last: it defines SQLITE_OK and its like, which sqlcipher_dyn.hpp declares.
#include <sqlite3.h>

#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;

namespace
{

// Whether a name in a test library is one that nobody called anything: what
// the anonymizer and the tools that made the libraries write, whole or cut to
// the room it had, or a name made up for a test, by how it begins. A test
// library with other made-up names adds them here.
bool isMadeUpName(const std::string &name)
{
    static const std::regex numbered(
        "(Artist|Album|Genre|Label|Playlist|Track|File|Tag) [0-9]+x*|(Al|Ar|Ge|Pl|Tr|Fi|Ta|Ca|A|G|T)[0-9]+x*"
        "|[0-9a-f]{1,6}( (T(r(a(ck?)?)?)?|C(o(m(m(e(nt?)?)?)?)?)?|Album|Genre|Label)?)?0*|0[0-9]+|x+|[PQF][0-9]{1,2}A?");
    static const char *const cut[] = {"Artist ", "Album ", "Genre ", "Label ", "Playlist ", "Tag "};
    static const char *const madeUp[] = {
        "beats-", "Seabass ", "CUE Analysis Playlist", "probe50", "UnknownArtist", "UnknownAlbum", "Duplicate Song", "folderA",
        "folderB", "Test Artist", "Test Label ", "Test Ambient", "Test Electro", "Test House", "Test Techno", "Tone ",
        "New Composer", "New Original", "New Remixer", "Nouvel ", "T\xC3\xABst \xC3\x9Cn\xC3\xAF" "code ", "set-", "T73"};
    return std::regex_match(name, numbered)
        || std::any_of(std::begin(cut), std::end(cut), [&](const std::string &word) { return word.rfind(name, 0) == 0; })
        || std::any_of(std::begin(madeUp), std::end(madeUp), [&](const std::string &start) { return name.rfind(start, 0) == 0; });
}

// The same for a text of a library: a name, a file's name or a whole path.
bool isMadeUp(std::string text)
{
    static const std::regex end("\\.([A-Za-z0-9]{2,4}|missing)$");
    text.erase(text.find_last_not_of(' ') + 1);
    std::stringstream parts(text);
    // From the stick's root, or from the Engine library's folder.
    const bool isPath = text.find("Contents/") != std::string::npos || text.rfind("../", 0) == 0;
    std::string part;
    while (std::getline(parts, part, isPath ? '/' : '\0')) {
        part = std::regex_replace(part, end, "");
        if (!part.empty() && !(isPath && (part == ".." || part == "Contents")) && !isMadeUpName(part)) {
            return false;
        }
    }
    return true;
}

// Every name, title, comment and path that a present row of the file has.
std::vector<std::string> textsOfExportPdb(const fs::path &file)
{
    namespace rb = infrastructure::rekordbox;
    using Pdb = rekordbox_pdb_t;
    std::vector<std::string> texts;
    std::ifstream in(file, std::ios::binary);
    kaitai::kstream ks(&in);
    Pdb pdb(false, &ks);
    for (const auto &table : *pdb.tables()) {
        rb::forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    if (!row->present()) {
                        continue;
                    }
                    auto *body = row->body();
                    if (auto *track = dynamic_cast<Pdb::track_row_t *>(body)) {
                        for (auto *text : {track->title(), track->filename(), track->file_path(), track->comment(),
                                           track->isrc(), track->texter(), track->mix_name()}) {
                            texts.push_back(rb::sqlText(text));
                        }
                    } else if (auto *artist = dynamic_cast<Pdb::artist_row_t *>(body)) {
                        texts.push_back(rb::sqlText(artist->name()));
                    } else if (auto *album = dynamic_cast<Pdb::album_row_t *>(body)) {
                        texts.push_back(rb::sqlText(album->name()));
                    } else if (auto *genre = dynamic_cast<Pdb::genre_row_t *>(body)) {
                        texts.push_back(rb::sqlText(genre->name()));
                    } else if (auto *label = dynamic_cast<Pdb::label_row_t *>(body)) {
                        texts.push_back(rb::sqlText(label->name()));
                    } else if (auto *playlist = dynamic_cast<Pdb::playlist_tree_row_t *>(body)) {
                        texts.push_back(rb::sqlText(playlist->name()));
                    }
                }
            }
        });
    }
    return texts;
}

// The names of the My Tags in an exportExt.pdb.
std::vector<std::string> textsOfExportExt(const fs::path &file)
{
    namespace rb = infrastructure::rekordbox;
    using Pdb = rekordbox_pdb_t;
    std::vector<std::string> texts;
    std::ifstream in(file, std::ios::binary);
    kaitai::kstream ks(&in);
    Pdb pdb(true, &ks);
    for (const auto &table : *pdb.tables()) {
        if (table->type_ext() != Pdb::PAGE_TYPE_EXT_TAGS) {
            continue;
        }
        rb::forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    if (auto *tag = row->present() ? dynamic_cast<Pdb::tag_row_t *>(row->body_ext()) : nullptr) {
                        texts.push_back(rb::sqlText(tag->name()));
                    }
                }
            }
        });
    }
    return texts;
}

// The same of an exportLibrary.db, `file` being a copy: SQLite writes beside
// a database it reads.
std::vector<std::string> textsOfOneLibrary(const fs::path &file)
{
    namespace onelibrary = infrastructure::onelibrary;
    onelibrary::SqlCipherLibrary lib;
    onelibrary::SqlCipherDb db(lib, pathToUtf8(file), /*readOnly=*/false);
    db.exec("PRAGMA key = '" + onelibrary::deriveOneLibraryKey() + "';");
    std::vector<std::string> texts;
    for (const char *column : {"title FROM content", "fileName FROM content", "path FROM content", "djComment FROM content",
                               "isrc FROM content", "name FROM artist", "name FROM album", "name FROM genre", "name FROM label",
                               "name FROM playlist", "name FROM myTag"}) {
        onelibrary::SqlCipherStatement rows(db, std::string("SELECT ") + column);
        while (rows.step()) {
            texts.push_back(rows.columnIsNull(0) ? std::string() : rows.columnText(0));
        }
    }
    return texts;
}

// And of an m.db, a copy as well.
std::vector<std::string> textsOfEngine(const fs::path &file)
{
    sqlite3 *db = nullptr;
    assert(sqlite3_open(pathToUtf8(file).c_str(), &db) == SQLITE_OK);
    std::vector<std::string> texts;
    for (const char *column : {"title FROM Track", "artist FROM Track", "album FROM Track", "genre FROM Track", "comment FROM Track",
                               "label FROM Track", "composer FROM Track", "remixer FROM Track", "filename FROM Track",
                               "path FROM Track", "title FROM Playlist"}) {
        sqlite3_stmt *rows = nullptr;
        assert(sqlite3_prepare_v2(db, (std::string("SELECT ") + column).c_str(), -1, &rows, nullptr) == SQLITE_OK);
        while (sqlite3_step(rows) == SQLITE_ROW) {
            const auto *text = reinterpret_cast<const char *>(sqlite3_column_text(rows, 0));
            texts.emplace_back(text ? text : "");
        }
        sqlite3_finalize(rows);
    }
    sqlite3_close(db);
    return texts;
}

// How many texts of a library say something, and how many of those look like
// a real library's. Nothing for a file that is no library.
struct TextCount
{
    std::ptrdiff_t said = 0;
    std::ptrdiff_t real = 0;
};
std::optional<TextCount> countTexts(const fs::path &file)
{
    const std::string name = pathToUtf8(file.filename());
    std::vector<std::string> texts;
    if (file.extension() == ".pdb") {
        texts = name.rfind("exportExt", 0) == 0 ? textsOfExportExt(file) : textsOfExportPdb(file);
    } else if (name == "m.db" || (name.rfind("m-", 0) == 0 && file.extension() == ".db")) {
        texts = textsOfEngine(file);
    } else if (name == "exportLibrary.db") {
        texts = textsOfOneLibrary(file);
    } else {
        return std::nullopt;
    }
    TextCount count;
    count.said = std::count_if(texts.begin(), texts.end(), [](const std::string &text) { return !text.empty(); });
    count.real = std::count_if(texts.begin(), texts.end(), [](const std::string &text) { return !isMadeUp(text); });
    return count;
}

bool mentions(const std::vector<std::string> &problems, const std::string &needle)
{
    for (const auto &p : problems) {
        if (p.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

// Whether a problem about a track's field says what is in the field.
bool fieldRepeats(const std::vector<std::string> &problems, const std::string &name)
{
    return std::any_of(problems.begin(), problems.end(), [&](const std::string &p) {
        return p.find("still has a real") != std::string::npos && p.find(name) != std::string::npos;
    });
}

void dump(const char *what, const infrastructure::AnonymizationVerification &v)
{
    std::cerr << what << ": " << v.problems.size() << " problem(s)\n";
    for (const auto &p : v.problems) {
        std::cerr << "    " << p << "\n";
    }
}

}  // namespace

int main(int argc, char **argv)
{
    // argv is what the C runtime hands over: the ANSI code page on
    // Windows, so fs::path(char*) is the right decoding of it there, and
    // pathFromUtf8 would be the wrong one. Not a std::string path.
    const fs::path fixture = argc > 1 ? fs::path(argv[1]) : fs::path("tests/fixtures/anonymized_library");
    if (!fs::is_directory(fixture)) {
        std::cerr << "fixture not found at " << fixture << ": run from the repository root\n";
        return 1;
    }

    const fs::path root = seabass::testing::scratchRoot() / "seabass_anonymization_verifier_test";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    const fs::path copy = root / "export";
    fs::copy(fixture, copy, fs::copy_options::recursive, ec);
    assert(!ec);

    const fs::path pdb = copy / "rekordbox" / "rekordbox" / "export.pdb";
    const fs::path pristinePdb = root / "export.pdb.pristine";
    fs::copy_file(pdb, pristinePdb, fs::copy_options::overwrite_existing, ec);
    assert(!ec);
    auto restorePdb = [&] {
        std::error_code e;
        fs::copy_file(pristinePdb, pdb, fs::copy_options::overwrite_existing, e);
        assert(!e);
    };

    // The clean copy must pass, or every "it refused" below proves
    // nothing -- a verifier that refuses everything would satisfy them all.
    {
        auto v = infrastructure::verifyAnonymizedExport(pathToUtf8(copy));
        if (!v.ok) {
            dump("the committed fixture", v);
        }
        assert(v.ok && v.problems.empty());
        assert(v.rekordboxTracksSampled > 0 && v.engineTracksSampled > 0 && v.oneLibraryTracksSampled > 0);
        assert(v.filesSwept > 0);
        std::cout << "case 1 (the fixture passes) OK\n";
    }

    // MANIFEST.txt is prose, but it has no reason to hold a path: those
    // carry the user's name and the stick's. What the submitter typed as
    // hardware and notes is theirs to say and is left alone.
    {
        const fs::path manifest = copy / "MANIFEST.txt";
        std::ifstream in(manifest, std::ios::binary);
        const std::string pristine((std::istreambuf_iterator<char>(in)), {});
        in.close();
        const auto problemsWith = [&](const std::string &text) {
            {
                std::ofstream out(manifest, std::ios::binary | std::ios::trunc);
                out << text;
            }
            int found = 0;
            for (const std::string &problem : infrastructure::verifyAnonymizedExport(pathToUtf8(copy)).problems) {
                if (problem.find("MANIFEST.txt") != std::string::npos) {
                    ++found;
                    assert(problem.find("jane") == std::string::npos && "the report does not repeat the path");
                }
            }
            return found;
        };
        const std::string head = "Seabass anonymized library export\n\nHardware (as entered by the submitter): ";
        for (const std::string &path : {"/media/jane/STICK/PIONEER", "C:\\Users\\jane\\STICK", "C:/Users/jane", "\\\\nas\\jane"}) {
            assert(problemsWith(head + "x\nNotes (as entered by the submitter): y\n\nrekordbox:\nFAILED: no library found at " + path + "\n") == 1);
            assert(problemsWith(head + "x\nNotes (as entered by the submitter): y\n\nEngine:\nFAILED: could not read \"" + path + "\": gone\n") == 1);
        }
        assert(problemsWith(head + "on /dev/sdb\nNotes (as entered by the submitter): mounted at /media/x\nand C:\\x\n\nrekordbox:\nTracks anonymized: 1\n") == 0);
        {
            std::ofstream out(manifest, std::ios::binary | std::ios::trunc);
            out << pristine;
        }
        if (pristine.empty()) {
            fs::remove(manifest, ec);
        }
        std::cout << "a path in MANIFEST.txt is a problem, the submitter's own words are not OK\n";
    }

    // Layout: anything the manifest does not account for is a leak,
    // because it was never anonymized by anything.
    {
        const fs::path stray = copy / "my-real-library.txt";
        std::ofstream(stray) << "real content";
        auto v = infrastructure::verifyAnonymizedExport(pathToUtf8(copy));
        assert(!v.problems.empty());
        assert(mentions(v.problems, "unexpected file at the top level of the export: (name left out).txt"));
        assert(!mentions(v.problems, "my-real-library") && "a file can have a song's name");
        fs::remove(stray);
        std::cout << "case 2 (an unexpected file at the top level is refused) OK\n";
    }

    // exportExt.pdb is on the allowlist now that its My Tag names can be
    // scrubbed (issue #1), so the NAME no longer refuses it -- and a
    // check that stopped at the name would let an unscrubbed one through
    // on the strength of being called the right thing. What refuses it is
    // its contents. Planted with real tag text in it, exactly as it
    // would arrive if the scrub had been skipped.
    {
        const fs::path stray = copy / "rekordbox" / "rekordbox" / "exportExt.pdb";
        std::ofstream(stray) << "Deep House\nPeak Time\nSecond Floor\nBuild up";
        auto v = infrastructure::verifyAnonymizedExport(pathToUtf8(copy));
        assert(!v.problems.empty());
        // Refused for its CONTENTS, not merely for existing: one single
        // problem has to name both the file and the leak.
        assert(std::any_of(v.problems.begin(), v.problems.end(), [](const std::string &p) {
            return p.find("exportExt.pdb") != std::string::npos
                && p.find("readable text") != std::string::npos;
        }));
        fs::remove(stray);
        std::cout << "case 3 (an unscrubbed exportExt.pdb is refused for its contents) OK\n";
    }

    // Where nobody expects one: its folder and its ending, not its name, in
    // every check that comes across it.
    {
        const fs::path folder = copy / "rekordbox" / "Mr. Wintertour";
        fs::create_directories(folder);
        std::ofstream(folder / "Winter Monday Song.mp3", std::ios::binary) << "x Winter Monday Song x";
        const auto v = infrastructure::verifyAnonymizedExport(pathToUtf8(copy));
        assert(mentions(v.problems, "unexpected entry in the rekordbox tree: rekordbox/(name left out)"));
        assert(mentions(v.problems, "rekordbox/(name left out)/(name left out).mp3 still has readable text in its raw bytes"));
        assert(mentions(v.problems, "Places: 1, the first at byte 2."));
        assert(!mentions(v.problems, "Winter") && !mentions(v.warnings, "Winter"));
        fs::remove_all(folder);

        using infrastructure::pathInReport;
        for (const char *known : {"rekordbox/USBANLZ/P05D/000117F3/ANLZ0000.2EX", "engine/Database2/hm.db",
                                  "engine/Database2/OverviewData/00000000-0000-4000-8000-000000000001/12.rgb",
                                  "rekordbox/rekordbox/exportLibrary.db-wal", "rekordbox/DJMMYSETTING.DAT"}) {
            assert(pathInReport(known) == known);
        }
        assert(pathInReport("USBANLZ\\Winter.DAT") == "USBANLZ/(name left out).DAT");
        // Behind the dot too, unless it is an ending that is known (#613).
        for (const char *name : {"Mr.Mara", "Winter.Zoe", "a.DJ", "Winter.mp3x"}) {
            if (pathInReport(name) != "(name left out)") {
                std::cerr << "a report shows " << pathInReport(name) << "\n";
            }
            assert(pathInReport(name) == "(name left out)");
        }
        assert(pathInReport("Winter.MP3") == "(name left out).MP3" && pathInReport("Winter.jpg") == "(name left out).jpg");
        assert(pathInReport("Mr.Win", true) == "(name left out)" && pathInReport("Winter") == "(name left out)");
        std::cout << "case 3a (an unexpected file is reported by its folder and its ending) OK\n";
    }

    // The outer level, which the case above used to cover and stopped
    // covering when exportExt.pdb moved onto the allowlist: anything
    // directly inside the rekordbox tree that is not a known directory
    // or a player settings file is refused by NAME, because nothing
    // anonymizes a file nothing knows about. Kept with a file that was
    // never on any allowlist, so it cannot be un-covered the same way
    // twice.
    {
        const fs::path stray = copy / "rekordbox" / "playlists3.sync";
        std::ofstream(stray) << "playlist names rekordbox keeps in sync state";
        auto v = infrastructure::verifyAnonymizedExport(pathToUtf8(copy));
        assert(!v.problems.empty());
        assert(mentions(v.problems, "unexpected entry in the rekordbox tree"));
        assert(mentions(v.problems, "playlists3.sync"));
        fs::remove(stray);
        std::cout << "case 3b (an unexpected entry in the rekordbox tree is refused by name) OK\n";
    }

    // The other half of the same rule: a SCRUBBED one is accepted. Without
    // this, tightening the check back to a bare name refusal would leave
    // case 3 green and silently undo the issue -- no fixture would carry
    // My Tags again.
    {
        // Beside the fixture library this test was pointed at, so it
        // follows argv[1] rather than guessing at a build layout.
        const fs::path scrubbed = fixture.parent_path() / "exportExt.pdb";
        assert(fs::is_regular_file(scrubbed) && "the anonymized exportExt.pdb fixture is missing");
        const fs::path kept = copy / "rekordbox" / "rekordbox" / "exportExt.pdb";
        fs::copy_file(scrubbed, kept, fs::copy_options::overwrite_existing);
        auto v = infrastructure::verifyAnonymizedExport(pathToUtf8(copy));
        assert(!mentions(v.problems, "exportExt.pdb"));
        std::cout << "case 3c (a scrubbed exportExt.pdb is kept) OK\n";

        // With the number of the rekordbox database it came from left in
        // (#563): the same in every export of that library.
        std::string bytes;
        {
            std::ifstream in(kept, std::ios::binary);
            bytes.assign((std::istreambuf_iterator<char>(in)), {});
        }
        int unknown = 0;
        const auto places = infrastructure::rekordbox::tagDatabaseNumberPlaces(bytes, &unknown);
        assert(places.size() == 1 && unknown == 0);
        infrastructure::rekordbox::writeU32LE(bytes, places.front(), 0x71963C5A);
        {
            std::ofstream out(kept, std::ios::binary | std::ios::trunc);
            out << bytes;
        }
        v = infrastructure::verifyAnonymizedExport(pathToUtf8(copy));
        assert(std::count(v.problems.begin(), v.problems.end(),
                          "rekordbox/rekordbox/exportExt.pdb still holds the number of the rekordbox database it came from")
               == 1);
        fs::remove(kept);
        std::cout << "case 3d (one with its rekordbox database's number is refused) OK\n";
    }

    // The same rule one level deeper, and the one that matters most of
    // the three. hm.db is Engine's play history: real titles, artists,
    // albums and paths, plus which set each track was played in, and
    // nothing in this project anonymizes it. The anonymizer removes it,
    // and #35 is about that removal being able to fail silently. It no
    // longer can -- but the check that catches a removal which failed
    // anyway had never been seen to fire, and the check inside
    // Database2 is newer than the two above.
    {
        const fs::path stray = copy / "engine" / "Database2" / "hm.db";
        std::ofstream(stray) << "play history: every real title this DJ played, and when";
        auto v = infrastructure::verifyAnonymizedExport(pathToUtf8(copy));
        assert(!v.problems.empty());
        assert(mentions(v.problems, "hm.db"));
        fs::remove(stray);
        std::cout << "case 3d (a file with no anonymizer inside Database2 is refused) OK\n";
    }

    // A folder beside m.db and a file among the analysis files that nothing
    // cleans: refused, and not named, for somebody gave them their name.
    {
        const fs::path folder = copy / "engine" / "Database2" / "Wintertour";
        fs::create_directories(folder);
        auto v = infrastructure::verifyAnonymizedExport(pathToUtf8(copy));
        assert(mentions(v.problems, "engine/Database2 has a folder that nothing has cleaned"));
        assert(!mentions(v.problems, "Wintertour"));
        fs::remove_all(folder);
        const fs::path stray = copy / "rekordbox" / "USBANLZ" / "Winternotes";
        fs::create_directories(stray.parent_path());
        std::ofstream(stray) << "x";
        v = infrastructure::verifyAnonymizedExport(pathToUtf8(copy));
        assert(mentions(v.problems, "rekordbox/USBANLZ has a file or folder whose name is not one of rekordbox's"));
        assert(!mentions(v.problems, "Winternotes"));
        fs::remove(stray);
        std::cout << "case 3d2 (an unknown folder and a stray file are refused without their names) OK\n";
    }

    // One word where no name is expected (#598): the readers do not look
    // there, the byte sweep takes one word for no prose, and OneLibrary is
    // encrypted besides. The column is named, what is in it is not.
    {
        const fs::path engineDb = copy / "engine" / "Database2" / "m.db";
        const fs::path oneLibrary = copy / "rekordbox" / "rekordbox" / "exportLibrary.db";
        const auto checkedWith = [&](const fs::path &file, const std::function<void()> &plant) {
            const fs::path pristine = root / "database.pristine";
            fs::copy_file(file, pristine, fs::copy_options::overwrite_existing);
            plant();
            const auto v = infrastructure::verifyAnonymizedExport(pathToUtf8(copy));
            fs::copy_file(pristine, file, fs::copy_options::overwrite_existing);
            for (const char *side : {"-wal", "-shm"}) {
                std::error_code sideEc;
                fs::remove(pathFromUtf8(pathToUtf8(file) + side), sideEc);
            }
            assert(!mentions(v.problems, "Plantedword") && "the report does not repeat the name");
            return v;
        };
        const auto problemsWith = [&](const fs::path &file, const std::function<void()> &plant) {
            const auto v = checkedWith(file, plant);
            assert(!v.ok);
            return v.problems;
        };
        // How many rows have the word: a statement that changed none, a table
        // of the test library being empty, plants nothing.
        const auto plantedRows = [](const std::string &table, const std::string &column) {
            return "SELECT count(*) FROM " + table + " WHERE " + column + " = 'Plantedword'";
        };
        const auto inEngine = [&](const std::string &table, const std::string &column, const std::string &sql) {
            return problemsWith(engineDb, [&] {
                sqlite3 *handle = nullptr;
                assert(sqlite3_open(pathToUtf8(engineDb).c_str(), &handle) == SQLITE_OK);
                const int done = sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, nullptr);
                assert(done == SQLITE_OK);
                static_cast<void>(done);
                sqlite3_stmt *rows = nullptr;
                assert(sqlite3_prepare_v2(handle, plantedRows(table, column).c_str(), -1, &rows, nullptr) == SQLITE_OK);
                assert(sqlite3_step(rows) == SQLITE_ROW && sqlite3_column_int(rows, 0) > 0 && "the word is planted");
                sqlite3_finalize(rows);
                sqlite3_close(handle);
            });
        };
        const auto inOneLibrary = [&](const std::string &table, const std::string &column, const std::string &sql) {
            return problemsWith(oneLibrary, [&] {
                infrastructure::onelibrary::SqlCipherLibrary lib;
                infrastructure::onelibrary::SqlCipherDb db(lib, pathToUtf8(oneLibrary), /*readOnly=*/false);
                db.exec(infrastructure::onelibrary::oneLibraryKeyPragma(pathToUtf8(oneLibrary)));
                db.exec(sql);
                infrastructure::onelibrary::SqlCipherStatement rows(db, plantedRows(table, column));
                assert(rows.step() && rows.columnInt64(0) > 0 && "the word is planted");
            });
        };
        assert(mentions(inEngine("Track", "composer",
                                 "UPDATE Track SET composer = 'Plantedword' WHERE id = (SELECT max(id) FROM Track);"),
                        "Track.composer"));
        // A name behind the last dot of a file's name, in each column with one
        // (#613). "a1b2c3.Plantedword" is no placeholder.
        assert(mentions(inEngine("Track", "substr(filename, 8)",
                                 "UPDATE Track SET filename = 'a1b2c3.Plantedword' WHERE id = (SELECT max(id) FROM Track);"),
                        "Track.filename"));
        assert(mentions(inEngine("Track", "substr(path, 20)",
                                 "UPDATE Track SET path = '../Contents/a1b2c3.Plantedword' "
                                 "WHERE id = (SELECT max(id) FROM Track);"),
                        "Track.path"));
        assert(mentions(inEngine("Track", "fileType || 'edword'",
                                 "UPDATE Track SET fileType = 'Plant' WHERE id = (SELECT max(id) FROM Track);"),
                        "Track.fileType"));
        assert(mentions(inEngine("AlbumArt", "substr(CAST(hash AS TEXT), 34)",
                                 "INSERT INTO AlbumArt (hash) VALUES (CAST('image://fileart//Contents/a1b2c3.Plantedword' AS BLOB));"),
                        "AlbumArt.hash"));
        assert(mentions(inOneLibrary("content", "substr(fileName, 8)",
                                     "UPDATE content SET fileName = 'a1b2c3.Plantedword' "
                                     "WHERE content_id = (SELECT max(content_id) FROM content)"),
                        "content.fileName"));
        assert(mentions(inOneLibrary("content", "substr(path, 18)",
                                     "UPDATE content SET path = '/Contents/a1b2c3.Plantedword' "
                                     "WHERE content_id = (SELECT max(content_id) FROM content)"),
                        "content.path"));
        assert(mentions(inEngine("Track", "album",
                                 "UPDATE Track SET album = 'Plantedword' WHERE id = (SELECT max(id) FROM Track);"),
                        "Track.album"));
        assert(mentions(inEngine("NewInEngine", "word",
                                 "CREATE TABLE NewInEngine (word BLOB); INSERT INTO NewInEngine VALUES ('Plantedword');"),
                        "NewInEngine.word"));
        assert(mentions(inOneLibrary("artist", "nameForSearch",
                                     "UPDATE artist SET nameForSearch = 'Plantedword' "
                                     "WHERE artist_id = (SELECT max(artist_id) FROM artist)"),
                        "artist.nameForSearch"));
        assert(mentions(inOneLibrary("property", "deviceName", "UPDATE property SET deviceName = 'Plantedword'"),
                        "property.deviceName"));
        assert(mentions(inOneLibrary("genre", "newWord",
                                     "ALTER TABLE genre ADD COLUMN newWord varchar DEFAULT 'Plantedword'"),
                        "genre.newWord"));
        const auto unread = problemsWith(oneLibrary, [&] {
            std::ofstream(oneLibrary, std::ios::binary | std::ios::trunc) << std::string(8192, '\x01');
        });
        assert(mentions(unread, "exportLibrary.db could not be looked through"));
        assert(!mentions(unread, pathToUtf8(root)) && "nor the folder it is in");
        // A key and a colour in export.pdb the same way.
        const auto inExportPdb = [&](const std::string &usual, const std::string &own, bool inTrackRow = false) {
            return checkedWith(pdb, [&] {
                std::string bytes;
                {
                    std::ifstream in(pdb, std::ios::binary);
                    bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
                }
                // Texts of removed rows are in the file too, so look from
                // the first row that counts.
                const std::size_t from =
                    inTrackRow ? infrastructure::rekordbox::trackTexts(bytes).front().rowAt : 0;
                const std::size_t at = bytes.find(usual, from);
                assert(at != std::string::npos && usual.size() == own.size());
                bytes.replace(at, own.size(), own);
                std::ofstream(pdb, std::ios::binary | std::ios::trunc) << bytes;
            });
        };
        const auto inTrackRow = [&](const std::string &usual, const std::string &own) {
            return inExportPdb(usual, own, true);
        };
        assert(mentions(inExportPdb("\x09" "Abm", "\x09" "Zed").problems, "key.name"));
        assert(mentions(inExportPdb("/PIONEER/Artwork/00001/a1.jpg", "/PIONEER/Artwork/Coverwordjpg").problems, "artwork.path"));
        assert(mentions(inTrackRow("/PIONEER/USBANLZ/", "/PIONEER/Velding/").problems, "track.analyze_path"));
        assert(mentions(inTrackRow("/Contents/", "/Veldings/").problems, "track.file_path"));
        assert(mentions(inTrackRow("\x17" "20", "\x17" "Zo").problems, "track.text"));
        assert(mentions(inExportPdb("\x0f" "Orange", "\x0f" "Sunset").problems, "color.name"));
        // What the anonymizer cuts a colour to: nothing else is wrong with this
        // export, so it passes whole.
        assert(inExportPdb("\x0f" "Orange", "\x0f" "Colour").ok && "as the anonymizer cuts it");
        // And one name in each list that is all placeholders, whether a track
        // is in it or not.
        using infrastructure::rekordbox::PdbRowWriter;
        struct List
        {
            PdbRowWriter::NameTable table;
            const char *word;
            const char *field;
        };
        for (const List &list : {List{PdbRowWriter::NameTable::Artists, "Artist ", "artist.name"},
                                 List{PdbRowWriter::NameTable::Albums, "Album ", "album.name"},
                                 List{PdbRowWriter::NameTable::Genres, "Genre ", "genre.name"},
                                 List{PdbRowWriter::NameTable::Labels, "Label ", "label.name"},
                                 List{PdbRowWriter::NameTable::Playlists, "Playlist ", "playlist.name"}}) {
            const auto withFirst = [&](const std::string &first) {
                return problemsWith(pdb, [&] {
                    // Something else that is refused, so there is a report either way.
                    std::ofstream(copy / "stray.txt") << "x";
                    PdbRowWriter writer(pathToUtf8(pdb));
                    int leftAlone = 0;
                    const int renamed = writer.overwriteAllNames(
                        list.table,
                        [&](std::size_t i) { return i == 0 ? first : list.word + std::to_string(1000 + i); }, &leftAlone);
                    assert(renamed > 0 && leftAlone == 0);
                    static_cast<void>(renamed);
                    assert(writer.commit());
                });
            };
            const auto planted = withFirst("Zoe");
            assert(mentions(planted, list.field));
            assert(!mentions(planted, "Zoe"));
            assert(!mentions(withFirst(list.word + std::string("012")), list.field) && "what the anonymizer writes");
            assert(!mentions(withFirst(""), list.field) && "no name");
        }
        fs::remove(copy / "stray.txt");
        // A My Tag file nobody can read says nothing about what is in it.
        const fs::path tags = copy / "rekordbox" / "rekordbox" / "exportExt.pdb";
        std::ofstream(tags, std::ios::binary | std::ios::trunc) << std::string(64, '\x01');
        const auto noTags = infrastructure::verifyAnonymizedExport(pathToUtf8(copy));
        assert(!noTags.ok);
        assert(mentions(noTags.problems, "rekordbox/rekordbox/exportExt.pdb could not be looked through"));
        assert(!mentions(noTags.problems, pathToUtf8(root)) && !mentions(noTags.warnings, pathToUtf8(root)));
        fs::remove(tags);
        std::cout << "case 3i (a text in a column that may hold none is refused, the column named) OK\n";
    }

    // Content: a real title and a real filename on a track the verifier
    // samples. Written through the app's own writer so the row is a real
    // row, not a hand-built one.
    {
        infrastructure::rekordbox::KaitaiRekordboxReader reader(pathToUtf8(copy / "rekordbox"));
        const auto tracks = reader.readAll();
        assert(!tracks.empty());
        const std::uint32_t id = static_cast<std::uint32_t>(std::stoul(tracks.front().sourceId));

        infrastructure::rekordbox::PdbRowWriter writer(pathToUtf8(pdb));
        infrastructure::rekordbox::PdbRowWriter::TrackTextOverride text;
        text.title = "Blue Monday";
        assert(writer.overwriteTrackText(id, text));
        assert(writer.commit());

        auto v = infrastructure::verifyAnonymizedExport(pathToUtf8(copy));
        if (v.problems.empty()) {
            dump("planted title", v);
        }
        assert(mentions(v.problems, "still has a real title"));
        assert(!fieldRepeats(v.problems, "Blue Monday"));
        restorePdb();
        std::cout << "case 4 (a real title on a sampled track is refused) OK\n";
    }

    {
        infrastructure::rekordbox::KaitaiRekordboxReader reader(pathToUtf8(copy / "rekordbox"));
        const auto tracks = reader.readAll();
        const std::uint32_t id = static_cast<std::uint32_t>(std::stoul(tracks.front().sourceId));

        infrastructure::rekordbox::PdbRowWriter writer(pathToUtf8(pdb));
        infrastructure::rekordbox::PdbRowWriter::TrackTextOverride text;
        text.filename = "realsong.mp3";
        assert(writer.overwriteTrackText(id, text));
        assert(writer.commit());

        auto v = infrastructure::verifyAnonymizedExport(pathToUtf8(copy));
        assert(mentions(v.problems, "still has a real filename") || mentions(v.problems, "still has a real file path"));
        assert(!fieldRepeats(v.problems, "realsong"));
        restorePdb();
        std::cout << "case 5 (a real filename on a sampled track is refused) OK\n";
    }

    // The case that matters most: the same leak, on the LAST track.
    //
    // The verifier used to check 200 tracks per catalog by default, which
    // on this 1161-track fixture left 83% of the rows unexamined -- a
    // real title planted at the end passed the gate reporting zero
    // problems. Both halves are asserted here: the default now catches
    // it, and a deliberately small sample still misses it, which is the
    // evidence for why the default changed.
    {
        infrastructure::rekordbox::KaitaiRekordboxReader reader(pathToUtf8(copy / "rekordbox"));
        const auto tracks = reader.readAll();
        assert(tracks.size() > 400);
        const std::uint32_t lateId =
            static_cast<std::uint32_t>(std::stoul(tracks[tracks.size() - 1].sourceId));

        infrastructure::rekordbox::PdbRowWriter writer(pathToUtf8(pdb));
        infrastructure::rekordbox::PdbRowWriter::TrackTextOverride text;
        text.title = "Blue Monday";
        assert(writer.overwriteTrackText(lateId, text));
        assert(writer.commit());

        auto byDefault = infrastructure::verifyAnonymizedExport(pathToUtf8(copy));
        if (!mentions(byDefault.problems, "still has a real title")) {
            dump("leak on the last track, default settings", byDefault);
        }
        assert(mentions(byDefault.problems, "still has a real title"));

        auto sampled200 = infrastructure::verifyAnonymizedExport(pathToUtf8(copy), 200);
        assert(!mentions(sampled200.problems, "still has a real title"));

        std::cout << "case 6 (a leak on the last track is caught by default, and missed at sample=200) OK\n";
        restorePdb();
    }

    // Every track really is examined, not merely more of them.
    {
        infrastructure::rekordbox::KaitaiRekordboxReader reader(pathToUtf8(copy / "rekordbox"));
        const auto tracks = reader.readAll();
        auto v = infrastructure::verifyAnonymizedExport(pathToUtf8(copy));
        assert(v.problems.empty());
        assert(v.rekordboxTracksSampled == static_cast<int>(tracks.size()));
        std::cout << "case 7 (the default sweeps every track in the catalog: "
                  << v.rekordboxTracksSampled << ") OK\n";
    }

    // The reason the byte sweep exists: a leak in a file no reader parses
    // and in bytes no row points at. The waveform blobs are the purest
    // case -- nothing in this project reads their contents, so before the
    // sweep there was no check in the codebase that could have seen this.
    {
        fs::path blob;
        for (const auto &entry : fs::recursive_directory_iterator(copy / "engine", ec)) {
            if (entry.is_regular_file(ec) && entry.path().extension() == ".rgb") {
                blob = entry.path();
                break;
            }
        }
        assert(!blob.empty());
        const fs::path pristineBlob = root / "blob.pristine";
        fs::copy_file(blob, pristineBlob, fs::copy_options::overwrite_existing, ec);
        assert(!ec);

        {
            std::fstream out(blob, std::ios::binary | std::ios::in | std::ios::out);
            assert(out);
            const std::string planted = "Blue Monday by New Order";
            out.seekp(0);
            out.write(planted.data(), static_cast<std::streamsize>(planted.size()));
        }

        auto v = infrastructure::verifyAnonymizedExport(pathToUtf8(copy));
        const auto &rest = v.problems;
        if (rest.empty()) {
            dump("planted text in a waveform blob", v);
        }
        assert(!rest.empty());
        assert(mentions(rest, pathToUtf8(blob.filename())));
        assert(mentions(rest, "Places: 1, the first at byte 0."));
        assert(!mentions(rest, "Blue Monday") && !mentions(rest, "New Order") && "the report does not repeat it");
        // And nothing that reads rows noticed, which is the whole point.
        assert(!mentions(rest, "still has a real title"));

        fs::copy_file(pristineBlob, blob, fs::copy_options::overwrite_existing, ec);
        assert(!ec);
        std::cout << "case 8 (text planted where no reader looks is caught by the byte sweep) OK\n";
    }

    // The byte sweep reads a SQLite file's own schema to know which words
    // are the database's rather than the user's, and it opens that file
    // through a URI. The output folder is the user's choice, and '#' or '%'
    // in it used to break the URI: the open failed without a sound, the
    // schema vocabulary came back empty, and schema text (the Engine
    // triggers' own messages) was reported as a leak. Same database, two
    // folders: the answer must not depend on the folder's name. ('?' is
    // not allowed in a Windows path, so it is not in the name.)
    {
        const fs::path db = copy / "engine" / "Database2" / "m.db";
        assert(fs::is_regular_file(db));
        const fs::path plainDir = root / "sweep-plain";
        const fs::path hostileDir = root / "Music #2 100%";
        fs::create_directories(plainDir, ec);
        fs::create_directories(hostileDir, ec);
        fs::copy_file(db, plainDir / "m.db", fs::copy_options::overwrite_existing, ec);
        assert(!ec);
        fs::copy_file(db, hostileDir / "m.db", fs::copy_options::overwrite_existing, ec);
        assert(!ec);

        const auto plain = infrastructure::readableTextInRawBytes(plainDir / "m.db");
        const auto hostile = infrastructure::readableTextInRawBytes(hostileDir / "m.db");
        assert(plain && hostile && "both copies must be readable, or this compares two failures");
        if (plain != hostile) {
            std::cerr << "sweep of the same m.db differs by folder name: " << plain->size() << " vs "
                      << hostile->size() << " unaccounted fragments\n";
        }
        assert(plain == hostile);
        std::cout << "case 9 (the byte sweep reads a database's schema whatever its folder is called) OK\n";
    }

    // What this check does when it cannot look. Every walk in here used
    // to hand an error_code to a std::filesystem iterator and never read
    // it, and an iterator that cannot open a directory returns end(): a
    // tree nothing could read was indistinguishable from a tree with
    // nothing in it, and the verdict is "no problems found".
    int skipped = 0;
#if !defined(_WIN32)
    if (::geteuid() != 0) {
        // A folder in the export that cannot be read.
        {
            const fs::path anlz = copy / "rekordbox" / "USBANLZ";
            assert(fs::is_directory(anlz));
            fs::permissions(anlz, fs::perms::none, fs::perm_options::replace);
            auto v = infrastructure::verifyAnonymizedExport(pathToUtf8(copy));
            fs::permissions(anlz, fs::perms::owner_all, fs::perm_options::replace);

            const auto &rest = v.problems;
            if (rest.empty()) {
                dump("a folder that could not be read", v);
            }
            assert(!rest.empty() && "a tree that could not be read is not a tree that is clean");
            assert(mentions(rest, "could not read") || mentions(rest, "stopped reading"));
            std::cout << "case 10 (a folder the check cannot read is refused, not counted as clean) OK\n";
        }

        // A file in the export that cannot be read: the sweep returned an
        // empty list for it, which is what a clean file returns.
        {
            const fs::path pdbFile = copy / "rekordbox" / "rekordbox" / "export.pdb";
            fs::permissions(pdbFile, fs::perms::none, fs::perm_options::replace);
            auto v = infrastructure::verifyAnonymizedExport(pathToUtf8(copy));
            fs::permissions(pdbFile, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace);

            assert(mentions(v.problems, "never swept")
                   && "a file nothing could read is not a file that was found clean");
            std::cout << "case 11 (a file the sweep cannot read is refused) OK\n";
        }
    } else {
        // Not "skipped": these two are the cases that prove the walks
        // report what they could not read, and a run that cannot make
        // them run has not checked that. Failing is what this project
        // does with a check that did not fully run, and the fix is in
        // the operator's hands: do not run the suite as root.
        std::cerr << "FAIL: cases 10 and 11 need permissions to bind, and this run is root. Run the suite as an "
                     "ordinary user.\n";
        fs::remove_all(root, ec);  // /tmp here is RAM, and these trees are not small
        return 1;
    }
#else
    // Windows has no chmod 000, so the two cases cannot be built there
    // at all. Counted and named rather than silently absent, so the lane
    // that runs this says what it did not check.
    skipped += 2;
    std::cerr << "SKIPPED cases 10 and 11 (a folder and a file that cannot be read): POSIX permissions only, so "
                 "the Linux lane is where they run.\n";
#endif

    // And the floor under all of it: an export with nothing in it swept
    // nothing, which is not the same as nothing being wrong.
    {
        const fs::path empty = root / "empty-export";
        // engine/ without Database2: the one shape that reaches the
        // walk's "not there at all" branch, since every other caller is
        // behind a "is this tree present" gate. An Engine export that
        // failed partway leaves exactly this.
        fs::create_directories(empty / "engine");
        auto v = infrastructure::verifyAnonymizedExport(pathToUtf8(empty));
        assert(!v.ok && "an export this never looked inside must not pass");
        assert(mentions(v.problems, "proved nothing"));
        // And only for that reason. A tree that is not there is not a
        // tree that could not be read: a rekordbox-only export has no
        // engine/Database2, and reporting its absence as a leak would
        // throw a good export away.
        assert(!mentions(v.problems, "could not read")
               && "a directory that does not exist is not a directory this failed to read");
        std::cout << "case 12 (an export with nothing swept is refused, and only for that) OK\n";
    }

    // A path whose bytes cannot be read comes back as "could not read",
    // not as a file that was read and found clean.
    //
    // What this case exercises, exactly: the fs::file_size() guard, which
    // fails first on a directory here. Nothing more. The two guards
    // behind it -- the length comparison for a short read, and the catch
    // for a read that throws -- were each seen to catch this same input
    // when the guards in front of them were deleted by hand, which is
    // evidence they work and not a test that can go red. They are for a
    // medium that fails mid-file, and nothing in this suite can arrange
    // one; said plainly so the next reader does not count them as
    // covered.
    {
        const auto swept = infrastructure::readableTextInRawBytes(copy / "rekordbox");
        assert(!swept && "a path whose bytes could not be read is not a clean file");
        std::cout << "case 13 (a path whose bytes cannot be read says so) OK\n";
    }

    // An analysis file with a text nobody can be sure to have found, or with one
    // that is not the anonymizer's, is refused (#613): put into the finished
    // export, past the anonymizer. The names are single words, which the byte
    // sweep lets through, so each refusal is the only one.
    {
        const auto be32 = [](std::uint32_t v) {
            std::string out;
            for (int shift = 24; shift >= 0; shift -= 8) {
                out.push_back(static_cast<char>((v >> shift) & 0xFF));
            }
            return out;
        };
        const auto wide = [](const std::string &text) {
            std::string out;
            for (const char c : text) {
                out.push_back('\0');
                out.push_back(c);
            }
            return out + std::string(2, '\0');
        };
        const auto section = [&](const std::string &tag, std::uint32_t lenHeader, const std::string &body) {
            return tag + be32(lenHeader) + be32(static_cast<std::uint32_t>(12 + body.size())) + body;
        };
        // `inHeader`: what a header that is too long runs over.
        const auto fileWith = [&](const std::string &sections, const std::string &inHeader = {}) {
            const auto header = static_cast<std::uint32_t>(28 + inHeader.size());
            return "PMAI" + be32(header) + be32(static_cast<std::uint32_t>(header + sections.size())) + std::string(16, '\0')
                + inHeader + sections;
        };
        const auto pathOf = [&](std::uint32_t lenPath, const std::string &path, const std::string &tag = "PPTH") {
            return section(tag, 16, be32(lenPath) + wide(path));
        };
        const std::string good = pathOf(42, "/Contents/a1b2c3.mp3");
        // One cue: entry length and comment length as given.
        const auto cue = [&](std::uint32_t lenEntry, std::uint32_t lenComment, const std::string &comment,
                             const std::string &tail = {}) {
            return section("PCO2", 20, be32(1) + std::string("\0\1\0\0", 4) + "PCP2" + be32(16) + be32(lenEntry)
                               + std::string(28, '\0') + be32(lenComment) + wide(comment) + tail);
        };
        const auto cueList = [&](const std::string &more) {
            return section("PCOB", 24, std::string("\0\0\0\0\0\0\0\1\0\0\0\0", 12) + std::string(56, '\0') + more);
        };
        const fs::path folder = copy / "rekordbox" / "USBANLZ" / "P0FF" / "0000FFFF";
        const fs::path planted = folder / "ANLZ0000.DAT";
        fs::create_directories(folder);
        const auto problemsWith = [&](const std::string &bytes) {
            {
                std::ofstream out(planted, std::ios::binary | std::ios::trunc);
                out << bytes;
            }
            const auto v = infrastructure::verifyAnonymizedExport(pathToUtf8(copy));
            for (const std::string &name : {"Velding", "Harbour", "Glasstides"}) {
                assert(!mentions(v.problems, name) && "the report does not repeat the name");
            }
            return v.problems;
        };
        const std::string path = "/Contents/Velding/Harbour/Glasstides.mp3";
        const auto exact = static_cast<std::uint32_t>(path.size() * 2 + 2);
        const std::string stray = std::string(4, '\0') + wide("HarbourGlasstidesXY");  // 4 and 40 bytes
        struct Planted
        {
            const char *what;
            std::string bytes;
            const char *problem;
        };
        const std::vector<Planted> refused{
            {"len_path 0xFFFFFFF0", fileWith(pathOf(0xFFFFFFF0u, path)), "path section do not add up"},
            {"len_path 32", fileWith(pathOf(32, path)), "path section do not add up"},
            {"len_path 0", fileWith(pathOf(0, path)), "path section do not add up"},
            {"another tag for the path", fileWith(good + pathOf(exact, path, "PPTX")), "unknown kind"},
            {"no path", fileWith(cueList({})), "exactly one path"},
            {"a waveform runs over the comments",
             fileWith(good + section("PWV3", 24, be32(1) + be32(4) + be32(0) + std::string(4, '\x10') + cue(66, 22, "Glasstides"))),
             "length of a waveform"},
            {"two paths", fileWith(good + good), "exactly one path"},
            {"the header runs over the path", fileWith(good, pathOf(exact, path)), "length of its header"},
            {"the older cue list runs over the comments", fileWith(good + cueList(cue(66, 22, "Glasstides"))),
             "length of its cue list"},
            {"a cue entry of length 0", fileWith(good + cue(0, 22, "Glasstides")), "cue comments do not add up"},
            {"a comment longer than its entry", fileWith(good + cue(66, 0xFFFFFFF0u, "Glasstides")), "cue comments do not add up"},
            {"a cue entry that ends in its comment", fileWith(good + cue(50, 22, "Glasstides")), "cue comments do not add up"},
            {"no length for the comment", fileWith(good + cue(66, 0, "Glasstides")), "cue comments do not add up"},
            {"the length ends in the comment", fileWith(good + cue(66, 4, "Glasstides")), "cue comments do not add up"},
            {"something behind a colour", fileWith(good + cue(100, 12, "Cue 1", stray)), "behind the colour"},
            {"a comment that is no placeholder", fileWith(good + cue(66, 22, "Glasstides")), "real cue comment"},
            {"one that only begins like it", fileWith(good + cue(74, 30, "Cue1Glasstides")), "real cue comment"},
            {"a file name with a name behind the dot", fileWith(pathOf(50, "/Contents/a1b2c3.Velding")),
             "real filename"},
        };
        int bad = 0;
        for (const Planted &one : refused) {
            const auto problems = problemsWith(one.bytes);
            if (problems.size() != 1 || !mentions(problems, one.problem) || !mentions(problems, "ANLZ0000.DAT")) {
                std::cerr << "not refused as it should be: " << one.what << ", " << problems.size() << " problems\n";
                ++bad;
            }
        }
        // Whole ones pass.
        for (const std::string &sections : {good, good + cueList({}), good + cue(56, 12, "Cue 1"),
                                            good + cue(100, 12, "Cue 1", std::string(44, '\0')), good + cue(46, 2, "")}) {
            const auto problems = problemsWith(fileWith(sections));
            if (!problems.empty()) {
                std::cerr << "a whole one is refused: " << problems.front() << "\n";
                ++bad;
            }
        }
        // Whole ones, under a name that rekordbox did not give.
        for (const char *name : {"Velding/ANLZ0000.DAT", "P0FF/0000FFFF/ANLZ0000 (Velding's conflicted copy).EXT",
                                 "P0FF/Velding/ANLZ0000.DAT", "Velding/", "P0FF/0000FFFF/ANLZ0000"}) {
            const std::string relative = name;
            const fs::path analysisRoot = copy / "rekordbox" / "USBANLZ";
            const fs::path file = analysisRoot / pathFromUtf8(relative);
            fs::create_directories(file.parent_path());
            if (relative.back() != '/') {
                std::ofstream(file, std::ios::binary) << fileWith(good);
            }
            const auto v = infrastructure::verifyAnonymizedExport(pathToUtf8(copy));
            if (!mentions(v.problems, "whose name is not one of rekordbox's")
                || mentions(v.problems, "Velding")) {
                std::cerr << "not refused as it should be: " << name << ", " << v.problems.size() << " problems\n";
                ++bad;
            }
            fs::remove(file);
            fs::remove_all(analysisRoot / "Velding");
            fs::remove_all(analysisRoot / "P0FF" / "Velding");
        }
        // The list of audio files names no folder either.
        for (const auto &[folder, wrong] : {std::pair{"d0/d1/", false}, std::pair{"d0/Velding/", true}}) {
            const fs::path listing = copy / "files.tsv";
            assert(!fs::exists(listing));
            std::ofstream(listing, std::ios::binary)
                << folder << infrastructure::anonymizationFilenamePlaceholder("Glasstides.mp3") << "\t5\n";
            const auto v = infrastructure::verifyAnonymizedExport(pathToUtf8(copy));
            fs::remove(listing);
            assert(mentions(v.problems, "files.tsv still names a real file or folder, in line 1") == wrong);
            assert(!mentions(v.problems, "Velding"));
        }
        assert(bad == 0);
        fs::remove_all(copy / "rekordbox" / "USBANLZ" / "P0FF");
        std::cout << "case 13b (an analysis file with a text that can't be told or isn't ours is refused) OK\n";
    }

    // The endings a placeholder may have, whole or cut to the room there was.
    {
        using infrastructure::looksLikeFilenamePlaceholder;
        for (const char *ours : {"a1b2c3.mp3", "a1b2c3.MP3", "a1b2c3.flac", "a1b2c3.fl", "a1b2c3.", "a1b2c3", "unknown.mp3"}) {
            assert(looksLikeFilenamePlaceholder(ours));
        }
        for (const char *other : {"a1b2c3.Velding", "a1b2c3.Mara", "a1b2c3.mp3x", "a1b2c3.mp3.mp3", "a1b2c3.x"}) {
            if (looksLikeFilenamePlaceholder(other)) {
                std::cerr << "taken for a placeholder: " << other << "\n";
            }
            assert(!looksLikeFilenamePlaceholder(other));
        }
        std::cout << "case 13c (only an audio file's ending makes a file's placeholder) OK\n";
    }

    // A rekordbox analysis file that keeps its waveforms (an export made
    // with keepWaveforms): a loud passage of amplitude bytes reads as
    // letters, and the sweep must not take it for a leak. The same bytes
    // in a section that is not a waveform are still swept, so the sweep
    // still reads the rest of the file.
    {
        const auto be32 = [](std::string &out, std::uint32_t v) {
            for (int shift = 24; shift >= 0; shift -= 8) {
                out.push_back(static_cast<char>((v >> shift) & 0xFF));
            }
        };
        const auto anlzWithSection = [&](const char *tag, const std::string &body) {
            std::string section(tag, 4);
            be32(section, 12);
            be32(section, static_cast<std::uint32_t>(12 + body.size()));
            section += body;
            std::string file = "PMAI";
            be32(file, 12);
            be32(file, static_cast<std::uint32_t>(12 + section.size()));
            return file + section;
        };
        const std::string loudPassage = "Loud passage reads like several real words";
        const fs::path dir = root / "anlz-waveforms";
        fs::create_directories(dir);
        const auto write = [&](const char *name, const std::string &bytes) {
            std::ofstream out(dir / name, std::ios::binary);
            out << bytes;
        };
        write("waveform.EXT", anlzWithSection("PWV5", loudPassage));
        write("other.EXT", anlzWithSection("PXYZ", loudPassage));
        const auto waveform = infrastructure::readableTextInRawBytes(dir / "waveform.EXT");
        const auto other = infrastructure::readableTextInRawBytes(dir / "other.EXT");
        assert(waveform.has_value() && waveform->empty());
        assert(other.has_value() && !other->empty());
        std::cout << "case 14 (waveform bytes in an analysis file are not swept as text, other sections are) OK\n";
    }

    // No library in tests/fixtures has a name out of a real one (#563, #598):
    // each is public the moment it is pushed. It says which file and how
    // many, never the name.
    {
        assert(isMadeUp("Artist 012") && isMadeUp("Albu") && isMadeUp("/Contents/a1b2c3.mp3") && isMadeUp("beats-A.wav"));
        assert(!isMadeUp("Wintersport") && !isMadeUp("808 State"));
        assert(!isMadeUp("/Contents/Wintersport/a1b2c3.mp3") && !isMadeUp("a1b2c3.mp3 Remix"));
        const fs::path there = root / "library";
        // A copy, for a database is opened to be written; with its log.
        const auto copied = [&](const fs::path &file) {
            fs::remove_all(there);
            fs::create_directories(there);
            fs::copy_file(file, there / file.filename());
            const fs::path log = file.parent_path() / "exportLibrary.db-wal";
            if (file.filename() == "exportLibrary.db" && fs::exists(log)) {
                fs::copy_file(log, there / log.filename());
            }
            return there / file.filename();
        };
        // One name in a library of each kind is found, and nothing else is:
        // what says none below has looked.
        const auto planted = [&](const fs::path &from, const std::function<void(const fs::path &)> &plant) {
            const fs::path file = copied(from);
            const auto before = countTexts(file);
            assert(before && before->said > 0 && before->real == 0);
            plant(file);
            const auto after = countTexts(file);
            return after && after->said == before->said ? after->real : -1;
        };
        assert(planted(pdb, [](const fs::path &file) {
                   infrastructure::rekordbox::PdbRowWriter writer(pathToUtf8(file));
                   int leftAlone = 0;
                   const int renamed = writer.overwriteAllNames(
                       infrastructure::rekordbox::PdbRowWriter::NameTable::Genres,
                       [](std::size_t i) { return i == 0 ? std::string("Wintersport") : "Genre " + std::to_string(100 + i); },
                       &leftAlone);
                   assert(renamed > 0 && leftAlone == 0);
                   static_cast<void>(renamed);
                   assert(writer.commit());
               }) == 1);
        assert(planted(fixture.parent_path() / "cue-offsets" / "stick" / "PIONEER" / "rekordbox" / "exportExt.pdb",
                       [](const fs::path &file) {
                           std::string bytes;
                           {
                               std::ifstream in(file, std::ios::binary);
                               bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
                           }
                           // The present row and those that are gone.
                           const std::string name = "Tag 005";
                           int found = 0;
                           for (auto at = bytes.find(name); at != std::string::npos; at = bytes.find(name, at + 1)) {
                               bytes.replace(at, name.size(), "Wintert");
                               ++found;
                           }
                           assert(found > 0);
                           std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
                       }) == 1);
        assert(planted(copy / "rekordbox" / "rekordbox" / "exportLibrary.db", [](const fs::path &file) {
                   infrastructure::onelibrary::SqlCipherLibrary lib;
                   infrastructure::onelibrary::SqlCipherDb db(lib, pathToUtf8(file), /*readOnly=*/false);
                   db.exec("PRAGMA key = '" + infrastructure::onelibrary::deriveOneLibraryKey() + "';");
                   db.exec("UPDATE genre SET name = 'Wintersport' WHERE genre_id = (SELECT min(genre_id) FROM genre WHERE name <> '')");
               }) == 1);
        assert(planted(copy / "engine" / "Database2" / "m.db", [](const fs::path &file) {
                   sqlite3 *db = nullptr;
                   assert(sqlite3_open(pathToUtf8(file).c_str(), &db) == SQLITE_OK);
                   assert(sqlite3_exec(db, "UPDATE Track SET title = 'Wintersport' WHERE id = (SELECT min(id) FROM Track WHERE title <> '')",
                                       nullptr, nullptr, nullptr)
                          == SQLITE_OK);
                   sqlite3_close(db);
               }) == 1);

        int libraries = 0;
        bool clean = true;
        for (const auto &entry : fs::recursive_directory_iterator(fixture.parent_path())) {
            const fs::path &file = entry.path();
            if (file.extension() != ".pdb" && file.extension() != ".db") {
                continue;
            }
            const auto texts = countTexts(copied(file));
            if (!texts) {
                continue;
            }
            if (texts->said == 0) {
                std::cerr << pathToUtf8(file) << " gave no text at all, so nobody can say whether it has a real name.\n";
                clean = false;
            }
            if (texts->real > 0) {
                std::cerr << pathToUtf8(file) << " has " << texts->real << " names or texts that look like a real library's. See "
                          << "tools/clean-library-fixtures.py; made-up ones go on the list in isMadeUpName().\n";
                clean = false;
            }
            ++libraries;
        }
        assert(libraries >= 36 && "the fixtures were found");
        assert(clean);
        std::cout << "case 15 (no test library has a name out of a real one) OK\n";
    }

    fs::remove_all(root, ec);
    // Said in the last line rather than left to whoever scrolls up: a
    // run that skipped the two cases proving the central claim is not
    // the same run as one that made them pass, and "all cases passed" on
    // its own reads as if it were.
    if (skipped > 0) {
        std::cout << "all cases passed, " << skipped << " skipped (see SKIPPED above)\n";
    } else {
        std::cout << "all cases passed\n";
    }
    return 0;
}
