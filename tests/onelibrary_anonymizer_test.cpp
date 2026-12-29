// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The OneLibrary scrubber had no test at all, and a miss here ships a
// DJ's real metadata inside an encrypted database nobody eyeballs.
//
// Every case works the same way: plant a distinctive secret into a copy
// of the committed fixture, run the anonymizer, and assert the secret is
// gone from every text column of every table -- not merely from the one
// it was planted in. Asserting "the value is gone" rather than "the code
// ran" is the point: the comment scrub used to target a column named
// "comment", which this schema does not have (it is "djComment"), so it
// ran happily and scrubbed nothing.
#include <cassert>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <map>
#include <string>
#include <algorithm>
#include <vector>

#include "infrastructure/anonymization_placeholder.hpp"
#include "infrastructure/onelibrary/onelibrary_anonymizer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"

#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass::infrastructure::onelibrary;

namespace
{

struct Db
{
    SqlCipherLibrary lib;
    SqlCipherDb db;
    explicit Db(const fs::path &path, bool readOnly = false) : db(lib, seabass::pathToUtf8(path), readOnly)
    {
        db.exec("PRAGMA key = '" + deriveOneLibraryKey() + "';");
    }
};

std::vector<std::string> tablesOf(const SqlCipherDb &db)
{
    std::vector<std::string> out;
    SqlCipherStatement s(db, "SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%'");
    while (s.step()) {
        out.push_back(s.columnText(0));
    }
    return out;
}

std::vector<std::string> columnsOf(const SqlCipherDb &db, const std::string &table)
{
    std::vector<std::string> out;
    SqlCipherStatement s(db, "PRAGMA table_info(\"" + table + "\")");
    while (s.step()) {
        out.push_back(s.columnText(1));
    }
    return out;
}

// Searches every column of every table. A scrub that moved a secret from
// one column to another, or missed a copy of it, fails here.
std::string findAnywhere(const SqlCipherDb &db, const std::string &secret)
{
    for (const auto &table : tablesOf(db)) {
        for (const auto &column : columnsOf(db, table)) {
            try {
                SqlCipherStatement s(db, "SELECT count(*) FROM \"" + table + "\" WHERE \"" + column + "\" = ?");
                s.bindText(1, secret);
                if (s.step() && s.columnInt64(0) > 0) {
                    return table + "." + column;
                }
            } catch (const std::exception &) {
                // Not a comparable column in this schema; nothing to check.
            }
        }
    }
    return {};
}

void setValue(const SqlCipherDb &db, const std::string &sql, const std::string &value)
{
    SqlCipherStatement s(db, sql);
    s.bindText(1, value);
    s.run();
}

}  // namespace

int main(int argc, char **argv)
{
    const fs::path fixture = argc > 1
        ? fs::path(argv[1])
        : fs::path("tests/fixtures/anonymized_library/rekordbox/rekordbox/exportLibrary.db");
    if (!fs::is_regular_file(fixture)) {
        std::cerr << "fixture not found at " << fixture << ": run from the repository root\n";
        return 1;
    }

    const fs::path root = seabass::testing::scratchRoot() / "seabass_onelibrary_anonymizer_test";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    const fs::path db = root / "exportLibrary.db";
    fs::copy_file(fixture, db, fs::copy_options::overwrite_existing, ec);
    assert(!ec);

    // Each secret is planted in a different column, all in one pass, so
    // one anonymizer run proves all of them.
    const std::string title = "SECRET_TITLE_do_not_ship";
    const std::string comment = "SECRET_DJ_COMMENT_do_not_ship";
    const std::string isrc = "SECRETISRC01";
    const std::string tag = "SECRET_MYTAG_do_not_ship";
    const std::string artist = "SECRET_ARTIST_do_not_ship";
    const std::string playlist = "SECRET_PLAYLIST_do_not_ship";
    const std::string searchTitle = "SECRET_SEARCH_TITLE_do_not_ship";
    // Found by nobody but a look at every column (#598): the file is
    // encrypted, so the byte sweep of the export sees nothing in it. The
    // last three are in a column and a table no rekordbox has yet.
    const std::string searchArtist = "Searchartistword";
    const std::string searchAlbum = "Searchalbumword";
    const std::string device = "Deviceword";
    const std::string history = "Historyword";
    const std::string cueBank = "Cuebankword";
    const std::string keyName = "Keyword";
    const std::string colorName = "Colorword";
    const std::string newColumn = "Newcolumnword";
    const std::string newTable = "Newtableword";
    const std::vector<std::string> others = {searchArtist, searchAlbum, device,    history, cueBank,
                                             keyName,      colorName,   newColumn, newTable};
    {
        Db handle(db);
        setValue(handle.db, "UPDATE content SET title = ? WHERE content_id = (SELECT MIN(content_id) FROM content)", title);
        // No ending of an audio file, so no part of it stays (#613).
        setValue(handle.db, "UPDATE content SET fileName = ? WHERE content_id = (SELECT MIN(content_id) FROM content)", "Mr.Filenameword");
        setValue(handle.db, "UPDATE content SET path = ? WHERE content_id = (SELECT MIN(content_id) FROM content)",
                 "/Contents/Harbour/Mr.Filenameword");
        setValue(handle.db, "UPDATE content SET djComment = ? WHERE content_id = (SELECT MIN(content_id) FROM content)", comment);
        setValue(handle.db, "UPDATE content SET isrc = ? WHERE content_id = (SELECT MIN(content_id) FROM content)", isrc);
        setValue(handle.db, "UPDATE content SET titleForSearch = ? WHERE content_id = (SELECT MIN(content_id) FROM content)", searchTitle);
        setValue(handle.db, "UPDATE myTag SET name = ? WHERE myTag_id = (SELECT MIN(myTag_id) FROM myTag)", tag);
        setValue(handle.db, "UPDATE artist SET name = ? WHERE artist_id = (SELECT MIN(artist_id) FROM artist)", artist);
        setValue(handle.db, "UPDATE playlist SET name = ? WHERE playlist_id = (SELECT MIN(playlist_id) FROM playlist)", playlist);
        setValue(handle.db, "UPDATE artist SET nameForSearch = ? WHERE artist_id = (SELECT MIN(artist_id) FROM artist)", searchArtist);
        setValue(handle.db, "UPDATE album SET nameForSearch = ? WHERE album_id = (SELECT MIN(album_id) FROM album)", searchAlbum);
        setValue(handle.db, "UPDATE property SET deviceName = ?", device);
        setValue(handle.db, "INSERT INTO history (history_id, sequenceNo, name) VALUES (9001, 1, ?)", history);
        setValue(handle.db, "INSERT INTO hotCueBankList (hotCueBankList_id, sequenceNo, name) VALUES (9001, 1, ?)", cueBank);
        setValue(handle.db, "INSERT INTO key (key_id, name) VALUES (9001, ?)", keyName);
        setValue(handle.db, "UPDATE color SET name = ? WHERE color_id = (SELECT MIN(color_id) FROM color)", colorName);
        handle.db.exec("ALTER TABLE album ADD COLUMN memo varchar");
        setValue(handle.db, "UPDATE album SET memo = ? WHERE album_id = (SELECT MIN(album_id) FROM album)", newColumn);
        handle.db.exec("CREATE TABLE note (note_id integer primary key, body varchar NOT NULL)");
        setValue(handle.db, "INSERT INTO note (body) VALUES (?)", newTable);
        // The number a track has in the rekordbox database it came from,
        // the same in every export; 0 for one Seabass added.
        handle.db.exec("UPDATE content SET masterContentId = 77000000 + content_id");
        handle.db.exec("UPDATE content SET masterContentId = 0 WHERE content_id = (SELECT MAX(content_id) FROM content)");
        // And the number of that database (#596).
        handle.db.exec("UPDATE content SET masterDbId = 1905671258 WHERE masterContentId <> 0");
        handle.db.exec("UPDATE content SET masterDbId = 0 WHERE masterContentId = 0");
        handle.db.exec("UPDATE property SET myTagMasterDBID = 1905671258");
    }
    assert(oneLibraryTagDatabaseNumber(seabass::pathToUtf8(db)) == 1905671258);

    // Planting has to actually take, or every "it is gone" below is
    // satisfied by a value that was never there.
    {
        Db handle(db, true);
        for (const auto &secret : {title, comment, isrc, tag, artist, playlist, searchTitle}) {
            assert(!findAnywhere(handle.db, secret).empty());
        }
        for (const auto &secret : others) {
            assert(!findAnywhere(handle.db, secret).empty());
        }
        std::cout << "case 1 (the secrets really are in the database before scrubbing) OK\n";
    }

    const auto result = anonymizeOneLibraryDatabase(seabass::pathToUtf8(db));
    assert(result.errorMessage.empty());
    assert(result.tracksScrubbed > 0);
    assert(result.artistsRenamed > 0);
    assert(result.myTagsRenamed > 0);
    std::cout << "case 2 (the anonymizer runs and reports work on every table) OK\n";

    // The number exportExt.pdb has too, alike in every export (#563).
    assert(oneLibraryTagDatabaseNumber(seabass::pathToUtf8(db)) == seabass::infrastructure::NeutralDatabaseNumber);
    std::cout << "case 2b (the number of the rekordbox database is a neutral one) OK\n";

    {
        Db handle(db, true);
        struct Case { const std::string &secret; const char *what; };
        const Case cases[] = {
            {title, "a real track title"},
            {comment, "the DJ's own comment (the column is djComment, not comment)"},
            {isrc, "the ISRC, which names the exact commercial recording"},
            {tag, "a My Tag name, the same free text that gets exportExt.pdb deleted"},
            {artist, "a real artist name"},
            {playlist, "a real playlist name"},
            {searchTitle, "titleForSearch, the normalised copy of the title"},
        };
        for (const auto &c : cases) {
            const std::string found = findAnywhere(handle.db, c.secret);
            if (!found.empty()) {
                std::cerr << "LEAK: " << c.what << " survived in " << found << "\n";
            }
            assert(found.empty());
        }
        bool clean = true;
        for (const auto &secret : others) {
            const std::string found = findAnywhere(handle.db, secret);
            if (!found.empty()) {
                std::cerr << "LEAK: " << secret << " survived in " << found << "\n";
                clean = false;
            }
        }
        assert(clean);
        const auto count = [&](const std::string &sql) {
            SqlCipherStatement s(handle.db, sql);
            return s.step() ? s.columnInt64(0) : -1;
        };
        assert(count("SELECT count(*) FROM content WHERE fileName LIKE '%Filenameword%' OR path LIKE '%Filenameword%'") == 0);
        assert(count("SELECT count(*) FROM content WHERE masterContentId = 0") == 1);
        assert(count("SELECT count(*) FROM content WHERE masterContentId NOT IN (0, content_id)") == 0);
        assert(count("SELECT count(*) FROM content WHERE masterDbId = 0") == 1 && "a track Seabass added says so");
        assert(count("SELECT count(*) FROM content WHERE masterDbId NOT IN (0, 1)") == 0);
        assert(count("SELECT count(*) FROM history WHERE history_id = 9001") == 1 && "the row stays, without its name");
        assert(count("SELECT count(*) FROM key WHERE name IS NOT NULL") > 0 && "a key that reads as one stays");
        assert(count("SELECT count(*) FROM color WHERE name IS NOT NULL") > 0 && "and so does a colour of rekordbox's own");
        assert(count("SELECT count(*) FROM menuItem WHERE name IS NOT NULL") > 0 && "and what the player's menu says");
        std::cout << "case 3 (every planted secret is gone from every column of every table) OK\n";
    }

    // Of the libraries of the tests, which hold what real ones do, no column
    // is emptied but the ones meant to be: one that is and is not on this
    // list is something for somebody to look at.
    {
        const std::vector<std::string> meantToBeEmptied = {
            "content.isrc", "content.subtitle", "content.kuvoDeliveryComment", "content.contentLink", "artist.nameForSearch",
            "album.nameForSearch", "property.deviceName", "history.name", "hotCueBankList.name",
        };
        const auto filled = [](const fs::path &file) {
            std::map<std::string, std::int64_t> rows;
            Db handle(file, true);
            for (const auto &table : tablesOf(handle.db)) {
                for (const auto &column : columnsOf(handle.db, table)) {
                    const std::string name = "\"" + column + "\"";
                    SqlCipherStatement s(handle.db, "SELECT count(*) FROM \"" + table + "\" WHERE typeof(" + name
                                                        + ") IN ('text', 'blob') AND length(CAST(" + name + " AS BLOB)) > 0");
                    if (s.step() && s.columnInt64(0) > 0) {
                        rows[table + "." + column] = s.columnInt64(0);
                    }
                }
            }
            return rows;
        };
        const fs::path fixtures = fixture.parent_path().parent_path().parent_path().parent_path();
        for (const char *name : {"anonymized_library/rekordbox/rekordbox", "one_stick_two_catalogs/rekordbox/rekordbox",
                                 "testshark_t73/stick/PIONEER/rekordbox"}) {
            const fs::path copy = root / "whole" / "exportLibrary.db";
            fs::remove_all(copy.parent_path());
            fs::create_directories(copy.parent_path());
            fs::copy_file(fixtures / seabass::pathFromUtf8(name) / "exportLibrary.db", copy);
            const auto before = filled(copy);
            assert(before.count("content.path") == 1);
            assert(anonymizeOneLibraryDatabase(seabass::pathToUtf8(copy)).errorMessage.empty());
            const auto after = filled(copy);
            bool onlyMeant = true;
            for (const auto &[column, rows] : before) {
                const auto left = after.find(column);
                if ((left == after.end() || left->second < rows)
                    && std::find(meantToBeEmptied.begin(), meantToBeEmptied.end(), column) == meantToBeEmptied.end()) {
                    std::cerr << name << ": the export lost what was in " << column << "\n";
                    onlyMeant = false;
                }
            }
            assert(onlyMeant);
        }
        std::cout << "case 3b (only what is meant to be is emptied) OK\n";
    }

    // A schema that grows a text column nobody scrubbed should be loud
    // rather than silently shipped. Listed explicitly: handled columns
    // are scrubbed above, benign ones carry no library content.
    {
        Db handle(db, true);
        const std::vector<std::string> handled = {
            "title", "titleForSearch", "path", "fileName", "djComment", "comment", "isrc",
            "subtitle", "kuvoDeliveryComment",
        };
        const std::vector<std::string> benign = {
            "content_id", "bpmx100", "length", "trackNo", "discNo", "artist_id_artist",
            "artist_id_remixer", "artist_id_originalArtist", "artist_id_composer", "artist_id_lyricist",
            "album_id", "genre_id", "label_id", "key_id", "color_id", "image_id", "rating",
            "releaseYear", "releaseDate", "dateCreated", "dateAdded", "fileSize", "fileType",
            "bitrate", "bitDepth", "samplingRate", "djPlayCount", "isHotCueAutoLoadOn",
            "isKuvoDeliverStatusOn", "masterDbId", "masterContentId", "analysisDataFilePath",
            "analysedBits", "contentLink", "hasModified", "cueUpdateCount",
            "analysisDataUpdateCount", "informationUpdateCount",
        };
        for (const auto &column : columnsOf(handle.db, "content")) {
            const bool known = std::find(handled.begin(), handled.end(), column) != handled.end()
                || std::find(benign.begin(), benign.end(), column) != benign.end();
            if (!known) {
                std::cerr << "content." << column << " is new and unclassified: either scrub it or add it to "
                             "the benign list, having checked it carries no library content\n";
            }
            assert(known);
        }
        std::cout << "case 4 (every column of content is either scrubbed or knowingly benign) OK\n";
    }

    fs::remove_all(root, ec);
    std::cout << "all cases passed\n";
    return 0;
}
