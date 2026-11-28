// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// OneLibrary rows of one audio file in the states an export leaves them,
// made on a scratch copy of a stick (never the committed fixture): a row
// copied under a second content id, and a row pointed at a copy of its
// analysis files of its own. Shared by the QML tests' stick fixture and
// the C++ tests of the changes that write those rows.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "../src/application/path_key.hpp"
#include "../src/domain/track.hpp"
#include "../src/infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "../src/infrastructure/onelibrary/onelibrary_key.hpp"
#include "../src/infrastructure/onelibrary/onelibrary_reader.hpp"
#include "../src/infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "../src/infrastructure/paths/utf8_path.hpp"
#include "../src/infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "../src/infrastructure/rekordbox/rekordbox_cue_writer.hpp"

namespace seabass::testing
{

// A copy of the content row `contentId` under the next free id, every
// column as it is, with a copy of its cue table rows (under new cue_ids),
// as an export listing one file under two rows leaves it. The new row's
// content id.
inline std::string copyOneLibraryRow(infrastructure::onelibrary::SqlCipherDb &db, const std::string &contentId)
{
    namespace ol = infrastructure::onelibrary;
    const auto top = [&db](const std::string &sql) {
        ol::SqlCipherStatement select(db, sql);
        return select.step() && !select.columnIsNull(0) ? select.columnInt64(0) : std::int64_t{0};
    };
    const std::string copy = std::to_string(top("SELECT max(content_id) FROM content") + 1);
    const std::string cueIdsFrom = std::to_string(top("SELECT max(cue_id) FROM cue"));
    db.exec("CREATE TEMP TABLE copied AS SELECT * FROM content WHERE content_id = " + contentId);
    db.exec("UPDATE copied SET content_id = " + copy);
    db.exec("INSERT INTO content SELECT * FROM copied");
    db.exec("DROP TABLE copied");
    db.exec("CREATE TEMP TABLE copiedCues AS SELECT * FROM cue WHERE content_id = " + contentId);
    db.exec("UPDATE copiedCues SET content_id = " + copy + ", cue_id = cue_id + " + cueIdsFrom);
    db.exec("INSERT INTO cue SELECT * FROM copiedCues");
    db.exec("DROP TABLE copiedCues");
    return copy;
}

// The same, opened on the stick copy at `stickRoot`.
inline std::string copyOneLibraryRow(const std::string &stickRoot, const std::string &contentId)
{
    namespace ol = infrastructure::onelibrary;
    const std::string db = ol::OneLibraryCueWriter::dbPathFor(stickRoot + "/PIONEER");
    ol::SqlCipherLibrary lib;
    ol::SqlCipherDb conn(lib, db, /*readOnly=*/false);
    conn.exec(ol::oneLibraryKeyPragma(db));
    return copyOneLibraryRow(conn, contentId);
}

// Runs one statement on the stick copy's exportLibrary.db.
inline void execOnOneLibrary(const std::string &stickRoot, const std::string &sql)
{
    namespace ol = infrastructure::onelibrary;
    const std::string db = ol::OneLibraryCueWriter::dbPathFor(stickRoot + "/PIONEER");
    ol::SqlCipherLibrary lib;
    ol::SqlCipherDb conn(lib, db, /*readOnly=*/false);
    conn.exec(ol::oneLibraryKeyPragma(db));
    conn.exec(sql);
}

// A OneLibrary row by its content id with its cues, read from the live
// database and the analysis files it names, past every cache.
inline std::optional<domain::Track> oneLibraryRowWithCues(const std::string &stickRoot, const std::string &contentId)
{
    infrastructure::onelibrary::OneLibraryReader reader(stickRoot + "/PIONEER", infrastructure::ReadFor::Writing);
    for (const domain::Track &row : reader.readTracks()) {
        if (row.sourceId == contentId) {
            std::vector<domain::Track> one{row};
            reader.fillCues(one);
            return one.front();
        }
    }
    return std::nullopt;
}

// A DeviceLibrary row by its id with its cues, read from export.pdb and
// its analysis files.
inline std::optional<domain::Track> deviceLibraryRowWithCues(const std::string &stickRoot, const std::string &rekordboxId)
{
    infrastructure::rekordbox::KaitaiRekordboxReader reader(stickRoot + "/PIONEER");
    for (const domain::Track &row : reader.readTracks()) {
        if (row.sourceId == rekordboxId) {
            std::vector<domain::Track> one{row};
            reader.fillCues(one);
            return one.front();
        }
    }
    return std::nullopt;
}

// Moves the OneLibrary row's cue at `index` by `deltaMs` in the analysis
// file that row names, and in no other: another row of the same file may
// name another one. What a second program does behind a page.
inline bool moveOneLibraryCue(const std::string &stickRoot, const std::string &contentId, int index, double deltaMs)
{
    auto row = oneLibraryRowWithCues(stickRoot, contentId);
    if (!row || index < 0 || index >= static_cast<int>(row->cues.size())) {
        return false;
    }
    row->cues[static_cast<std::size_t>(index)].positionMs += deltaMs;
    infrastructure::rekordbox::RekordboxCueWriter(stickRoot + "/PIONEER").writeCuesToAnalysisFile(row->analysisFile, row->cues);
    return true;
}

// The OneLibrary row naming the DeviceLibrary row's analysis file
// ("shared") and one naming a copy of those files of its own ("own").
struct OneLibraryRowsOfOneFile
{
    std::string shared;  // empty unless a row was added
    std::string own;
};

// Gives the OneLibrary row of the DeviceLibrary row `rekordboxId` an
// analysis file of its own: the row's files copied to a folder of their
// own and the row pointed at the copy, as an export keeping the two
// formats' analysis apart makes it. With `addRow` that row keeps naming
// DeviceLibrary's file and a copy of it (every other column the same)
// names the copy, as an export listing one file under two rows leaves it.
// Until either is written the files hold the same cues. Nothing when the
// two rows did not name one file to start with.
inline std::optional<OneLibraryRowsOfOneFile> giveOneLibraryItsOwnAnalysis(const std::string &stickRoot,
                                                                         const std::string &rekordboxId, bool addRow)
{
    namespace fs = std::filesystem;
    using application::normalizedPathKey;
    const std::string pioneer = stickRoot + "/PIONEER";
    std::optional<domain::Track> deviceRow;
    for (const domain::Track &row : infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readTracks()) {
        if (row.sourceId == rekordboxId) {
            deviceRow = row;
        }
    }
    if (!deviceRow || deviceRow->analysisFile.empty()) {
        return std::nullopt;
    }
    std::optional<domain::Track> oneRow;
    for (const domain::Track &row :
         infrastructure::onelibrary::OneLibraryReader(pioneer, infrastructure::ReadFor::Writing).readTracks()) {
        if (normalizedPathKey(row.filePath) == normalizedPathKey(deviceRow->filePath)) {
            oneRow = row;
        }
    }
    if (!oneRow || normalizedPathKey(oneRow->analysisFile) != normalizedPathKey(deviceRow->analysisFile)) {
        return std::nullopt;
    }
    const std::string dat = "/PIONEER/USBANLZ/P0OW/0000" + rekordboxId + "/ANLZ0000.DAT";
    const fs::path root = pathFromUtf8(stickRoot);
    const fs::path from = (root / pathFromUtf8(deviceRow->analysisFile.substr(1))).parent_path();
    const fs::path to = (root / pathFromUtf8(dat.substr(1))).parent_path();
    fs::create_directories(to);
    for (const char *extension : {"DAT", "EXT", "2EX"}) {
        const fs::path file = from / (std::string("ANLZ0000.") + extension);
        if (fs::exists(file)) {
            fs::copy_file(file, to / file.filename(), fs::copy_options::overwrite_existing);
        }
    }
    std::string own = oneRow->sourceId;
    if (addRow) {
        own = copyOneLibraryRow(stickRoot, oneRow->sourceId);
    }
    execOnOneLibrary(stickRoot, "UPDATE content SET analysisDataFilePath = '" + dat + "' WHERE content_id = " + own);
    const auto moved = oneLibraryRowWithCues(stickRoot, own);
    if (!moved || normalizedPathKey(moved->analysisFile) != normalizedPathKey(dat)) {
        return std::nullopt;
    }
    if (addRow) {
        const auto shared = oneLibraryRowWithCues(stickRoot, oneRow->sourceId);
        if (!shared || normalizedPathKey(shared->analysisFile) != normalizedPathKey(deviceRow->analysisFile)) {
            return std::nullopt;
        }
    }
    return OneLibraryRowsOfOneFile{addRow ? oneRow->sourceId : std::string(), own};
}

// A second OneLibrary row for the file of the row `contentId`, naming the
// same analysis file, its cue table rows copied too. The new row's
// content id, or nothing when the copy does not read back as that.
inline std::optional<std::string> addOneLibraryRowSharingItsFile(const std::string &stickRoot, const std::string &contentId)
{
    const std::string copy = copyOneLibraryRow(stickRoot, contentId);
    const auto original = oneLibraryRowWithCues(stickRoot, contentId);
    const auto added = oneLibraryRowWithCues(stickRoot, copy);
    if (!original || !added || original->analysisFile != added->analysisFile || original->filePath != added->filePath) {
        return std::nullopt;
    }
    return copy;
}

}  // namespace seabass::testing
