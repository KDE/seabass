// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The changes a save applies find a file's rows the way the readers list
// them (#152), on a copy of a real stick (tests/fixtures/anonymized_library).
// The readers accept a stored path that is not in normal form (export.pdb's
// "//Contents/..." or "/Contents/./...", Engine's "../Contents//./...") and
// fold letter case and accents; a change looking the file up by the exact
// bytes of its path found no row for it, and skipped that library or failed.
//
// 1. PdbRowWriter::trackIdsForFile(): every spelling found, the same with
//    and without the row index, and a row the writer adds after the first
//    look is found by the next.
// 2. EngineTrackFileIndex: every spelling found; a row added after the
//    first look is found, a row removed or pointed elsewhere is not, and a
//    row pointed at the file is.
// Then each change at Save, with the file's rows planted in another
// spelling only:
// 3. Add to a playlist: export.pdb and Engine.
// 4. Remove from a playlist: export.pdb and Engine.
// 5. Move in a playlist: export.pdb and Engine.
// 6. Place a run in a playlist: export.pdb and Engine.
// 7. Sync after Rekordbox Export's Engine membership: an add and a remove.
// 8. Removing an Engine track named by an id of such a row: that row
//    alone goes, every other row of both libraries stays.
// 9. Import's rehearsal of an entry for a file on the stick already: the
//    entry is the planted row's.
// 10. export.pdb: a row in the file's exact spelling comes first, before
//     one in another spelling earlier in the table, and is the row Add to
//     a playlist and Import's rehearsal take; with the stick root given
//     through a link (a directory junction on Windows) and the file
//     through its target, no row is found on any platform: the exact
//     spelling is made from the strings, not the filesystem (#180).
// 11. Two files that differ only in letter case, on a filesystem that can
//     hold them (the scratch folder here, when it is case-sensitive, which
//     the test finds out by writing, listing and reading back): each
//     file's rows are its own in both libraries, a row of a third spelling
//     that names nothing on the stick is both files', and Remove from a
//     playlist takes out the one file's entries. Where the filesystem
//     folds case (one file), every row is the file's, and the entries of
//     all of them go.
// 12. The save's Engine lookup is one for every change of the save, and a
//     change rolled back (a damaged row, the save going on) takes it
//     along: a row it added is not found after, nor is the id it had
//     given again to a row stored in a third spelling.
// 13. Delete Tracks of a.mp3 beside A.mp3, with a row of each in every
//     library: where they are two files, only a.mp3's rows go, in all
//     three alike; where the filesystem folds case, every row goes.
// 14. The folders' answer itself: a file made in the other case after the
//     folder was listed is seen, and so is a folder of the other spelling
//     made after the parent was listed (the parent read again at the
//     differing folder name, not only at the file's own); two folders in
//     two spellings are two places and one folder is one; one real folder
//     in another spelling is one place where the filesystem folds case and
//     cannot be answered where it does not; neither spelling listed, and
//     relative paths, cannot be answered. A folder whose modification time
//     stands still from before the listing is not listed again for a
//     question about it, and the first question lists it once; one whose
//     time moved, or whose time is not clearly older than the listing's
//     own wall-clock time (a file made in the same timestamp tick leaves
//     it equal), is listed again (#172).
// 15. The exact spelling is the caller's, never the filesystem's (#180):
//     a file asked for through a link to a folder on the stick has the row
//     in that spelling, alone, and not the row in its target's spelling
//     first, in export.pdb and in OneLibrary, and a OneLibrary row pointed
//     at it stores that spelling. Through std::filesystem::relative() the
//     target's spelling came first, as on Windows under MSVC the disk's
//     letter case did in section 11 (a.mp3 asked for, A.mp3 on disk); a
//     link shows the same on every platform.
//
// Analyse again and Restore original analysis at Save are in
// original_analysis_restore_test (case 12). Copy Analysis calls the Engine
// lookup only for a row its save made, which createEngineTrack() stores in
// the reader's own spelling. Adding an Engine track, and Import's Engine
// row, read the new row back by the same lookup. createEngineTrack()
// refuses a second row of a file whose relative path has the same key
// before that; a row stored by an absolute path or another join is not
// caught there, and the read-back then finds two rows and fails the change,
// which the save puts back.

#include <QString>
#include <QStringList>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include <djinterop/djinterop.hpp>

#include "application/path_key.hpp"
#include "application/use_cases/sync_libraries.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/delete_tracks_change.hpp"
#include "gui/edit/changes/engine_membership_change.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/changes/remove_engine_track_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/file_clock.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "engine_change_fixture.hpp"
#include "folder_link.hpp"
#include "scratch_path.hpp"

#include <sqlite3.h>

// Last, so its macros meet none of the headers above.
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>

#include <cstddef>
#include <cstring>
#endif

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;
using infrastructure::rekordbox::PdbRowWriter;

namespace
{

const QStringList Both{QStringLiteral("rekordbox"), QStringLiteral("engine")};

[[noreturn]] void fail(const std::string &why)
{
    std::cerr << "keyed_row_lookup_test: " << why << "\n";
    std::exit(1);
}

void require(bool ok, const std::string &why)
{
    if (!ok) {
        fail(why);
    }
}

std::string listed(const std::vector<std::int64_t> &ids)
{
    std::string out = "{";
    for (const auto id : ids) {
        out += (out.size() > 1 ? ", " : "") + std::to_string(id);
    }
    return out + "}";
}

struct Stick
{
    testing::EngineChangeStick at;
    std::string pdbFile;

    QString pioneer() const { return at.pioneerPath(); }
    QString engine() const { return at.enginePath(); }
    std::string pioneerUtf8() const { return pathToUtf8(at.pioneer); }
    // The file `relative` (under the stick root) as a reader spells it.
    std::string file(const std::string &relative) const { return pathToUtf8(at.root / pathFromUtf8(relative)); }
};

// A track row in export.pdb whose file_path is `stored` exactly: made under
// a placeholder as long, then pointed at `stored`. Returns its id.
uint32_t plantPdbRow(const Stick &stick, const std::string &stored)
{
    // The same file name (setTrackFilePath writes it in place), in a
    // folder of its own as long as the stored one's.
    static int planted = 0;
    const std::string filename = stored.substr(stored.find_last_of('/') + 1);
    const std::string head = "/Contents/P" + std::to_string(planted++);
    require(stored.size() >= head.size() + 1 + filename.size(), "a stored path as long as its placeholder's parts");
    const std::string placeholder = head + std::string(stored.size() - head.size() - 1 - filename.size(), 'x') + "/" + filename;
    PdbRowWriter rows(stick.pdbFile);
    PdbRowWriter::NewTrack track;
    track.pathOnStick = placeholder;
    track.title = "Spelled " + stored;
    track.date = "2026-11-29";
    const uint32_t id = rows.addTrack(track);
    std::string refusal;
    require(rows.setTrackFilePath(id, filename, stored, &refusal), "planting " + stored + ": " + refusal);
    require(rows.commit(), "export.pdb written");
    return id;
}

std::optional<uint32_t> pdbPlaylistId(const Stick &stick, const std::string &name)
{
    for (const auto &node : PdbRowWriter(stick.pdbFile).playlistTree()) {
        if (node.name == name && node.parentId == 0) {
            return node.id;
        }
    }
    return std::nullopt;
}

void pdbPlaylist(const Stick &stick, const std::string &name, const std::vector<uint32_t> &tracks)
{
    PdbRowWriter rows(stick.pdbFile);
    const uint32_t id = rows.createPlaylist(0, name, false);
    if (!tracks.empty()) {
        rows.appendPlaylistEntries(id, tracks);
    }
    require(rows.commit(), "export.pdb written");
}

std::vector<uint32_t> pdbEntries(const Stick &stick, const std::string &name)
{
    const auto id = pdbPlaylistId(stick, name);
    require(id.has_value(), "export.pdb has " + name);
    return PdbRowWriter(stick.pdbFile).playlistTrackIds(*id);
}

void sql(const std::string &file, const std::string &statement)
{
    sqlite3 *db = nullptr;
    require(sqlite3_open_v2(file.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK, "open " + file);
    char *error = nullptr;
    const int rc = sqlite3_exec(db, statement.c_str(), nullptr, nullptr, &error);
    const std::string why = error ? error : "";
    sqlite3_free(error);
    sqlite3_close(db);
    require(rc == SQLITE_OK, statement + ": " + why);
}

std::string quoted(const std::string &text)
{
    std::string out = "'";
    for (const char c : text) {
        out += c == '\'' ? std::string("''") : std::string(1, c);
    }
    return out + "'";
}

// An Engine track whose Track.path is `stored` exactly.
std::int64_t plantEngineRow(const Stick &stick, const std::string &stored)
{
    std::int64_t id = 0;
    {
        auto db = djinterop::engine::load_database(stick.at.engineUtf8());
        djinterop::track_snapshot s;
        s.relative_path = "../Contents/Placeholder/" + std::to_string(db.tracks().size()) + ".mp3";
        id = db.create_track(s).id();
    }
    sql(stick.at.db, "UPDATE Track SET path = " + quoted(stored) + " WHERE id = " + std::to_string(id));
    return id;
}

// An Engine playlist at the top level holding `tracks` in order.
void enginePlaylist(const Stick &stick, const std::string &name, const std::vector<std::int64_t> &tracks)
{
    auto db = djinterop::engine::load_database(stick.at.engineUtf8());
    auto list = db.create_root_playlist(name);
    for (const std::int64_t id : tracks) {
        const auto track = db.track_by_id(id);
        require(track.has_value(), "Engine has track " + std::to_string(id));
        list.add_track_back(*track);
    }
}

std::vector<std::int64_t> engineEntries(const Stick &stick, const std::string &name)
{
    namespace engine = infrastructure::engine;
    return engine::engineTrackIdsInPlaylistById(
        stick.at.engineUtf8(), engine::resolveEnginePlaylistId(stick.at.engineUtf8(), std::vector<std::string>{name}));
}

SaveLoopResult save(const Stick &stick, const std::vector<std::shared_ptr<PendingChange>> &changes)
{
    application::CancellationToken token;
    SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, stick.pioneer(), stick.engine());
    return runSaveLoop(changes, ctx);
}

void requireLanded(const SaveLoopResult &result, const std::string &what)
{
    if (!result.error.isEmpty()) {
        fail(what + ": the save failed: " + result.error.toStdString());
    }
    require(result.skippedIds.isEmpty(), what + ": the change was applied, not skipped");
}

// A file of the stick's with export.pdb and Engine rows planted in another
// spelling only: "Contents/Keyed/<name>.mp3", stored in export.pdb as
// "//Contents/Keyed/<name>.mp3" and in Engine as "../Contents//Keyed/./<name>.mp3".
struct Planted
{
    std::string file;
    uint32_t pdbId = 0;
    std::int64_t engineId = 0;
};
Planted plant(const Stick &stick, const std::string &name)
{
    Planted p;
    p.file = stick.file("Contents/Keyed/" + name + ".mp3");
    p.pdbId = plantPdbRow(stick, "//Contents/Keyed/" + name + ".mp3");
    p.engineId = plantEngineRow(stick, "../Contents//Keyed/./" + name + ".mp3");
    return p;
}

// One track of the fixture's in each library, to stand beside a planted one.
uint32_t anyPdbTrack(const Stick &stick)
{
    const auto rows = PdbRowWriter(stick.pdbFile).trackFilePaths();
    require(!rows.empty(), "export.pdb has tracks");
    return rows.front().first;
}
std::int64_t anyEngineTrack(const Stick &stick)
{
    const auto tracks = djinterop::engine::load_database(stick.at.engineUtf8()).tracks();
    require(!tracks.empty(), "Engine has tracks");
    return tracks.front().id();
}

std::set<std::int64_t> engineTrackIds(const Stick &stick)
{
    std::set<std::int64_t> ids;
    for (const auto &t : djinterop::engine::load_database(stick.at.engineUtf8()).tracks()) {
        ids.insert(t.id());
    }
    return ids;
}

std::set<uint32_t> pdbTrackIds(const Stick &stick)
{
    std::set<uint32_t> ids;
    for (const auto &row : PdbRowWriter(stick.pdbFile).trackFilePaths()) {
        ids.insert(row.first);
    }
    return ids;
}

// Whether `folder` (made here) holds "A.mp3" and "a.mp3" as two files:
// both written with their own bytes, then the folder listed and both read
// back. Two names listed and each file its own bytes is two files; one name
// listed and both reading the second's bytes is one file under both names
// (a filesystem that folds case). Anything else fails the test.
bool holdsTwoFiles(const fs::path &folder, const std::string &section)
{
    fs::create_directories(folder);
    std::ofstream(folder / "A.mp3", std::ios::binary) << "the upper case file";
    std::ofstream(folder / "a.mp3", std::ios::binary) << "the lower case file";
    std::set<std::string> listed;
    for (const auto &entry : fs::directory_iterator(folder)) {
        listed.insert(pathToUtf8(entry.path().filename()));
    }
    const auto bytesOf = [](const fs::path &file) {
        std::ifstream in(file, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    };
    const std::string upper = bytesOf(folder / "A.mp3");
    const std::string lower = bytesOf(folder / "a.mp3");
    const bool two = listed.count("A.mp3") && listed.count("a.mp3") && upper == "the upper case file"
                     && lower == "the lower case file";
    const bool one = listed.size() == 1 && upper == "the lower case file" && lower == "the lower case file";
    require(two || one, section + ": the scratch folder holds two files or one, nothing in between");
    std::cout << "keyed_row_lookup_test: " << section << ": the scratch folder "
              << (two ? "holds two files that differ only in case" : "folds case: one file") << "\n";
    return two;
}

#if defined(_WIN32)
// `code` taken from GetLastError() before anything else is called, which
// could change it.
std::string windowsError(const std::string &what, DWORD code)
{
    return what + " failed, Windows error " + std::to_string(code);
}

// The head of a mount-point REPARSE_DATA_BUFFER, as documented for
// FSCTL_SET_REPARSE_POINT. The SDK's own struct is in the driver kit's
// ntifs.h, which a MinGW or MSVC user-mode build cannot count on. The two
// names follow it in PathBuffer, each ended by a NUL the lengths leave out.
struct MountPointHead
{
    DWORD reparseTag;
    WORD reparseDataLength;
    WORD reserved;
    WORD substituteNameOffset;
    WORD substituteNameLength;
    WORD printNameOffset;
    WORD printNameLength;
};
static_assert(sizeof(MountPointHead) == 16 && offsetof(MountPointHead, substituteNameOffset) == 8,
              "the documented mount-point layout");
// The part of the head reparseDataLength does not count.
constexpr std::size_t ReparseHeaderBytes = 8;
#endif

// Makes `link` a link to the folder `target`: a symbolic link where the
// system lets anyone make one, a directory junction on Windows, which
// makes a symbolic link only for a user with a right CI cannot count on
// and a junction for anyone. Returns why it could not, or nothing.
std::string linkFolder(const fs::path &target, const fs::path &link)
{
#if defined(_WIN32)
    // The target as the system names it: absolute, backslashes, no
    // "\\?\" (the "\??\" below takes its place) and no trailing separator
    // unless it is a drive's root, which needs it.
    std::wstring plain = fs::absolute(target).make_preferred().wstring();
    if (plain.rfind(L"\\\\?\\", 0) == 0) {
        plain.erase(0, 4);
    }
    while (plain.size() > 3 && plain.back() == L'\\') {
        plain.pop_back();
    }
    const std::wstring substitute = L"\\??\\" + plain;
    const std::size_t substituteBytes = substitute.size() * sizeof(wchar_t);
    const std::size_t printBytes = plain.size() * sizeof(wchar_t);
    // Both names and their NULs after the four offset and length fields.
    const std::size_t dataBytes = 4 * sizeof(WORD) + substituteBytes + sizeof(wchar_t) + printBytes + sizeof(wchar_t);
    if (ReparseHeaderBytes + dataBytes > MAXIMUM_REPARSE_DATA_BUFFER_SIZE) {
        return "the junction's target is too long for its reparse data";
    }
    MountPointHead head{};
    head.reparseTag = IO_REPARSE_TAG_MOUNT_POINT;
    head.reparseDataLength = static_cast<WORD>(dataBytes);
    head.substituteNameOffset = 0;
    head.substituteNameLength = static_cast<WORD>(substituteBytes);
    head.printNameOffset = static_cast<WORD>(substituteBytes + sizeof(wchar_t));
    head.printNameLength = static_cast<WORD>(printBytes);
    std::vector<unsigned char> buffer(ReparseHeaderBytes + dataBytes, 0);
    std::memcpy(buffer.data(), &head, sizeof head);
    std::memcpy(buffer.data() + sizeof head, substitute.c_str(), substituteBytes);
    std::memcpy(buffer.data() + sizeof head + head.printNameOffset, plain.c_str(), printBytes);

    std::error_code ec;
    if (!fs::create_directory(link, ec) || ec) {
        return "making the junction's folder " + pathToUtf8(link) + ": " + (ec ? ec.message() : "it is there already");
    }
    const HANDLE folder = ::CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (folder == INVALID_HANDLE_VALUE) {
        const DWORD code = ::GetLastError();
        const std::string why = windowsError("opening the junction's folder", code);
        ::RemoveDirectoryW(link.c_str());
        return why;
    }
    DWORD returned = 0;
    const BOOL set = ::DeviceIoControl(folder, FSCTL_SET_REPARSE_POINT, buffer.data(), static_cast<DWORD>(buffer.size()),
                                       nullptr, 0, &returned, nullptr);
    const DWORD code = set ? 0 : ::GetLastError();
    const std::string why = set ? std::string() : windowsError("FSCTL_SET_REPARSE_POINT", code);
    ::CloseHandle(folder);
    if (!set) {
        ::RemoveDirectoryW(link.c_str());
    }
    return why;
#else
    std::error_code ec;
    fs::create_directory_symlink(target, link, ec);
    return ec ? "making the link " + pathToUtf8(link) + ": " + ec.message() : std::string();
#endif
}

// Takes away the link itself, never what it points at. A junction is
// removed as the empty folder it is to RemoveDirectoryW; std::filesystem
// is not asked, because libstdc++ on Windows does not know a junction for
// a link and a recursive remove would go through it into the stick.
std::string unlinkFolder(const fs::path &link)
{
#if defined(_WIN32)
    if (::RemoveDirectoryW(link.c_str())) {
        return {};
    }
    const DWORD code = ::GetLastError();
    return windowsError("removing the junction " + pathToUtf8(link), code);
#else
    std::error_code ec;
    fs::remove(link, ec);
    return ec ? "removing the link " + pathToUtf8(link) + ": " + ec.message() : std::string();
#endif
}

// A change that looks a file up through the save's shared Engine lookup,
// having first added a row stored as `stored` when that is not empty, and
// then lands, or fails as a damaged Engine row does: the save puts back
// what it wrote and goes on (#107).
class EngineLookupProbe : public PendingChange
{
public:
    EngineLookupProbe(QString engine, std::string name, std::string file, std::string stored, bool fails)
        : m_engine(std::move(engine)), m_name(std::move(name)), m_file(std::move(file)), m_stored(std::move(stored)),
          m_fails(fails)
    {
    }
    QString id() const override { return QStringLiteral("test:engine-lookup:") + QString::fromStdString(m_name); }
    QString description() const override { return QString::fromStdString(m_name); }
    QString unit() const override { return QStringLiteral("probes"); }
    QStringList formatsTouched() const override { return {QStringLiteral("engine")}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        return {{FormatWriteSession::databaseFileFor("engine", m_engine.toStdString()), "probe"}};
    }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        FormatWriteSession &session = sharedFormatWriteSession(ctx, "engine", m_engine.toStdString(), 0, "probe");
        index = &sharedEngineTrackFiles(ctx, session);
        if (!m_stored.empty()) {
            {
                auto db = djinterop::engine::load_database(session.writeRoot());
                djinterop::track_snapshot s;
                s.relative_path = "../Contents/Placeholder/probe-" + m_name + ".mp3";
                row = db.create_track(s).id();
            }
            sql(FormatWriteSession::databaseFileFor("engine", session.writeRoot()),
                "UPDATE Track SET path = " + ::quoted(m_stored) + " WHERE id = " + std::to_string(row));
        }
        found = index->idsForFile(m_file);
        if (m_fails) {
            throw infrastructure::engine::DamagedEngineRowError("the probe meets a damaged row");
        }
        return ChangeOutcome::success();
    }

    infrastructure::engine::EngineTrackFileIndex *index = nullptr;
    std::int64_t row = 0;
    std::vector<std::int64_t> found;

private:
    QString m_engine;
    std::string m_name;
    std::string m_file;
    std::string m_stored;
    bool m_fails = false;
};

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: keyed_row_lookup_test <anonymized_library dir> [section]\n";
        return 2;
    }
    testing::sandboxSeabassHome(testing::scratchRoot() / "keyed_row_lookup_home");
    Stick stick{testing::makeEngineChangeStick(pathFromUtf8(argv[1]), "keyed_row_lookup"), {}};
    stick.pdbFile = pathToUtf8(stick.at.pioneer / "rekordbox" / "export.pdb");
    // One section alone when named, to see each fail on its own.
    const int only = argc > 2 ? std::atoi(argv[2]) : 0;
    const auto run = [&](int section) { return only == 0 || only == section; };

    // 1. export.pdb's lookup.
    if (run(1)) {
        const uint32_t slashes = plantPdbRow(stick, "//Contents/Spell/p1.mp3");
        const uint32_t dot = plantPdbRow(stick, "/Contents/./Spell/p2.mp3");
        const uint32_t letterCase = plantPdbRow(stick, "/contents/SPELL/P3.mp3");
        for (const bool indexed : {true, false}) {
            PdbRowWriter rows(stick.pdbFile);
            rows.setIndexedForTesting(indexed);
            const std::string how = indexed ? " (indexed)" : " (walked)";
            require(rows.trackIdsForFile(stick.pioneerUtf8(), stick.file("Contents/Spell/p1.mp3")) == std::vector<uint32_t>{slashes},
                    "1: \"//Contents/...\" is the file" + how);
            require(rows.trackIdsForFile(stick.pioneerUtf8(), stick.file("Contents/Spell/p2.mp3")) == std::vector<uint32_t>{dot},
                    "1: \"/Contents/./...\" is the file" + how);
            require(rows.trackIdsForFile(stick.pioneerUtf8(), stick.file("Contents/Spell/p3.mp3")) == std::vector<uint32_t>{letterCase},
                    "1: another letter case is the file" + how);
            require(rows.trackIdsForFile(stick.pioneerUtf8(), stick.file("Contents/Spell/p4.mp3")).empty(),
                    "1: a file with no row has none" + how);
        }
        // A row the writer adds after its first look, found by the next;
        // a row it removes, not.
        PdbRowWriter rows(stick.pdbFile);
        const std::string p1 = stick.file("Contents/Spell/p1.mp3");
        const std::string p5 = stick.file("Contents/Spell/p5.mp3");
        require(rows.trackIdsForFile(stick.pioneerUtf8(), p5).empty(), "1: no row before the add");
        PdbRowWriter::NewTrack track;
        track.pathOnStick = "/Contents/Spell/P5.mp3";
        track.title = "Added after the look";
        track.date = "2026-11-29";
        const uint32_t added = rows.addTrack(track);
        require(rows.trackIdsForFile(stick.pioneerUtf8(), p5) == std::vector<uint32_t>{added},
                "1: a row added after the first look is found");
        require(rows.removeTrack(slashes), "1: a row removed");
        require(rows.trackIdsForFile(stick.pioneerUtf8(), p1).empty(), "1: a removed row is not found");
        // Not committed: export.pdb keeps what was planted.
    }

    // 2. Engine's lookup.
    if (run(2)) {
        const std::string engine = stick.at.engineUtf8();
        const std::int64_t odd = plantEngineRow(stick, "../Contents//Spell/./e1.mp3");
        const std::string e1 = stick.file("Contents/Spell/e1.mp3");
        const std::string e2 = stick.file("Contents/Spell/e2.mp3");
        infrastructure::engine::EngineTrackFileIndex index(engine, engine);
        require(index.idsForFile(e1) == std::vector<std::int64_t>{odd}, "2: \"../Contents//Spell/./...\" is the file, not "
                                                                            + listed(index.idsForFile(e1)));
        const std::int64_t later = plantEngineRow(stick, "../contents/SPELL/E1.mp3");
        require(index.idsForFile(e1) == std::vector<std::int64_t>({odd, later}),
                "2: a row added after the first look is found, not " + listed(index.idsForFile(e1)));
        sql(stick.at.db, "DELETE FROM Track WHERE id = " + std::to_string(odd));
        require(index.idsForFile(e1) == std::vector<std::int64_t>{later}, "2: a removed row is not found, not "
                                                                                + listed(index.idsForFile(e1)));
        // Pointed at another file in place: gone from this one, found for that one.
        sql(stick.at.db, "UPDATE Track SET path = '../Contents/Spell/e2.mp3' WHERE id = " + std::to_string(later));
        require(index.idsForFile(e1).empty(), "2: a row pointed elsewhere is not the file's any more");
        require(index.idsForFile(e2) == std::vector<std::int64_t>{later}, "2: a row pointed at a file is found for it");
        sql(stick.at.db, "DELETE FROM Track WHERE id = " + std::to_string(later));
    }

    const uint32_t otherPdb = anyPdbTrack(stick);
    const std::int64_t otherEngine = anyEngineTrack(stick);

    // 3. Add to a playlist.
    if (run(3)) {
        const Planted p = plant(stick, "add");
        pdbPlaylist(stick, "Keyed Add", {});
        enginePlaylist(stick, "Keyed Add", {});
        requireLanded(save(stick, {std::make_shared<AddToPlaylistChange>(stick.pioneer(), stick.engine(), "Keyed Add", p.file,
                                                                         QStringLiteral("add"), Both)}),
                      "3");
        require(pdbEntries(stick, "Keyed Add") == std::vector<uint32_t>{p.pdbId}, "3: export.pdb's row added");
        require(engineEntries(stick, "Keyed Add") == std::vector<std::int64_t>{p.engineId},
                "3: Engine's row added, not " + listed(engineEntries(stick, "Keyed Add")));
    }

    // 4. Remove from a playlist.
    if (run(4)) {
        const Planted p = plant(stick, "remove");
        pdbPlaylist(stick, "Keyed Remove", {otherPdb, p.pdbId});
        enginePlaylist(stick, "Keyed Remove", {otherEngine, p.engineId});
        requireLanded(save(stick, {std::make_shared<RemoveFromPlaylistChange>(stick.pioneer(), stick.engine(), "Keyed Remove",
                                                                              p.file, QStringLiteral("remove"), Both)}),
                      "4");
        require(pdbEntries(stick, "Keyed Remove") == std::vector<uint32_t>{otherPdb}, "4: export.pdb's entry taken out");
        require(engineEntries(stick, "Keyed Remove") == std::vector<std::int64_t>{otherEngine},
                "4: Engine's entry taken out, not " + listed(engineEntries(stick, "Keyed Remove")));
    }

    // 5. Move in a playlist.
    if (run(5)) {
        const Planted p = plant(stick, "move");
        pdbPlaylist(stick, "Keyed Move", {otherPdb, p.pdbId});
        enginePlaylist(stick, "Keyed Move", {otherEngine, p.engineId});
        requireLanded(save(stick, {std::make_shared<MoveInPlaylistChange>(stick.pioneer(), stick.engine(), "Keyed Move", p.file,
                                                                          QStringLiteral("move"), 0, Both)}),
                      "5");
        require(pdbEntries(stick, "Keyed Move") == std::vector<uint32_t>({p.pdbId, otherPdb}), "5: export.pdb's entry moved");
        require(engineEntries(stick, "Keyed Move") == std::vector<std::int64_t>({p.engineId, otherEngine}),
                "5: Engine's entry moved, not " + listed(engineEntries(stick, "Keyed Move")));
    }

    // 6. Place a run in a playlist.
    if (run(6)) {
        const Planted p = plant(stick, "place");
        pdbPlaylist(stick, "Keyed Place", {otherPdb, p.pdbId});
        enginePlaylist(stick, "Keyed Place", {otherEngine, p.engineId});
        requireLanded(save(stick, {std::make_shared<PlaceInPlaylistChange>(stick.pioneer(), stick.engine(), "Keyed Place",
                                                                           std::vector<std::string>{p.file}, 0, Both)}),
                      "6");
        require(pdbEntries(stick, "Keyed Place") == std::vector<uint32_t>({p.pdbId, otherPdb}), "6: export.pdb's entry placed");
        require(engineEntries(stick, "Keyed Place") == std::vector<std::int64_t>({p.engineId, otherEngine}),
                "6: Engine's entry placed, not " + listed(engineEntries(stick, "Keyed Place")));
    }

    // 7. Sync after Rekordbox Export: Engine's membership.
    if (run(7)) {
        const Planted in = plant(stick, "member-add");
        const Planted out = plant(stick, "member-remove");
        enginePlaylist(stick, "Keyed Member", {otherEngine, out.engineId});
        EngineMembershipChange::Add add{in.file, std::nullopt, "member add"};
        EngineMembershipChange::Remove remove{std::to_string(out.engineId), out.file, "member remove"};
        const auto result = save(stick, {std::make_shared<EngineMembershipChange>(stick.engine(), "Keyed Member",
                                                                                 std::vector{add}, std::vector{remove}, 1)});
        requireLanded(result, "7");
        require(engineEntries(stick, "Keyed Member") == std::vector<std::int64_t>({in.engineId, otherEngine}),
                "7: the row added first and the other taken out, not " + listed(engineEntries(stick, "Keyed Member")));
    }

    // 8. Removing an Engine track by an id of a row in another spelling.
    if (run(8)) {
        const Planted p = plant(stick, "engine-remove");
        domain::Track row;
        row.format = "engine";
        row.sourceId = std::to_string(p.engineId);
        row.filePath = p.file;
        row.title = "engine remove";
        std::set<std::int64_t> engineBefore = engineTrackIds(stick);
        const std::set<uint32_t> pdbBefore = pdbTrackIds(stick);
        requireLanded(save(stick, {std::make_shared<RemoveEngineTrackChange>(stick.engine(), row, 1)}), "8");
        require(!djinterop::engine::load_database(stick.at.engineUtf8()).track_by_id(p.engineId).has_value(),
                "8: the row is gone");
        engineBefore.erase(p.engineId);
        require(engineTrackIds(stick) == engineBefore, "8: every other Engine row stays");
        require(pdbTrackIds(stick) == pdbBefore, "8: export.pdb's rows stay, the planted one with them");
    }

    // 9. Import's rehearsal of an entry for a file on the stick already.
    if (run(9)) {
        const Planted p = plant(stick, "rehearsed");
        ImportRehearsal rehearsal(stick.pioneer());
        require(rehearsal.usePlaylist("Keyed Rehearsal", true).empty(), "9: the rehearsal has its playlist");
        const std::string why = rehearsal.enter(stick.pioneer(), p.file);
        require(why.empty(), "9: the entry is rehearsed, not refused: " + why);
        require(rehearsal.enteredForTesting() == std::vector<uint32_t>{p.pdbId}, "9: the entry is the planted row's");
    }

    // 10. export.pdb: the exact spelling first; a link to the stick.
    if (run(10)) {
        const std::string file = stick.file("Contents/Order/o.mp3");
        const uint32_t odd = plantPdbRow(stick, "//Contents/Order/o.mp3");
        const uint32_t exact = plantPdbRow(stick, "/Contents/Order/o.mp3");
        for (const bool indexed : {true, false}) {
            PdbRowWriter rows(stick.pdbFile);
            rows.setIndexedForTesting(indexed);
            const auto ids = rows.trackIdsForFile(stick.pioneerUtf8(), file);
            require(ids == std::vector<uint32_t>({exact, odd}),
                    std::string("10: the exact spelling first, then the other") + (indexed ? " (indexed)" : " (walked)"));
        }
        pdbPlaylist(stick, "Keyed Order", {});
        requireLanded(save(stick, {std::make_shared<AddToPlaylistChange>(stick.pioneer(), stick.engine(), "Keyed Order", file,
                                                                         QStringLiteral("order"),
                                                                         QStringList{QStringLiteral("rekordbox")})}),
                      "10");
        require(pdbEntries(stick, "Keyed Order") == std::vector<uint32_t>{exact}, "10: the entry is the exact row's");
        ImportRehearsal rehearsal(stick.pioneer());
        require(rehearsal.usePlaylist("Keyed Order Rehearsal", true).empty(), "10: the rehearsal has its playlist");
        require(rehearsal.enter(stick.pioneer(), file).empty(), "10: the entry is rehearsed");
        require(rehearsal.enteredForTesting() == std::vector<uint32_t>{exact}, "10: the rehearsed entry is the exact row's");

        // The stick root given through a link (a junction on Windows), the
        // file through its target: the file is not below the root as the two
        // are spelled, so it has no exact spelling, and the key of the row
        // joined to the link is not the file's. No row, on every platform
        // (#180). The exact spelling went through fs::relative() before,
        // whose weakly_canonical() resolved the link under MSVC and on POSIX
        // and found the row, and did not under MinGW, whose libstdc++ takes
        // a junction for a plain folder; it also gave MSVC the disk's letter
        // case (section 11). No caller hands over a root and a file spelled
        // through two links: both come from one stick root.
        if (testing::diskHoldsNoLinks(testing::scratchRoot())) {
            std::cout << "case 10: the stick root given through a link NOT CHECKED here: this disk holds no links\n";
        } else {
            const uint32_t linked = plantPdbRow(stick, "/Contents/Order/linked.mp3");
            const fs::path link = testing::scratchRoot() / "keyed_row_lookup_link";
            unlinkFolder(link);  // One left by an earlier process of this pid, if any.
            const std::string notLinked = linkFolder(stick.at.root, link);
            require(notLinked.empty(), "10: a link to the stick root: " + notLinked);
            std::error_code resolvedEc;
            const std::string resolved = pathToUtf8(fs::weakly_canonical(link, resolvedEc));
            const std::string throughLink = pathToUtf8(link / "PIONEER");
            std::vector<std::vector<uint32_t>> found;
            for (const bool indexed : {true, false}) {
                PdbRowWriter rows(stick.pdbFile);
                rows.setIndexedForTesting(indexed);
                found.push_back(rows.trackIdsForFile(throughLink, stick.file("Contents/Order/linked.mp3")));
            }
            // The link goes before any check can fail, so the scratch tree's
            // removal at exit never meets it.
            const std::string notUnlinked = unlinkFolder(link);
            require(notUnlinked.empty(), "10: " + notUnlinked);
            for (std::size_t i = 0; i < found.size(); ++i) {
                const std::vector<std::int64_t> ids(found[i].begin(), found[i].end());
                require(found[i].empty(), std::string("10: with the stick root given through a link, no row is found")
                                              + (i == 0 ? " (indexed)" : " (walked)") + ", not " + listed(ids)
                                              + " (row " + std::to_string(linked) + " is the target's); the link resolves to "
                                              + (resolvedEc ? resolvedEc.message() : resolved));
            }
        }
    }

    // 11. Two files that differ only in letter case.
    if (run(11)) {
        const fs::path folder = stick.at.root / "Contents" / "CaseSpelled";
        const bool twoFiles = holdsTwoFiles(folder, "11");
        const std::string upperFile = stick.file("Contents/CaseSpelled/A.mp3");
        const std::string lowerFile = stick.file("Contents/CaseSpelled/a.mp3");
        const uint32_t upper = plantPdbRow(stick, "/Contents/CaseSpelled/A.mp3");
        const uint32_t lower = plantPdbRow(stick, "/Contents/CaseSpelled/a.mp3");
        // A spelling that names nothing on a case-sensitive stick: the key
        // decides, and it is both files'.
        const uint32_t third = plantPdbRow(stick, "/CONTENTS/CaseSpelled/A.mp3");
        const std::int64_t upperE = plantEngineRow(stick, "../Contents/CaseSpelled/A.mp3");
        const std::int64_t lowerE = plantEngineRow(stick, "../Contents/CaseSpelled/a.mp3");
        const std::int64_t thirdE = plantEngineRow(stick, "../CONTENTS/CaseSpelled/A.mp3");
        const std::string how = twoFiles ? " (two files)" : " (one file)";
        for (const bool indexed : {true, false}) {
            PdbRowWriter rows(stick.pdbFile);
            rows.setIndexedForTesting(indexed);
            const std::string walked = indexed ? " indexed" : " walked";
            require(rows.trackIdsForFile(stick.pioneerUtf8(), upperFile)
                        == (twoFiles ? std::vector<uint32_t>({upper, third}) : std::vector<uint32_t>({upper, lower, third})),
                    "11: export.pdb's rows of A.mp3" + how + walked);
            require(rows.trackIdsForFile(stick.pioneerUtf8(), lowerFile)
                        == (twoFiles ? std::vector<uint32_t>({lower, third}) : std::vector<uint32_t>({lower, upper, third})),
                    "11: export.pdb's rows of a.mp3" + how + walked);
        }
        infrastructure::engine::EngineTrackFileIndex index(stick.at.engineUtf8(), stick.at.engineUtf8());
        const auto engineSorted = [](std::vector<std::int64_t> ids) {
            std::sort(ids.begin(), ids.end());
            return ids;
        };
        require(index.idsForFile(upperFile)
                    == engineSorted(twoFiles ? std::vector<std::int64_t>{upperE, thirdE}
                                             : std::vector<std::int64_t>{upperE, lowerE, thirdE}),
                "11: Engine's rows of A.mp3" + how + ", not " + listed(index.idsForFile(upperFile)));
        require(index.idsForFile(lowerFile)
                    == engineSorted(twoFiles ? std::vector<std::int64_t>{lowerE, thirdE}
                                             : std::vector<std::int64_t>{upperE, lowerE, thirdE}),
                "11: Engine's rows of a.mp3" + how + ", not " + listed(index.idsForFile(lowerFile)));

        // The folders' answer itself, and in two separator forms.
        infrastructure::paths::FolderNames folders;
        require(infrastructure::paths::sameFileOnStick(upperFile, lowerFile, folders) == std::optional<bool>(!twoFiles),
                "11: the folders say " + std::string(twoFiles ? "two files" : "one file"));
        require(!infrastructure::paths::sameFileOnStick(upperFile, stick.file("Contents/CaseSpelled/b.mp3"), folders),
                "11: a spelling that names nothing cannot be answered");
        require(infrastructure::paths::spelledAlike(upperFile, pathToUtf8(pathFromUtf8(upperFile).make_preferred())),
                "11: one path in either separator form is one spelling");

        // At Save: a.mp3 taken out of a playlist holding both files.
        pdbPlaylist(stick, "Keyed Case", {otherPdb, upper, lower});
        enginePlaylist(stick, "Keyed Case", {otherEngine, upperE, lowerE});
        requireLanded(save(stick, {std::make_shared<RemoveFromPlaylistChange>(stick.pioneer(), stick.engine(), "Keyed Case",
                                                                              lowerFile, QStringLiteral("a"), Both)}),
                      "11");
        require(pdbEntries(stick, "Keyed Case")
                    == (twoFiles ? std::vector<uint32_t>({otherPdb, upper}) : std::vector<uint32_t>{otherPdb}),
                "11: export.pdb's entries of a.mp3 taken out" + how);
        require(engineEntries(stick, "Keyed Case")
                    == (twoFiles ? std::vector<std::int64_t>({otherEngine, upperE}) : std::vector<std::int64_t>{otherEngine}),
                "11: Engine's entries of a.mp3 taken out" + how + ", not " + listed(engineEntries(stick, "Keyed Case")));
    }

    // 12. The save's Engine lookup: shared, and gone with a rolled-back change.
    if (run(12)) {
        const std::string rolled = stick.file("Contents/Keyed/rolled.mp3");
        const std::string other = stick.file("Contents/Keyed/other.mp3");
        auto first = std::make_shared<EngineLookupProbe>(stick.engine(), "first", other, "", false);
        auto second = std::make_shared<EngineLookupProbe>(stick.engine(), "second", other, "", false);
        auto back = std::make_shared<EngineLookupProbe>(stick.engine(), "back", rolled, "../Contents/Keyed/rolled.mp3", true);
        auto after = std::make_shared<EngineLookupProbe>(stick.engine(), "after", other, "../Contents//Keyed/./other.mp3", false);
        application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, stick.pioneer(), stick.engine());
        const SaveLoopResult result = runSaveLoop({first, second, back, after}, ctx);
        if (!result.error.isEmpty()) {
            fail("12: the save failed: " + result.error.toStdString());
        }
        require(result.damagedRowIds == QStringList{back->id()}, "12: the change met a damaged row and was put back");
        require(first->index != nullptr && first->index == second->index, "12: two changes ask one lookup");
        require(back->found == std::vector<std::int64_t>{back->row}, "12: the rolled-back change found its own row");
        require(after->row == back->row, "12: the id the rolled-back row had is given again");
        require(after->found == std::vector<std::int64_t>{after->row},
                "12: a row stored in a third spelling under that id is found after the rollback, not "
                    + listed(after->found));
        require(infrastructure::engine::EngineTrackFileIndex(stick.at.engineUtf8(), stick.at.engineUtf8()).idsForFile(rolled).empty(),
                "12: the rolled-back row is not there");
        sql(stick.at.db, "DELETE FROM Track WHERE id = " + std::to_string(after->row));
    }

    // 13. Delete Tracks of a.mp3 beside A.mp3: every library alike.
    if (run(13)) {
        const fs::path folder = stick.at.root / "Contents" / "CaseDeleted";
        const bool twoFiles = holdsTwoFiles(folder, "13");
        const std::string upperFile = stick.file("Contents/CaseDeleted/A.mp3");
        const std::string lowerFile = stick.file("Contents/CaseDeleted/a.mp3");
        const uint32_t upper = plantPdbRow(stick, "/Contents/CaseDeleted/A.mp3");
        const uint32_t lower = plantPdbRow(stick, "/Contents/CaseDeleted/a.mp3");
        const std::int64_t upperE = plantEngineRow(stick, "../Contents/CaseDeleted/A.mp3");
        const std::int64_t lowerE = plantEngineRow(stick, "../Contents/CaseDeleted/a.mp3");
        // Two OneLibrary rows in no playlist, pointed at the two files.
        std::vector<std::int64_t> oneLibraryRows;
        {
            infrastructure::onelibrary::OneLibraryCueWriter writer(stick.pioneerUtf8());
            const std::string stickRoot = infrastructure::paths::normalStickRootForCatalogPath(stick.pioneerUtf8());
            std::set<std::string> seen;
            std::vector<std::pair<std::int64_t, std::string>> free;
            for (const auto &[id, stored] : writer.contentPaths()) {
                const std::string file = infrastructure::rekordbox::trackFilePathOnStick(stickRoot, stored);
                if (free.size() < 2 && !stored.empty() && seen.insert(application::normalizedPathKey(file)).second
                    && !writer.isAnyInPlaylist({id})) {
                    free.emplace_back(id, file);
                }
            }
            require(free.size() == 2, "13: two OneLibrary rows in no playlist");
            require(writer.setTrackPath(free[0].second, upperFile) == 1, "13: a OneLibrary row for A.mp3");
            require(writer.setTrackPath(free[1].second, lowerFile) == 1, "13: a OneLibrary row for a.mp3");
            oneLibraryRows = {free[0].first, free[1].first};
        }
        const auto oneLibraryIds = [&] {
            std::set<std::int64_t> ids;
            for (const auto &[id, stored] : infrastructure::onelibrary::OneLibraryCueWriter(stick.pioneerUtf8()).contentPaths()) {
                ids.insert(id);
            }
            return ids;
        };
        const auto row = [&](const std::string &format, const std::string &id) {
            domain::Track t;
            t.format = format;
            t.sourceId = id;
            t.filePath = lowerFile;
            t.title = "a";
            return t;
        };
        DeleteTracksChange::Entry entry{lowerFile, "a", "", {row("rekordbox", std::to_string(lower)),
                                                            row("onelibrary", std::to_string(oneLibraryRows[1])),
                                                            row("engine", std::to_string(lowerE))}};
        const auto saved = save(stick, {std::make_shared<DeleteTracksChange>(stick.pioneer(), stick.engine(),
                                                                             std::vector<DeleteTracksChange::Entry>{entry})});
        requireLanded(saved, "13");
        const std::string how = twoFiles ? " (two files)" : " (one file)";
        const std::set<uint32_t> pdbLeft = pdbTrackIds(stick);
        const std::set<std::int64_t> engineLeft = engineTrackIds(stick);
        const std::set<std::int64_t> oneLibraryLeft = oneLibraryIds();
        require(!pdbLeft.count(lower) && pdbLeft.count(upper) == (twoFiles ? 1u : 0u), "13: export.pdb's rows" + how);
        require(!engineLeft.count(lowerE) && engineLeft.count(upperE) == (twoFiles ? 1u : 0u), "13: Engine's rows" + how);
        require(!oneLibraryLeft.count(oneLibraryRows[1]) && oneLibraryLeft.count(oneLibraryRows[0]) == (twoFiles ? 1u : 0u),
                "13: OneLibrary's rows" + how);
    }

    // 14. The folders' answer itself (paths::sameFileOnStick()).
    if (run(14)) {
        namespace paths = infrastructure::paths;
        const fs::path contents = stick.at.root / "Contents";
        const bool twoFiles = holdsTwoFiles(contents / "CaseAsked", "14");
        const std::string how = twoFiles ? " (case-sensitive)" : " (folds case)";
        const auto write = [](const fs::path &file, const std::string &bytes) {
            fs::create_directories(file.parent_path());
            std::ofstream(file, std::ios::binary) << bytes;
        };

        // A listing kept from before a file in the other case was made in
        // the folder: the folder is read again before "one file".
        {
            const fs::path folder = contents / "CaseLater";
            write(folder / "M.mp3", "the upper case file");
            paths::FolderNames folders;
            require(folders.of(folder).has_value() && folders.of(folder)->count("M.mp3") == 1, "14: the folder listed");
            write(folder / "m.mp3", "the lower case file");
            require(paths::sameFileOnStick(pathToUtf8(folder / "M.mp3"), pathToUtf8(folder / "m.mp3"), folders)
                        == std::optional<bool>(!twoFiles),
                    "14: a file made since the folder was listed is seen" + how);
        }

        // A folder is listed again only when its modification time has
        // moved since the kept listing, or is not clearly older than the
        // listing's own wall-clock time (#172): a save asking of many rows
        // stored in another spelling must not read the folder again for
        // each of them. The time is put back by hand here, three seconds
        // before the listing was taken, the way a filesystem that does
        // not move it when a file is made in the folder leaves it an old
        // time (FAT32 and exFAT fold case, so "one file" is the answer
        // there anyway; a FUSE or network mount may make times up).
        {
            const fs::path folder = contents / "CaseBounded";
            write(folder / "M.mp3", "the file");
            const auto listedAt = std::chrono::system_clock::now();
            paths::FolderNames folders;
            require(folders.of(folder).has_value() && folders.of(folder)->count("M.mp3") == 1,
                    "14: the folder listed for the first question");
            write(folder / "n.mp3", "made since the folder was listed");
            std::error_code ec;
            fs::last_write_time(folder, infrastructure::toFileClock(listedAt - std::chrono::seconds(3)), ec);
            require(!ec, "14: the folder's time put back to before the listing's");
            const auto &kept = folders.of(folder, true);
            require(kept.has_value() && kept->count("n.mp3") == 0,
                    "14: a folder whose time stands still from before the listing is not listed again for a question");
            write(folder / "o.mp3", "made since, and the time moved");
            const auto &moved = folders.of(folder, true);
            require(moved.has_value() && moved->count("n.mp3") == 1 && moved->count("o.mp3") == 1,
                    "14: a folder whose time moved is listed again");
        }

        // A file made in the same timestamp tick as the listing leaves the
        // folder's modification time equal to the kept one, so comparing
        // the times alone cannot tell it happened; the kept listing is
        // trusted only where the folder's time is older than the
        // wall-clock time the listing was taken at by a margin (two
        // seconds, the way git treats an index entry whose time is not
        // clearly before the index's). The time is put back by hand here,
        // the way a filesystem with a coarse timestamp leaves it when a
        // file is made in that tick (#172).
        {
            const fs::path folder = contents / "CaseRacy";
            write(folder / "M.mp3", "the file");
            const fs::file_time_type kept = fs::last_write_time(folder);
            paths::FolderNames folders;
            require(folders.of(folder).has_value() && folders.of(folder)->count("M.mp3") == 1,
                    "14: the folder listed for the first question");
            write(folder / "n.mp3", "made in the same tick as the listing");
            std::error_code ec;
            fs::last_write_time(folder, kept, ec);
            require(!ec, "14: the folder's time put back to the listing's tick");
            const auto &again = folders.of(folder, true);
            require(again.has_value() && again->count("n.mp3") == 1,
                    "14: a listing whose folder time equals the listing's time is read again, "
                    "and the file made in that tick is seen");
        }

        // A differing folder name, not only the file's own: the parent
        // listed before the other spelling of the folder was made, and
        // read again at the differing component.
        {
            const fs::path upper = contents / "Sub";
            write(upper / "x.mp3", "one");
            paths::FolderNames folders;
            require(folders.of(contents).has_value() && folders.of(contents)->count("Sub") == 1
                        && folders.of(contents)->count("sub") == 0,
                    "14: the parent listed with only Sub");
            write(contents / "sub" / "x.mp3", "two");
            require(paths::sameFileOnStick(pathToUtf8(upper / "x.mp3"), pathToUtf8(contents / "sub" / "x.mp3"), folders)
                        == std::optional<bool>(!twoFiles),
                    "14: the parent read again at the differing folder name" + how);
        }

        // Two names differing at once, in a folder name and the file's.
        {
            write(contents / "Twice" / "Inner" / "x.mp3", "one");
            write(contents / "twice" / "INNER" / "x.mp3", "two");
            paths::FolderNames folders;
            require(paths::sameFileOnStick(pathToUtf8(contents / "Twice" / "Inner" / "x.mp3"),
                                           pathToUtf8(contents / "twice" / "INNER" / "x.mp3"), folders)
                        == std::optional<bool>(!twoFiles),
                    "14: two folders in two spellings are two places, one folder is one" + how);
            // Only one real folder: on a case-sensitive filesystem the
            // other spelling names nothing, which cannot be answered.
            write(contents / "Once" / "Inner" / "x.mp3", "one");
            const auto once = paths::sameFileOnStick(pathToUtf8(contents / "Once" / "Inner" / "x.mp3"),
                                                     pathToUtf8(contents / "once" / "INNER" / "x.mp3"), folders);
            require(twoFiles ? !once.has_value() : once == std::optional<bool>(true),
                    "14: one real folder in another spelling" + how);
        }

        // Neither spelling listed where they differ: on a filesystem that
        // folds case both open the folder's one entry of that key, a
        // third spelling, so they are one; on a case-sensitive one
        // neither is there, which cannot be answered.
        {
            write(contents / "Neither" / "x.mp3", "one");
            paths::FolderNames folders;
            const auto neither = paths::sameFileOnStick(pathToUtf8(contents / "nEITHER" / "x.mp3"),
                                                        pathToUtf8(contents / "NEITHER" / "x.mp3"), folders);
            require(twoFiles ? !neither.has_value() : neither == std::optional<bool>(true),
                    "14: neither spelling listed" + how);
        }

        // The same on every disk (#435 review, S1): a folder that lists
        // only "ARTIST" while "Artist" and "artist" both open, as exFAT,
        // NTFS and APFS do. This disk's own listing is cut to that one
        // name; on a case-sensitive disk the two asked spellings are
        // real folders (and files) so that both open.
        {
            const fs::path folder = contents / "Folded";
            for (const char *name : {"ARTIST", "Artist", "artist"}) {
                write(folder / name / "x.mp3", "one");
            }
            for (const char *name : {"TRACK.mp3", "Track.mp3", "track.mp3"}) {
                write(folder / name, "one");
            }
            std::set<std::string> listsOnly{"ARTIST", "TRACK.mp3"};
            paths::setFolderListingRuleForTesting([&](const fs::path &listed, std::set<std::string> &names) {
                if (listed == folder) {
                    names = listsOnly;
                }
            });
            {
                paths::FolderNames folders;
                require(paths::sameFileOnStick(pathToUtf8(folder / "Artist" / "x.mp3"),
                                               pathToUtf8(folder / "artist" / "x.mp3"), folders)
                            == std::optional<bool>(true),
                        "14: a folder listed only in a third spelling is one folder");
                require(paths::sameFileOnStick(pathToUtf8(folder / "Track.mp3"), pathToUtf8(folder / "track.mp3"), folders)
                            == std::optional<bool>(true),
                        "14: a file listed only in a third spelling is one file");
            }
            // Two entries of that key, neither the asked spelling: no
            // answer, as before.
            listsOnly = {"ARTIST", "ArtisT", "TRACK.mp3", "TracK.mp3"};
            {
                paths::FolderNames folders;
                require(!paths::sameFileOnStick(pathToUtf8(folder / "Artist" / "x.mp3"),
                                                pathToUtf8(folder / "artist" / "x.mp3"), folders)
                             .has_value(),
                        "14: two folders listed in other spellings cannot be answered");
                require(!paths::sameFileOnStick(pathToUtf8(folder / "Track.mp3"), pathToUtf8(folder / "track.mp3"), folders)
                             .has_value(),
                        "14: two files listed in other spellings cannot be answered");
            }
            // No entry of that key at all: no answer.
            listsOnly = {"Other"};
            {
                paths::FolderNames folders;
                require(!paths::sameFileOnStick(pathToUtf8(folder / "Track.mp3"), pathToUtf8(folder / "track.mp3"), folders)
                             .has_value(),
                        "14: no entry of that key cannot be answered");
            }
            paths::setFolderListingRuleForTesting({});
        }

        // Two files of one key, and a third spelling that opens one of
        // them: exFAT and FAT32 keep "Café" in both forms of the accent,
        // and open "CAFé" as one of the two without listing it (#473).
        // Which one is not known. The third is a file here, taken off the
        // listing. A backslash is a separator, as it is to the key.
        {
            const fs::path folder = contents / "Accents";
            const std::string composed = "Caf\xC3\xA9.mp3";
            const std::string decomposed = "Cafe\xCC\x81.mp3";
            const std::string third = "CAF\xC3\xA9.mp3";
            const auto at = [&](const std::string &name) { return pathToUtf8(folder / pathFromUtf8(name)); };
            write(pathFromUtf8(at(composed)), "one");
            write(pathFromUtf8(at(decomposed)), "two");
            paths::FolderNames plain;
            if (plain.of(folder) && plain.of(folder)->size() == 2) {
                const auto backslashed = [&](const std::string &name) { return pathToUtf8(contents) + "\\Accents\\" + name; };
                for (const auto &ask : {paths::sameFileOnStick, paths::isRowOfFile}) {
                    require(ask(backslashed(composed), at(composed), plain) == std::optional<bool>(true),
                            "14: a file spelled with backslashes is that file");
                    require(ask(backslashed(composed), at(decomposed), plain) == std::optional<bool>(false),
                            "14: and not the other one");
                }
                write(pathFromUtf8(at(third)), "opens as one of them");
                std::set<std::string> listsOnly{composed, decomposed};
                paths::setFolderListingRuleForTesting([&](const fs::path &listed, std::set<std::string> &names) {
                    if (listed == folder) {
                        names = listsOnly;
                    }
                });
                paths::FolderNames folders;
                for (const std::string &name : {composed, decomposed}) {
                    require(!paths::isRowOfFile(at(third), at(name), folders) && !paths::isRowOfFile(at(name), at(third), folders),
                            "14: whose row a third spelling is, beside two files, cannot be answered");
                }
                require(paths::isRowOfFile(at(composed), at(decomposed), folders) == std::optional<bool>(false),
                        "14: the two are two files");
                listsOnly = {composed};
                paths::FolderNames one;
                require(paths::isRowOfFile(at(third), at(composed), one) == std::optional<bool>(true),
                        "14: beside one file it is that file's");
                listsOnly = {composed, decomposed};
                write(folder / "new.mp3", "the folder's time moves");
                require(!paths::isRowOfFile(at(third), at(composed), one),
                        "14: and once the other is there, it cannot be answered any more");
                paths::setFolderListingRuleForTesting({});
            } else {
                std::cout << "case 14: SKIPPED the accents on a disk that takes both forms for one name\n";
            }
        }

        // What a Mac makes of those two on exFAT and FAT32 (#479): it lists
        // both decomposed and opens both as one file. Played here by two
        // names of one file (a hard link), one taken off the listing. With
        // no second file in the folder it is one file all the same.
        {
            const std::string composed = "Caf\xC3\xA9";
            const std::string decomposed = "Cafe\xCC\x81";
            const fs::path folder = contents / "AsAMac";
            const fs::path file = folder / pathFromUtf8(composed + ".mp3");
            const fs::path other = folder / pathFromUtf8(decomposed + ".mp3");
            const fs::path capitals = folder / "CAFE.mp3";
            write(file, "one");
            std::error_code ec;
            fs::create_hard_link(file, other, ec);
            if (!ec) {
                fs::create_hard_link(file, folder / "cafe.mp3");
                fs::create_hard_link(file, capitals);
                paths::setFolderListingRuleForTesting([&](const fs::path &listed, std::set<std::string> &names) {
                    if (listed == folder) {
                        names.erase(composed + ".mp3");
                        names.erase("CAFE.mp3");
                    }
                });
                paths::FolderNames folders;
                for (const auto &ask : {paths::sameFileOnStick, paths::isRowOfFile}) {
                    require(!ask(pathToUtf8(file), pathToUtf8(other), folders) && !ask(pathToUtf8(other), pathToUtf8(file), folders),
                            "14: two names listed and one file opened: which is meant cannot be answered");
                    require(ask(pathToUtf8(capitals), pathToUtf8(folder / "cafe.mp3"), folders) == std::optional<bool>(true),
                            "14: capitals alone are one file, as before");
                }
                require(application::SyncLibraries::sameFileOnDisk(pathToUtf8(file), pathToUtf8(other)) == std::optional<bool>(false),
                        "14: Sync does not pair the two rows");
                require(application::SyncLibraries::sameFileOnDisk(pathToUtf8(capitals), pathToUtf8(folder / "cafe.mp3"))
                            == std::optional<bool>(true),
                        "14: Sync pairs capitals, as before");
                paths::setFolderListingRuleForTesting({});

                // The same for a folder on the way.
                const fs::path ours = contents / "AsAMacFolders" / pathFromUtf8(composed);
                const fs::path theirs = contents / "AsAMacFolders" / pathFromUtf8(decomposed);
                write(ours / "x.mp3", "one");
                write(theirs / "x.mp3", "two");
                paths::setFolderListingRuleForTesting([&](const fs::path &listed, std::set<std::string> &names) {
                    if (listed == ours.parent_path()) {
                        names.erase(composed);
                    }
                });
                paths::FolderNames named;
                require(paths::sameFileOnStick(pathToUtf8(ours / "x.mp3"), pathToUtf8(theirs / "x.mp3"), named)
                            == std::optional<bool>(true),
                        "14: two folders this computer opens apart are no trouble");
                paths::setFolderListingRuleForTesting({});
            } else {
                std::cout << "case 14: SKIPPED the two names of a Mac on a disk that takes both forms for one name\n";
            }
        }

        // Relative paths are not asked of the folders, wherever the
        // process is.
        {
            const fs::path before = fs::current_path();
            fs::current_path(stick.at.root);
            paths::FolderNames folders;
            const auto relative = paths::sameFileOnStick("Contents/CaseAsked/A.mp3", "Contents/CaseAsked/a.mp3", folders);
            fs::current_path(before);
            require(!relative.has_value(), "14: relative paths cannot be answered");
        }
    }

    // 15. The exact spelling is the caller's, never the filesystem's.
    if (run(15) && testing::diskHoldsNoLinks(stick.at.root)) {
        std::cout << "case 15 (a file asked for through a link to a folder on the stick) NOT CHECKED here: "
                     "this disk holds no links\n";
    } else if (run(15)) {
        // A folder on the stick, and a link to it beside it (a junction on
        // Windows): the file asked for through the link is spelled
        // "SpelledLink", which std::filesystem::relative() made "Spelled",
        // the target's spelling, as on Windows under MSVC it made a.mp3
        // the disk's A.mp3.
        const fs::path real = stick.at.root / "Contents" / "Spelled";
        const fs::path seen = stick.at.root / "Contents" / "SpelledLink";
        fs::create_directories(real);
        std::ofstream(real / "s.mp3", std::ios::binary) << "the file";
        const std::string realFile = pathToUtf8(real / "s.mp3");
        const std::string seenFile = pathToUtf8(seen / "s.mp3");
        // The target's row first in the table, as section 11's A.mp3 is.
        const uint32_t realRow = plantPdbRow(stick, "/Contents/Spelled/s.mp3");
        const uint32_t seenRow = plantPdbRow(stick, "/Contents/SpelledLink/s.mp3");
        // Two OneLibrary rows in no playlist: one pointed at the target's
        // spelling now, the other, at `otherRowFile`, through the link below.
        std::vector<std::int64_t> oneLibraryRows;
        std::string otherRowFile;
        {
            infrastructure::onelibrary::OneLibraryCueWriter writer(stick.pioneerUtf8());
            const std::string stickRoot = infrastructure::paths::normalStickRootForCatalogPath(stick.pioneerUtf8());
            std::set<std::string> seenKeys;
            std::vector<std::pair<std::int64_t, std::string>> free;
            for (const auto &[id, stored] : writer.contentPaths()) {
                const std::string file = infrastructure::rekordbox::trackFilePathOnStick(stickRoot, stored);
                if (free.size() < 2 && !stored.empty() && seenKeys.insert(application::normalizedPathKey(file)).second
                    && !writer.isAnyInPlaylist({id})) {
                    free.emplace_back(id, file);
                }
            }
            require(free.size() == 2, "15: two OneLibrary rows in no playlist");
            require(writer.setTrackPath(free[0].second, realFile) == 1, "15: a OneLibrary row for the target's spelling");
            oneLibraryRows = {free[0].first, free[1].first};
            otherRowFile = free[1].second;
        }

        unlinkFolder(seen);  // One left by an earlier process of this pid, if any.
        const std::string notLinked = linkFolder(real, seen);
        require(notLinked.empty(), "15: a link to a folder on the stick: " + notLinked);
        std::error_code resolvedEc;
        const std::string resolved = pathToGenericUtf8(fs::relative(seen / "s.mp3", stick.at.root, resolvedEc));
        const std::optional<std::string> spelled =
            infrastructure::paths::spellingBelowStickRoot(pathToUtf8(stick.at.root), seenFile);
        std::vector<std::vector<uint32_t>> found;
        for (const bool indexed : {true, false}) {
            PdbRowWriter rows(stick.pdbFile);
            rows.setIndexedForTesting(indexed);
            found.push_back(rows.trackIdsForFile(stick.pioneerUtf8(), seenFile));
        }
        // OneLibrary: a row pointed at the file through the link, then the
        // rows of that spelling. Errors kept for after the link is gone.
        std::string oneLibraryError;
        std::string storedSeen;
        std::vector<std::int64_t> oneLibrarySeen;
        try {
            infrastructure::onelibrary::OneLibraryCueWriter writer(stick.pioneerUtf8());
            if (writer.setTrackPath(otherRowFile, seenFile) != 1) {
                oneLibraryError = "the row was not pointed at the file through the link";
            }
            for (const auto &[id, stored] : writer.contentPaths()) {
                if (id == oneLibraryRows[1]) {
                    storedSeen = stored;
                }
            }
            oneLibrarySeen = writer.contentIdsForFile(seenFile);
        } catch (const std::exception &e) {
            oneLibraryError = e.what();
        }
        // The link goes before any check can fail, so the scratch tree's
        // removal at exit never meets it.
        const std::string notUnlinked = unlinkFolder(seen);
        require(notUnlinked.empty(), "15: " + notUnlinked);
        const std::string disk = "; the filesystem spells it " + (resolvedEc ? resolvedEc.message() : resolved);

        require(spelled == std::optional<std::string>("/Contents/SpelledLink/s.mp3"),
                "15: the spelling below the root is the one asked for, not " + spelled.value_or("none") + disk);
        for (std::size_t i = 0; i < found.size(); ++i) {
            const std::vector<std::int64_t> ids(found[i].begin(), found[i].end());
            require(found[i] == std::vector<uint32_t>{seenRow},
                    std::string("15: export.pdb's rows of the file through the link") + (i == 0 ? " (indexed)" : " (walked)")
                        + " are its own spelling's, row " + std::to_string(seenRow) + " (the target's is "
                        + std::to_string(realRow) + "), not " + listed(ids) + disk);
        }
        require(oneLibraryError.empty(), "15: OneLibrary: " + oneLibraryError);
        require(storedSeen == "/Contents/SpelledLink/s.mp3",
                "15: OneLibrary stores the spelling asked for, not \"" + storedSeen + "\"" + disk);
        require(oneLibrarySeen == std::vector<std::int64_t>{oneLibraryRows[1]},
                "15: OneLibrary's rows of the file through the link are its own spelling's, row "
                    + std::to_string(oneLibraryRows[1]) + " (the target's is " + std::to_string(oneLibraryRows[0])
                    + "), not " + listed(oneLibrarySeen) + disk);
    }

    // 16. OneLibrary points no row at a file beside the stick (#187):
    // setTrackPath() stored it as "/../<path>", a row no player can
    // follow, where addTrack() refuses the same file.
    if (run(16)) {
        const std::string beside = pathToUtf8(stick.at.root.parent_path() / "Beside" / "b.mp3");
        std::int64_t row = -1;
        std::string stored;
        std::string file;
        std::string refused;
        {
            infrastructure::onelibrary::OneLibraryCueWriter writer(stick.pioneerUtf8());
            const std::string stickRoot = infrastructure::paths::normalStickRootForCatalogPath(stick.pioneerUtf8());
            for (const auto &[id, path] : writer.contentPaths()) {
                if (!path.empty()) {
                    row = id;
                    stored = path;
                    file = infrastructure::rekordbox::trackFilePathOnStick(stickRoot, path);
                    break;
                }
            }
            require(row >= 0, "16: a OneLibrary row");
            try {
                writer.setTrackPath(file, beside);
            } catch (const std::invalid_argument &e) {
                refused = e.what();
            }
        }
        require(refused.find("not on the stick") != std::string::npos,
                "16: a file beside the stick refused, as addTrack() refuses it: \"" + refused + "\"");
        infrastructure::onelibrary::OneLibraryCueWriter writer(stick.pioneerUtf8());
        for (const auto &[id, path] : writer.contentPaths()) {
            if (id == row) {
                require(path == stored, "16: the row keeps its path \"" + stored + "\", not \"" + path + "\"");
            }
        }
    }

    std::cout << "keyed_row_lookup_test: all checks passed\n";
    return 0;
}
