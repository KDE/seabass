// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/anonymization_text_columns.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <iterator>
#include <regex>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "infrastructure/anonymization_placeholder.hpp"

namespace seabass::infrastructure
{

namespace
{

// What a column's texts have to look like. Null: any, because no text of a
// person can be in it.
using Form = bool (*)(const std::string &);

struct KeptColumn
{
    const char *table;
    const char *column;
    Form form;
    // Written by the anonymizer itself: a text of another form is one it did
    // not replace, and is for the check to find.
    bool ours;
};

bool isDate(const std::string &text)
{
    static const std::regex form("[0-9][0-9TZ:.+/ -]*");
    return std::regex_match(text, form);
}

bool isVersion(const std::string &text)
{
    static const std::regex form("[0-9.]+");
    return std::regex_match(text, form);
}

// As anonymizationFilenamePlaceholder() writes it.
bool isFileName(const std::string &text)
{
    static const std::regex form("[0-9a-f]{1,6}(\\.[A-Za-z0-9]+)?|unknown\\.mp3");
    const std::size_t dot = text.find('.');
    return std::regex_match(text, form) && (dot == std::string::npos || isExportedAudioEnding(std::string_view(text).substr(dot)));
}

bool isPath(const std::string &text)
{
    static const std::regex folders("(\\.\\./)*/?Contents/");
    std::smatch found;
    return std::regex_search(text, found, folders, std::regex_constants::match_continuous)
        && isFileName(found.suffix().str());
}

// As anonymizationPlaceholder() writes it.
bool isHashed(const std::string &text, std::string_view word)
{
    static const std::regex form("[0-9a-f]{1,6} (Track|Comment|Album|Genre|Label)|(Track|Comment|Album|Genre|Label) \\(none\\)");
    return text.find(word) != std::string::npos && std::regex_match(text, form);
}

bool isNumbered(const std::string &text, std::string_view word)
{
    return text.size() >= word.size() + 4 && text.compare(0, word.size(), word) == 0 && text[word.size()] == ' '
        && std::all_of(text.begin() + static_cast<std::ptrdiff_t>(word.size()) + 1, text.end(),
                       [](char c) { return c >= '0' && c <= '9'; });
}

bool isTitle(const std::string &text) { return isHashed(text, "Track"); }
bool isComment(const std::string &text) { return isHashed(text, "Comment"); }
bool isTrackAlbum(const std::string &text) { return isHashed(text, "Album"); }
bool isTrackGenre(const std::string &text) { return isHashed(text, "Genre"); }
bool isTrackLabel(const std::string &text) { return isHashed(text, "Label"); }
bool isArtist(const std::string &text) { return isNumbered(text, "Artist"); }
bool isAlbum(const std::string &text) { return isNumbered(text, "Album"); }
bool isGenre(const std::string &text) { return isNumbered(text, "Genre"); }
bool isLabel(const std::string &text) { return isNumbered(text, "Label"); }
bool isPlaylist(const std::string &text) { return isNumbered(text, "Playlist"); }
bool isTag(const std::string &text) { return isNumbered(text, "Tag"); }
bool isCue(const std::string &text) { return isNumbered(text, "Cue"); }
bool isRemovedPicture(const std::string &text) { return text == RemovedArtworkPath; }

bool isNeutralLibraryId(const std::string &text)
{
    static const std::regex form("00000000-0000-4000-8000-[0-9]{12}");
    return std::regex_match(text, form);
}

// "mp3", "flac": the end of the file's name.
bool isFileKind(const std::string &text)
{
    return isExportedAudioEnding("." + text);
}

// A streaming track's link after the anonymizer: the service, what kind of
// thing it is, and the row's own number.
bool isStreamingLink(const std::string &text)
{
    static const std::regex form("streaming://(([A-Za-z0-9_ -]|%20)+/)+[0-9]+");
    return std::regex_match(text, form);
}

// A cover's digest, as bytes or spelled out, or the link of a cover on a
// stick that was given another label.
bool isCoverHash(const std::string &text)
{
    if (text.size() == 16 || text.size() == 20 || text.size() == 32) {
        if (std::any_of(text.begin(), text.end(), [](char c) {
                const auto byte = static_cast<unsigned char>(c);
                return byte < 0x20 || byte >= 0x7f;
            })) {
            return true;
        }
    }
    static const std::regex digest("[0-9A-Fa-f]{32,64}");
    static const std::regex link("image://fileart//media/STICK/PIONEER/Artwork/[0-9]+/[ab][0-9]+(_[a-z])?\\.(jpg|jpeg|png)");
    // The cover inside an audio file.
    static const std::string inFile = "image://fileart//Contents/";
    return std::regex_match(text, digest) || std::regex_match(text, link)
        || (text.compare(0, inFile.size(), inFile) == 0 && isFileName(text.substr(inFile.size())));
}

bool isAnalysisPath(const std::string &text)
{
    static const std::regex form("/PIONEER/USBANLZ/P[0-9A-F]{3}/[0-9A-F]{8}/ANLZ[0-9A-F]{4}\\.DAT");
    return std::regex_match(text, form);
}

// "Am", "F#", "11B". A file's key tag can say anything.
bool isKey(const std::string &text)
{
    static const std::regex form("[0-9]{1,2}[A-Ma-m]?|[A-Ga-g](#|b|♯|♭)?( ?(m|M|min|maj|minor|major))?");
    return std::regex_match(text, form);
}

// rekordbox lets people rename them.
bool isStockColour(const std::string &text)
{
    static const char *const stock[] = {"Pink", "Red", "Orange", "Yellow", "Green", "Aqua", "Blue", "Purple"};
    return std::find(std::begin(stock), std::end(stock), text) != std::end(stock);
}

// A name the player has a translation for stands between U+FFFA and U+FFFB.
bool isMenuWord(const std::string &text)
{
    const std::string begin = "\xEF\xBF\xBA";
    const std::string end = "\xEF\xBF\xBB";
    return text.size() > 6 && text.compare(0, 3, begin) == 0 && text.compare(text.size() - 3, 3, end) == 0;
}

const std::vector<KeptColumn> &keptColumns(LibraryDatabase kind)
{
    static const std::vector<KeptColumn> engine = {
        {"Information", "uuid", isNeutralLibraryId, true},
        {"AlbumArt", "hash", isCoverHash, false},
        {"Pack", "lastPackTime", isDate, false},
        {"Track", "path", isPath, true},
        {"Track", "filename", isFileName, true},
        {"Track", "title", isTitle, true},
        {"Track", "artist", isArtist, true},
        {"Track", "album", isTrackAlbum, true},
        {"Track", "genre", isTrackGenre, true},
        {"Track", "comment", isComment, true},
        {"Track", "label", isTrackLabel, true},
        {"Track", "fileType", isFileKind, false},
        {"Track", "timeLastPlayed", isDate, false},
        {"Track", "dateCreated", isDate, false},
        {"Track", "dateAdded", isDate, false},
        {"Track", "lastEditTime", isDate, false},
        // The name of the service.
        {"Track", "streamingSource", nullptr, false},
        {"Track", "uri", isStreamingLink, false},
        {"Track", "originDatabaseUuid", isNeutralLibraryId, true},
        // Up to 2.21 the five below are here; PerformanceData is a view then.
        {"Track", "trackData", nullptr, false},
        {"Track", "overviewWaveFormData", nullptr, false},
        {"Track", "beatData", nullptr, false},
        {"Track", "quickCues", nullptr, false},
        {"Track", "loops", nullptr, false},
        // Packed numbers. The names of cues and loops in two of them are
        // replaced one by one, and a track where that fails stops the export.
        {"PerformanceData", "trackData", nullptr, false},
        {"PerformanceData", "overviewWaveFormData", nullptr, false},
        {"PerformanceData", "beatData", nullptr, false},
        {"PerformanceData", "quickCues", nullptr, false},
        {"PerformanceData", "loops", nullptr, false},
        {"Playlist", "title", isPlaylist, true},
        {"Playlist", "lastEditTime", isDate, false},
        {"PlaylistEntity", "databaseUuid", isNeutralLibraryId, true},
        // SQLite's own: names of tables and indexes.
        {"sqlite_sequence", "name", nullptr, false},
        {"sqlite_stat1", "tbl", nullptr, false},
        {"sqlite_stat1", "idx", nullptr, false},
        {"sqlite_stat1", "stat", nullptr, false},
    };
    static const std::vector<KeptColumn> oneLibrary = {
        {"content", "title", isTitle, true},
        {"content", "titleForSearch", isTitle, true},
        {"content", "djComment", isComment, true},
        {"content", "comment", isComment, true},
        {"content", "path", isPath, true},
        {"content", "fileName", isFileName, true},
        {"content", "releaseDate", isDate, false},
        {"content", "dateCreated", isDate, false},
        {"content", "dateAdded", isDate, false},
        {"content", "analysisDataFilePath", isAnalysisPath, false},
        {"artist", "name", isArtist, true},
        {"album", "name", isAlbum, true},
        {"genre", "name", isGenre, true},
        {"label", "name", isLabel, true},
        {"playlist", "name", isPlaylist, true},
        {"cue", "cueComment", isCue, true},
        {"myTag", "name", isTag, true},
        {"image", "path", isRemovedPicture, true},
        {"key", "name", isKey, false},
        {"color", "name", isStockColour, false},
        {"menuItem", "name", isMenuWord, false},
        {"property", "dbVersion", isVersion, false},
        {"property", "createdDate", isDate, false},
        {"sqlite_sequence", "name", nullptr, false},
        {"sqlite_stat1", "tbl", nullptr, false},
        {"sqlite_stat1", "idx", nullptr, false},
        {"sqlite_stat1", "stat", nullptr, false},
    };
    return kind == LibraryDatabase::Engine ? engine : oneLibrary;
}

// SQLite takes names of tables and columns in any case.
bool sameName(std::string_view a, std::string_view b)
{
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
    return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                      [&](char x, char y) { return lower(x) == lower(y); });
}

std::string quoted(const std::string &name)
{
    std::string out = "\"";
    for (const char c : name) {
        out += c;
        if (c == '"') {
            out += c;
        }
    }
    return out + "\"";
}

// length() alone would stop at the first NUL of a text.
std::string holdsText(const std::string &column)
{
    return "(typeof(" + column + ") IN ('text', 'blob') AND length(CAST(" + column + " AS BLOB)) > 0)";
}

std::string fromHex(const std::string &hex)
{
    const auto digit = [](char c) { return c <= '9' ? c - '0' : c - 'A' + 10; };
    std::string bytes;
    bytes.reserve(hex.size() / 2);
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
        bytes += static_cast<char>(digit(hex[i]) * 16 + digit(hex[i + 1]));
    }
    return bytes;
}

struct Column
{
    std::string table;
    std::string name;
    bool takesNull = false;
    bool computed = false;
    bool tableIsKnown = false;
    const KeptColumn *kept = nullptr;
};

std::vector<Column> columnsOf(LibraryDatabase kind, const LibraryDatabaseAccess &database)
{
    std::vector<Column> columns;
    const auto &kept = keptColumns(kind);
    for (const auto &tableRow : database.rows("SELECT name FROM sqlite_master WHERE type = 'table' ORDER BY rowid", 1)) {
        const std::string &table = tableRow[0];
        const bool known = std::any_of(kept.begin(), kept.end(), [&](const KeptColumn &k) { return sameName(k.table, table); });
        // xinfo: table_info leaves computed columns out.
        for (const auto &row : database.rows("PRAGMA table_xinfo(" + quoted(table) + ")", 7)) {
            Column column;
            column.table = table;
            column.name = row[1];
            column.takesNull = row[3] == "0" && row[5] == "0";
            column.computed = row[6] != "0";
            column.tableIsKnown = known;
            const auto found = std::find_if(kept.begin(), kept.end(), [&](const KeptColumn &k) {
                return sameName(k.table, table) && sameName(k.column, column.name);
            });
            column.kept = found == kept.end() ? nullptr : &*found;
            columns.push_back(std::move(column));
        }
    }
    return columns;
}

// The texts of a column on the list that do not have its form, in hex.
std::vector<std::string> misfits(const Column &column, const LibraryDatabaseAccess &database)
{
    std::vector<std::string> result;
    const std::string name = quoted(column.name);
    for (const auto &row :
         database.rows("SELECT DISTINCT hex(" + name + ") FROM " + quoted(column.table) + " WHERE " + holdsText(name), 1)) {
        if (!column.kept->form(fromHex(row[0]))) {
            result.push_back(row[0]);
        }
    }
    return result;
}

bool anyText(const Column &column, const LibraryDatabaseAccess &database)
{
    return !database.rows("SELECT 1 FROM " + quoted(column.table) + " WHERE " + holdsText(quoted(column.name)) + " LIMIT 1", 1)
                .empty();
}

void clear(const Column &column, const std::string &which, const LibraryDatabaseAccess &database)
{
    const std::string update = "UPDATE " + quoted(column.table) + " SET " + quoted(column.name) + " = ";
    if (column.takesNull) {
        database.run(update + "NULL WHERE " + which);
    } else if (column.tableIsKnown) {
        database.run(update + "'' WHERE " + which);
    } else {
        database.run("DELETE FROM " + quoted(column.table) + " WHERE " + which);
    }
}

}  // namespace

bool isUsualKeyName(const std::string &name) { return name.empty() || isKey(name); }
bool isUsualColourName(const std::string &name) { return name.empty() || isStockColour(name); }
// What a player calls a session it recorded.
bool isUsualHistoryName(const std::string &name)
{
    static const std::regex form("HISTORY [0-9]{3,}");
    return name.empty() || std::regex_match(name, form);
}
// "Key 012" as far as it fitted where it was written: "Key 0", "Key", "K".
bool isNumberedAndCut(const std::string &text, const std::string &word)
{
    if (text.size() <= word.size()) {
        return !text.empty() && word.compare(0, text.size(), text) == 0;
    }
    return text.compare(0, word.size() + 1, word + " ") == 0
        && std::all_of(text.begin() + static_cast<std::ptrdiff_t>(word.size()) + 1, text.end(),
                       [](char c) { return c >= '0' && c <= '9'; });
}
bool isUsualArtworkPath(const std::string &path)
{
    static const std::regex form("/PIONEER/Artwork/[0-9]{5,}/[ab][0-9]+\\.jpg");
    return path.empty() || std::regex_match(path, form);
}
bool isReplacedArtworkPath(const std::string &path)
{
    return !path.empty() && std::string_view(RemovedArtworkPath).substr(0, path.size()) == path;
}
namespace
{
std::string withoutPadding(const std::string &text)
{
    return text.substr(0, text.find_last_not_of(' ') + 1);
}
}  // namespace
bool isUsualAnalysisPath(const std::string &path)
{
    const std::string text = withoutPadding(path);
    return isAnalysisPath(text) || std::string_view(RemovedAnalysisPath).substr(0, text.size()) == text;
}
bool isUsualTrackText(const std::string &text)
{
    // One byte below a space: rekordbox has a 1 or 2 in some of them.
    static const std::regex form("[0-9]{0,10}|[0-9]{4}-[0-9]{2}(-[0-9]{2})?|ON|OFF|[\\x01-\\x1f]");
    return std::regex_match(withoutPadding(text), form);
}
bool isReplacedTrackFolder(const std::string &path)
{
    constexpr std::string_view Folder = "/Contents/";
    const std::string text = withoutPadding(path);
    return Folder.substr(0, text.size()) == text
        || (text.starts_with(Folder) && text.find_first_of("/\\", Folder.size()) == std::string::npos);
}
bool isReplacedKeyName(const std::string &name) { return isNumberedAndCut(name, "Key"); }
bool isReplacedColourName(const std::string &name) { return isNumberedAndCut(name, "Colour"); }
bool isReplacedHistoryName(const std::string &name) { return isNumberedAndCut(name, "History"); }

void clearOtherTexts(LibraryDatabase kind, const LibraryDatabaseAccess &database)
{
    for (const Column &column : columnsOf(kind, database)) {
        // A computed column says what the columns it is made of say.
        if (column.computed || (column.kept != nullptr && (column.kept->ours || column.kept->form == nullptr))) {
            continue;
        }
        try {
            if (column.kept == nullptr) {
                if (anyText(column, database)) {
                    clear(column, holdsText(quoted(column.name)), database);
                }
                continue;
            }
            for (const std::string &hex : misfits(column, database)) {
                clear(column, holdsText(quoted(column.name)) + " AND hex(" + quoted(column.name) + ") = '" + hex + "'",
                      database);
            }
        } catch (const std::exception &e) {
            throw std::runtime_error("the text in " + column.table + "." + column.name + " could not be taken out ("
                                     + e.what() + ")");
        }
    }
}

std::vector<std::string> columnsWithOtherTexts(LibraryDatabase kind, const LibraryDatabaseAccess &database)
{
    std::vector<std::string> found;
    for (const Column &column : columnsOf(kind, database)) {
        if (column.kept != nullptr && column.kept->form == nullptr) {
            continue;
        }
        if (column.kept != nullptr ? !misfits(column, database).empty() : anyText(column, database)) {
            found.push_back(column.table + "." + column.name);
        }
    }
    return found;
}

std::string neutralLibraryId(std::size_t index)
{
    char id[40];
    std::snprintf(id, sizeof(id), "00000000-0000-4000-8000-%012llu", static_cast<unsigned long long>(index + 1));
    return id;
}

bool isRealLibraryId(const std::string &value)
{
    static const std::regex form("[0-9A-Fa-f]{8}(-[0-9A-Fa-f]{4}){3}-[0-9A-Fa-f]{12}");
    return std::regex_match(value, form) && !isNeutralLibraryId(value);
}

std::vector<std::string> replaceLibraryIds(const LibraryDatabaseAccess &engineDatabase)
{
    std::vector<Column> columns;
    for (Column &column : columnsOf(LibraryDatabase::Engine, engineDatabase)) {
        if (column.kept != nullptr && column.kept->form == isNeutralLibraryId) {
            columns.push_back(std::move(column));
        }
    }
    // The library's own first, whatever order the tables were made in.
    std::stable_partition(columns.begin(), columns.end(),
                          [](const Column &column) { return sameName(column.table, "Information"); });
    std::vector<std::string> ids;
    for (const Column &column : columns) {
        const std::string name = quoted(column.name);
        for (const auto &row : engineDatabase.rows("SELECT DISTINCT hex(" + name + ") FROM " + quoted(column.table) + " WHERE "
                                                       + holdsText(name) + " ORDER BY 1",
                                                   1)) {
            if (std::find(ids.begin(), ids.end(), row[0]) == ids.end()) {
                ids.push_back(row[0]);
            }
        }
    }
    // By way of a name nothing has: an id of an earlier export may stand
    // where another one is about to go, and two rows of one id and one
    // number are refused by the database.
    const auto replaceAll = [&](const auto &from, const auto &to) {
        for (const Column &column : columns) {
            const std::string name = quoted(column.name);
            for (std::size_t i = 0; i < ids.size(); ++i) {
                engineDatabase.run("UPDATE " + quoted(column.table) + " SET " + name + " = '" + to(i) + "' WHERE " + from(name, i));
            }
        }
    };
    const auto between = [](std::size_t i) { return "library " + std::to_string(i); };
    replaceAll([&](const std::string &name, std::size_t i) { return holdsText(name) + " AND hex(" + name + ") = '" + ids[i] + "'"; },
               between);
    replaceAll([&](const std::string &name, std::size_t i) { return name + " = '" + between(i) + "'"; }, neutralLibraryId);
    for (std::string &id : ids) {
        id = fromHex(id);
    }
    return ids;
}

}  // namespace seabass::infrastructure
