// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/onelibrary/empty_export_library.hpp"

#include <filesystem>
#include <stdexcept>
#include <system_error>

#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure::onelibrary
{

namespace
{

// The tables and indexes as rekordbox 7.2.18 declares them, its spelling
// ("isComplation") included, then the rows every export has. The names of
// the menu stand between U+FFFA and U+FFFB: words the player shows in its
// own language.
const char *const Statements[] = {
    "CREATE TABLE content(content_id integer primary key, title varchar, titleForSearch varchar, "
    "subtitle varchar, bpmx100 integer, length integer, trackNo integer, discNo integer, "
    "artist_id_artist integer, artist_id_remixer integer, artist_id_originalArtist integer, "
    "artist_id_composer integer, artist_id_lyricist integer, album_id integer, genre_id integer, "
    "label_id integer, key_id integer, color_id integer, image_id integer, djComment varchar, "
    "rating integer, releaseYear integer, releaseDate varchar, dateCreated varchar, "
    "dateAdded varchar, path varchar, fileName varchar, fileSize integer, fileType integer, "
    "bitrate integer, bitDepth integer, samplingRate integer, isrc varchar, djPlayCount integer, "
    "isHotCueAutoLoadOn integer, isKuvoDeliverStatusOn integer, kuvoDeliveryComment varchar, "
    "masterDbId integer, masterContentId integer, analysisDataFilePath varchar, "
    "analysedBits integer, contentLink integer, hasModified integer, cueUpdateCount integer, "
    "analysisDataUpdateCount integer, informationUpdateCount integer)",
    "CREATE TABLE genre(genre_id integer primary key, name varchar)",
    "CREATE TABLE artist(artist_id integer primary key, name varchar, nameForSearch varchar)",
    "CREATE TABLE album(album_id integer primary key, name varchar, artist_id integer, "
    "image_id integer, isComplation integer, nameForSearch varchar)",
    "CREATE TABLE label(label_id integer primary key, name varchar)",
    "CREATE TABLE key(key_id integer primary key, name varchar)",
    "CREATE TABLE color(color_id integer primary key, name varchar)",
    "CREATE TABLE playlist(playlist_id integer primary key, sequenceNo integer, name varchar, "
    "image_id integer, attribute integer, playlist_id_parent integer)",
    "CREATE TABLE playlist_content(playlist_id integer, content_id integer, sequenceNo integer)",
    "CREATE TABLE hotCueBankList(hotCueBankList_id integer primary key, sequenceNo integer, "
    "name varchar, image_id integer, attribute integer, hotCueBankList_id_parent integer)",
    "CREATE TABLE hotCueBankList_cue(hotCueBankList_id integer, cue_id integer, "
    "sequenceNo integer)",
    "CREATE TABLE history(history_id integer primary key, sequenceNo integer, name varchar, "
    "attribute integer, history_id_parent integer)",
    "CREATE TABLE history_content(history_id integer, content_id integer, sequenceNo integer)",
    "CREATE TABLE image(image_id integer primary key, path varchar)",
    "CREATE TABLE cue(cue_id integer primary key, content_id integer, kind integer, "
    "colorTableIndex integer, cueComment varchar, isActiveLoop integer, "
    "beatLoopNumerator integer, beatLoopDenominator integer, inUsec integer, outUsec integer, "
    "in150FramePerSec integer, out150FramePerSec integer, inMpegFrameNumber integer, "
    "outMpegFrameNumber integer, inMpegAbs integer, outMpegAbs integer, "
    "inDecodingStartFramePosition integer, outDecodingStartFramePosition integer, "
    "inFileOffsetInBlock integer, OutFileOffsetInBlock integer, inNumberOfSampleInBlock integer, "
    "outNumberOfSampleInBlock integer)",
    "CREATE TABLE menuItem(menuItem_id integer primary key, kind integer, name varchar)",
    "CREATE TABLE category(category_id integer primary key, menuItem_id integer, "
    "sequenceNo integer, isVisible integer)",
    "CREATE TABLE sort(sort_id integer primary key, menuItem_id integer, sequenceNo integer, "
    "isVisible integer, isSelectedAsSubColumn integer)",
    "CREATE TABLE property(deviceName varchar, dbVersion varchar, numberOfContents integer, "
    "createdDate varchar, backGroundColorType integer, myTagMasterDBID integer)",
    "CREATE TABLE recommendedLike(content_id_1 integer, content_id_2 integer, rating integer, "
    "createdDate integer)",
    "CREATE TABLE myTag(myTag_id integer primary key, sequenceNo integer, name varchar, "
    "attribute integer, myTag_id_parent integer)",
    "CREATE TABLE myTag_content(myTag_id integer, content_id integer)",
    "CREATE INDEX index_playlist_content_playlist_id on playlist_content(playlist_id)",
    "CREATE INDEX index_myTag_content_myTag_id on myTag_content(myTag_id)",
    "CREATE INDEX index_myTag_content_content_id on myTag_content(content_id)",
    ""
    "CREATE INDEX index_hotCueBankList_cue_hotCueBankList_id on hotCueBankList_cue(hotCueBankList_id)",
    "INSERT INTO color VALUES (1,'Pink'), (2,'Red'), (3,'Orange'), (4,'Yellow'), (5,'Green'), "
    "(6,'Aqua'), (7,'Blue'), (8,'Purple')",
    "INSERT INTO category VALUES (1,1,0,0), (2,2,1,1), (3,3,2,1), (4,4,3,1), (5,17,5,1), "
    "(6,5,0,0), (7,6,0,0), (8,7,0,0), (9,8,0,0), (10,9,0,0), (11,10,0,0), (12,11,4,1), "
    "(15,13,0,0), (17,24,9,1), (18,20,7,1), (19,14,0,0), (20,15,0,0), (21,16,0,0), (22,19,6,1), "
    "(23,18,0,0), (26,27,8,1), (27,22,10,0)",
    "INSERT INTO sort VALUES (0,25,1,1,0), (1,26,2,1,0), (2,2,3,1,0), (3,3,4,1,0), (4,5,5,1,0), "
    "(5,6,6,1,0), (6,1,0,0,0), (7,21,0,0,0), (8,14,0,0,0), (9,8,0,0,0), (10,9,0,0,0), "
    "(11,10,0,0,0), (12,11,7,1,0), (13,15,0,0,0), (15,13,0,0,0), (16,23,0,0,0), (17,22,0,0,0)",
    "INSERT INTO menuItem SELECT column1, column2, "
    "char(65530) || column3 || char(65531) FROM (VALUES (1,128,'GENRE'), (2,129,'ARTIST'), "
    "(3,130,'ALBUM'), (4,131,'TRACK'), (5,133,'BPM'), (6,134,'RATING'), (7,135,'YEAR'), "
    "(8,136,'REMIXER'), (9,137,'LABEL'), (10,138,'ORIGINAL ARTIST'), (11,139,'KEY'), "
    "(12,141,'CUE'), (13,142,'COLOR'), (14,146,'TIME'), (15,147,'BITRATE'), "
    "(16,148,'FILE NAME'), (17,132,'PLAYLIST'), (18,152,'HOT CUE BANK'), (19,149,'HISTORY'), "
    "(20,145,'SEARCH'), (21,150,'COMMENTS'), (22,140,'DATE ADDED'), (23,151,'DJ PLAY COUNT'), "
    "(24,144,'FOLDER'), (25,161,'DEFAULT'), (26,162,'ALPHABET'), (27,170,'MATCHING'))",
};

bool isDay(const std::string &day)
{
    if (day.size() != 10 || day[4] != '-' || day[7] != '-') {
        return false;
    }
    for (const std::size_t at : {0, 1, 2, 3, 5, 6, 8, 9}) {
        if (day[at] < '0' || day[at] > '9') {
            return false;
        }
    }
    return true;
}

}  // namespace

void createEmptyExportLibrary(const std::string &dbPath, const std::string &day)
{
    if (!isDay(day)) {
        throw std::invalid_argument("an export's date is a day as YYYY-MM-DD, not \"" + day + "\"");
    }
    const std::filesystem::path file = pathFromUtf8(dbPath);
    std::error_code ec;
    if (std::filesystem::symlink_status(file, ec).type() != std::filesystem::file_type::not_found) {
        throw std::invalid_argument("there is something at " + dbPath + " already");
    }
    try {
        const SqlCipherLibrary lib;
        const SqlCipherDb db(lib, dbPath, false);
        db.exec(oneLibraryKeyPragma(dbPath));
        // As rekordbox's own: the mode is kept in the file. Closing the
        // last connection takes the log beside it away again.
        db.exec("PRAGMA journal_mode = WAL;");
        db.exec("BEGIN IMMEDIATE;");
        for (const char *statement : Statements) {
            db.exec(std::string(statement) + ";");
        }
        // No name for the stick, version 1000, no tracks, no colour.
        db.exec("INSERT INTO property VALUES ('', '1000', 0, '" + day + "', 0, 0);");
        db.exec("COMMIT;");
    } catch (...) {
        for (const char *beside : {"", "-wal", "-shm", "-journal"}) {
            std::filesystem::remove(pathFromUtf8(dbPath + beside), ec);
        }
        throw;
    }
}

}  // namespace seabass::infrastructure::onelibrary
