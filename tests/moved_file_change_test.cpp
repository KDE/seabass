// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The two repairs of a moved file (#103), through the real save loop.
//
//   moved_file_change_test <tests/fixtures/anonymized_library>
//
// Repair A moves the file back where the catalogs expect it: no catalog is
// written, Undo moves it back again, and a save that fails after it moves
// it back too. Repair B points every catalog's row at the file where it
// is, on a copy of the fixture, and its Undo puts the rows back.

#include <QString>
#include <QStringList>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <vector>

#include "application/path_key.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "application/use_cases/scan_library.hpp"
#include "domain/moved_files.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/analysis_folder_move.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/changes/copy_analysis_change.hpp"
#include "gui/edit/changes/cue_origins_save.hpp"
#include "gui/edit/changes/moved_file_changes.hpp"
#include "gui/edit/changes/remove_junk_cue_change.hpp"
#include "gui/edit/changes/add_cue_change.hpp"
#include "gui/edit/changes/fix_analysis_folder_change.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/cue_origins_file.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/generated/rekordbox_pdb.h"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"

#include "engine_change_fixture.hpp"
#include "fixture_copy.hpp"
#include "read_stops.hpp"
#include "scratch_path.hpp"
// Last: on Windows it brings in windows.h's macros, which the headers
// above need not meet.
#include "folder_link.hpp"

using namespace seabass;
using namespace seabass::gui;
using seabass::application::CancellationToken;
namespace fs = std::filesystem;

namespace
{

std::string read(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

void write(const fs::path &file, const std::string &bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
}

class ScriptedChange : public PendingChange
{
public:
    ScriptedChange(QString id, std::function<ChangeOutcome(SaveContext &)> run)
        : m_id(std::move(id)), m_run(std::move(run))
    {
    }
    QString id() const override { return m_id; }
    QString description() const override { return "apply " + m_id; }
    QString unit() const override { return "tracks"; }
    QStringList formatsTouched() const override { return {"rekordbox"}; }
    ChangeOutcome apply(SaveContext &ctx) override { return m_run(ctx); }

private:
    QString m_id;
    std::function<ChangeOutcome(SaveContext &)> m_run;
};

struct ScratchStick
{
    fs::path path;
    explicit ScratchStick(fs::path p) : path(std::move(p)) { fs::remove_all(path); }
    ~ScratchStick()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    ScratchStick(const ScratchStick &) = delete;
    ScratchStick &operator=(const ScratchStick &) = delete;
};

domain::Track row(std::string format, std::string id, std::string path, std::string title)
{
    domain::Track t;
    t.format = std::move(format);
    t.sourceId = std::move(id);
    t.filePath = std::move(path);
    t.title = std::move(title);
    return t;
}

domain::Track fileAt(const fs::path &path)
{
    domain::Track t;
    t.format = "disk";
    t.isUnreferenced = true;
    t.sourceId = pathToUtf8(path);
    t.filePath = pathToUtf8(path);
    t.filename = pathToUtf8(path.filename());
    std::error_code ec;
    t.fileSizeBytes = fs::file_size(path, ec);
    return t;
}

SaveLoopResult save(const std::vector<std::shared_ptr<PendingChange>> &changes, const QString &pioneer,
                    const QString &engine)
{
    CancellationToken token;
    SaveContext ctx(token, application::NullProgressReporter::instance(), {}, pioneer, engine);
    return runSaveLoop(changes, ctx);
}

std::string key(const std::string &path)
{
    return application::normalizedPathKey(path);
}

// A track row's file_path and filename as export.pdb stores them, read
// through the generated parser WITHOUT the readers' trimming: what a
// player reads, padding and all.
struct RawPdbPath
{
    std::string filename;
    std::string filePath;
};

std::string rawText(rekordbox_pdb_t::device_sql_string_t *s)
{
    auto *body = s->body();
    if (auto *a = dynamic_cast<rekordbox_pdb_t::device_sql_short_ascii_t *>(body)) {
        return a->text();
    }
    if (auto *a = dynamic_cast<rekordbox_pdb_t::device_sql_long_ascii_t *>(body)) {
        return a->text();
    }
    if (auto *a = dynamic_cast<rekordbox_pdb_t::device_sql_long_utf16le_t *>(body)) {
        return a->text();
    }
    return "";
}

std::optional<RawPdbPath> rawPdbPath(const fs::path &pdb, uint32_t trackId)
{
    std::ifstream in(pdb, std::ios::binary);
    kaitai::kstream ks(&in);
    rekordbox_pdb_t parsed(false, &ks);
    std::optional<RawPdbPath> out;
    for (const auto &table : *parsed.tables()) {
        if (table->type() != rekordbox_pdb_t::PAGE_TYPE_TRACKS) {
            continue;
        }
        infrastructure::rekordbox::forEachDataPage(*table, [&](rekordbox_pdb_t::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    if (!row->present()) {
                        continue;
                    }
                    auto *t = dynamic_cast<rekordbox_pdb_t::track_row_t *>(row->body());
                    if (t != nullptr && t->id() == trackId) {
                        out = RawPdbPath{rawText(t->filename()), rawText(t->file_path())};
                    }
                }
            }
        });
    }
    return out;
}

// `path` with its folder spelled in another letter case, as another
// catalog may spell the same file on a FAT or exFAT stick.
std::string withFolderCase(const std::string &path, bool upper)
{
    const fs::path p = pathFromUtf8(path);
    std::string folder = pathToUtf8(p.parent_path().filename());
    for (char &c : folder) {
        c = static_cast<char>(upper ? std::toupper(static_cast<unsigned char>(c))
                                    : std::tolower(static_cast<unsigned char>(c)));
    }
    return pathToUtf8(p.parent_path().parent_path() / folder / p.filename());
}

// A catalog row's path written as given, with no filesystem in between:
// the writers spell a path the way the disk does once its folder exists,
// and a test of other spellings must not depend on whether it does yet.
void spellEngineRow(const fs::path &engine, const std::string &id, const std::string &relative)
{
    const std::string db = pathToUtf8(engine / "Database2" / "m.db");
    const std::string name = pathToUtf8(pathFromUtf8(relative).filename());
    assert(relative.find('\'') == std::string::npos && name.find('\'') == std::string::npos);
    assert(seabass::testing::sqlExec(db, "UPDATE Track SET path = '" + relative + "', filename = '" + name
                                             + "' WHERE id = " + id + ";"));
    assert(seabass::testing::sqlScalar(db, "SELECT count(*) FROM Track WHERE id = " + id + " AND path = '" + relative
                                               + "';")
           == 1);
}

// The OneLibrary rows at `stickPath` ("/Contents/...") moved to `newPath`,
// as given. Returns how many.
int spellOneLibraryRows(const fs::path &pioneer, const std::string &stickPath, const std::string &newPath)
{
    infrastructure::onelibrary::SqlCipherLibrary lib;
    infrastructure::onelibrary::SqlCipherDb db(
        lib, infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneer)), false);
    db.exec(infrastructure::onelibrary::oneLibraryKeyPragma(
        infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneer))));
    int rows = 0;
    {
        infrastructure::onelibrary::SqlCipherStatement count(db, "SELECT count(*) FROM content WHERE path = ?");
        count.bindText(1, stickPath);
        if (count.step()) {
            rows = static_cast<int>(count.columnInt64(0));
        }
    }
    infrastructure::onelibrary::SqlCipherStatement update(db, "UPDATE content SET path = ? WHERE path = ?");
    update.bindText(1, newPath);
    update.bindText(2, stickPath);
    update.run();
    return rows;
}

// A copy of the fixture as a stick: rekordbox, OneLibrary and Engine.
struct FixtureStick
{
    ScratchStick scratch;
    fs::path stick;
    fs::path pioneer;
    fs::path engine;
    FixtureStick(const fs::path &fixture, const std::string &name)
        : scratch(seabass::testing::scratchRoot() / name),
          stick(scratch.path),
          pioneer(stick / "PIONEER"),
          engine(stick / "Engine Library")
    {
        std::error_code ec;
        seabass::testing::copyPioneerFixture(fixture / "rekordbox", pioneer, ec);
        assert(!ec && "the rekordbox side of the fixture copies");
        fs::copy(fixture / "engine", engine, fs::copy_options::recursive, ec);
        assert(!ec && "the Engine side of the fixture copies");
    }
    std::vector<domain::Track> readAll() const
    {
        std::vector<domain::Track> rows;
        infrastructure::rekordbox::KaitaiRekordboxReader rekordbox(pathToUtf8(pioneer));
        for (auto &t : application::ScanLibrary(rekordbox).execute()) {
            rows.push_back(std::move(t));
        }
        infrastructure::onelibrary::OneLibraryReader oneLibrary(pathToUtf8(pioneer));
        for (auto &t : application::ScanLibrary(oneLibrary).execute()) {
            rows.push_back(std::move(t));
        }
        infrastructure::engine::LibdjinteropEngineReader engineReader(pathToUtf8(engine));
        for (auto &t : application::ScanLibrary(engineReader).execute()) {
            rows.push_back(std::move(t));
        }
        return rows;
    }
    // Every row's format, id and path, to compare before and after.
    std::set<std::string> snapshot() const
    {
        std::set<std::string> out;
        for (const auto &r : readAll()) {
            out.insert(r.format + "|" + r.sourceId + "|" + r.filePath + "|" + r.filename);
        }
        return out;
    }
    // A track both rekordbox catalogs list, the finding for its path, and
    // a place for its file that export.pdb can take: a path and a file
    // name of exactly the lengths its fields hold, since a relink writes
    // them exactly or not at all. The fixture's fields are longer than
    // the paths in them (the anonymizer padded its placeholders), so the
    // new name and folder are drawn out to fill them.
    domain::MovedFileFinding relinkableRekordboxFinding(fs::path &newFile) const
    {
        const auto rows = readAll();
        const infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(pioneer / "rekordbox" / "export.pdb"));
        for (const auto &candidate : rows) {
            if (candidate.format != "rekordbox" || candidate.filePath.empty()) {
                continue;
            }
            domain::MovedFileFinding finding;
            finding.expectedPath = candidate.filePath;
            std::set<std::string> formats;
            for (const auto &r : rows) {
                if (!r.filePath.empty() && key(r.filePath) == key(candidate.filePath)) {
                    finding.rows.push_back(r);
                    formats.insert(r.format);
                }
            }
            if (!formats.contains("onelibrary") || finding.rows.size() != 2) {
                continue;
            }
            const auto capacity = pdb.trackPathCapacity(static_cast<uint32_t>(std::stoul(candidate.sourceId)));
            const fs::path old = pathFromUtf8(candidate.filePath);
            const std::string stem = pathToUtf8(old.stem());
            const std::string extension = pathToUtf8(old.extension());
            if (!capacity || capacity->filename < stem.size() + extension.size()) {
                continue;
            }
            const std::string name =
                stem + std::string(capacity->filename - stem.size() - extension.size(), 'x') + extension;
            const size_t fixed = std::string("/Contents//").size() + name.size();
            if (capacity->filePath <= fixed) {
                continue;
            }
            const fs::path at = stick / "Contents" / std::string(capacity->filePath - fixed, 'M') / name;
            if (relinkRefusalFor(pathToQString(pioneer), finding, pathToUtf8(at)).empty()) {
                newFile = at;
                return finding;
            }
            if (std::getenv("MOVED_FILE_DEBUG") != nullptr) {
                std::cerr << candidate.filePath << " -> " << pathToUtf8(at) << ": "
                          << relinkRefusalFor(pathToQString(pioneer), finding, pathToUtf8(at)) << "\n";
            }
        }
        return {};
    }
};

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: moved_file_change_test <tests/fixtures/anonymized_library>\n";
        return 1;
    }
    const fs::path fixture = pathFromUtf8(argv[1]);
    // MOVED_FILE_CASE=<n> runs that case alone, to watch one fail.
    const auto runs = [](int n) {
        const char *only = std::getenv("MOVED_FILE_CASE");
        return only == nullptr || std::atoi(only) == n;
    };

    // 1. Repair A: the file goes back, no catalog is touched, the save's
    //    record notes the move, and Undo (the record restored) moves it
    //    back again; undoing the Undo moves it back once more.
    if (runs(1)) {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_moved_file_relocate");
        const fs::path &stick = scratch.path;
        const fs::path pioneer = stick / "PIONEER";
        const fs::path pdb = pioneer / "rekordbox" / "export.pdb";
        const fs::path expected = stick / "Contents" / "Old" / "Track.mp3";
        const fs::path moved = stick / "Contents" / "New" / "Track.mp3";
        write(pdb, "pdb-original");
        write(moved, "audio bytes");

        domain::MovedFileFinding finding;
        finding.expectedPath = pathToUtf8(expected);
        finding.rows = {row("rekordbox", "7", pathToUtf8(expected), "Track"),
                        row("engine", "70", pathToUtf8(expected), "Track")};
        finding.candidates.push_back({fileAt(moved), domain::MovedFileCandidate::Confidence::High, "the same"});
        assert(finding.oneClick());

        auto change = std::make_shared<RelocateMovedFileChange>(finding, finding.candidates[0].file, pathToQString(pioneer));
        assert(change->id() == movedFileChangeId(pathToUtf8(expected)));
        assert(change->formatsTouched().isEmpty() && "no catalog is written");
        // The folders flushed while the file is where it was moved to (#542).
        std::set<std::string> flushed;
        fs::path place = expected;
        const auto watch = [&](const std::string &folder) {
            if (fs::is_regular_file(place) && fs::is_regular_file(moved) != fs::is_regular_file(expected)) {
                flushed.insert(key(folder));
            }
            return std::error_code();
        };
        const std::set<std::string> both = {key(pathToUtf8(expected.parent_path())), key(pathToUtf8(moved.parent_path()))};
        const auto flushedBoth = [&] {
            return std::includes(flushed.begin(), flushed.end(), both.begin(), both.end());
        };
        infrastructure::setDirectorySyncFailureForTests(watch);
        const auto result = save({change}, pathToQString(pioneer), {});
        assert(result.error.isEmpty() && result.appliedIds == QStringList{change->id()});
        assert(result.skippedIds.isEmpty());
        assert(fs::is_regular_file(expected) && !fs::exists(moved));
        assert(flushedBoth() && "the move is flushed, under both names");
        assert(read(expected) == "audio bytes");
        assert(read(pdb) == "pdb-original");
        assert(result.backups.size() == 1 && "one record, holding the move");

        infrastructure::backup::FilesystemBackupStore store(result.backups[0].backupDir.toStdString());
        const auto records = store.list();
        assert(records.size() == 1 && records[0].id == result.backups[0].id.toStdString());
        assert(records[0].filePaths.empty() && records[0].movedPaths.size() == 1);
        assert(key(records[0].movedPaths[0].first) == key(pathToUtf8(moved)));
        assert(key(records[0].movedPaths[0].second) == key(pathToUtf8(expected)));
        assert(store.isRestorable(records[0].id));

        // Undo, as the session runs it.
        flushed.clear();
        place = moved;
        const auto undone = save({std::make_shared<RestoreBackupsChange>(result.backups)}, pathToQString(pioneer), {});
        infrastructure::setDirectorySyncFailureForTests({});
        assert(undone.error.isEmpty());
        assert(fs::is_regular_file(moved) && !fs::exists(expected) && "undo moved the file back");
        assert(flushedBoth() && "and flushed it, under both names");
        assert(read(moved) == "audio bytes");
        // The restore kept a record of its own move (the undo's own store
        // made it), so the restore can itself be undone.
        std::string preRestore;
        for (const auto &record : store.list()) {
            if (record.label == "pre-restore") {
                assert(record.movedPaths.size() == 1 && record.filePaths.empty());
                assert(key(record.movedPaths[0].first) == key(pathToUtf8(expected)));
                assert(key(record.movedPaths[0].second) == key(pathToUtf8(moved)));
                preRestore = record.id;
            }
        }
        assert(!preRestore.empty() && "the undo noted its move the other way round");
        assert(store.restore(preRestore));
        assert(fs::is_regular_file(expected) && !fs::exists(moved) && "undoing the undo moved it back again");
        std::cout << "case 1 (repair A moves the file back, writes no catalog, and undoes as a move) OK\n";
    }

    // 2. A save that fails after the move puts the file back where it
    //    was: the save lands whole or not at all.
    if (runs(2)) {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_moved_file_rollback");
        const fs::path &stick = scratch.path;
        const fs::path pioneer = stick / "PIONEER";
        const fs::path expected = stick / "Contents" / "Old" / "Track.mp3";
        const fs::path moved = stick / "Contents" / "New" / "Track.mp3";
        write(pioneer / "rekordbox" / "export.pdb", "pdb");
        write(moved, "audio bytes");
        domain::MovedFileFinding finding;
        finding.expectedPath = pathToUtf8(expected);
        finding.rows = {row("rekordbox", "7", pathToUtf8(expected), "Track")};
        finding.candidates.push_back({fileAt(moved), domain::MovedFileCandidate::Confidence::High, "the same"});
        bool movedWhenTheNextChangeRan = false;
        std::set<std::string> flushed;
        infrastructure::setDirectorySyncFailureForTests([&](const std::string &folder) {
            if (movedWhenTheNextChangeRan && fs::is_regular_file(moved) && !fs::exists(expected)) {
                flushed.insert(key(folder));
            }
            return std::error_code();
        });
        const auto result =
            save({std::make_shared<RelocateMovedFileChange>(finding, finding.candidates[0].file, pathToQString(pioneer)),
                  std::make_shared<ScriptedChange>("b", [&](SaveContext &) {
                      movedWhenTheNextChangeRan = fs::is_regular_file(expected);
                      return ChangeOutcome::failure("the next change refused");
                  })},
                 pathToQString(pioneer), {});
        infrastructure::setDirectorySyncFailureForTests({});
        assert(movedWhenTheNextChangeRan && "the move had landed when the next change ran");
        assert(flushed.count(key(pathToUtf8(expected.parent_path()))) == 1
               && flushed.count(key(pathToUtf8(moved.parent_path()))) == 1 && "moving it back is flushed (#542)");
        assert(result.rolledBack && result.failedId == "b");
        assert(fs::is_regular_file(moved) && !fs::exists(expected) && "the failed save moved the file back");
        std::cout << "case 2 (a save that fails after the move moves the file back) OK\n";
    }

    // 3. The stick changed since the scan: the file gone from where the
    //    scan found it is a skip; a file of another size there is a
    //    failure, since the size is what made the match.
    if (runs(3)) {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_moved_file_changed");
        const fs::path &stick = scratch.path;
        const fs::path pioneer = stick / "PIONEER";
        const fs::path expected = stick / "Contents" / "Old" / "Track.mp3";
        const fs::path moved = stick / "Contents" / "New" / "Track.mp3";
        write(pioneer / "rekordbox" / "export.pdb", "pdb");
        write(moved, "audio bytes");
        domain::MovedFileFinding finding;
        finding.expectedPath = pathToUtf8(expected);
        finding.rows = {row("rekordbox", "7", pathToUtf8(expected), "Track")};
        finding.candidates.push_back({fileAt(moved), domain::MovedFileCandidate::Confidence::High, "the same"});
        const domain::Track file = finding.candidates[0].file;

        write(moved, "audio bytes, and more");
        auto result = save({std::make_shared<RelocateMovedFileChange>(finding, file, pathToQString(pioneer))}, pathToQString(pioneer), {});
        assert(!result.error.isEmpty() && result.error.contains("changed since the scan"));
        assert(fs::is_regular_file(moved) && !fs::exists(expected));

        fs::remove(moved);
        result = save({std::make_shared<RelocateMovedFileChange>(finding, file, pathToQString(pioneer))}, pathToQString(pioneer), {});
        assert(result.error.isEmpty() && result.skippedIds.size() == 1);
        std::cout << "case 3 (a file changed since the scan is refused; one gone is a skip) OK\n";
    }

    // 4. Repair B on a copy of the fixture: every catalog's row for a
    //    track pointed at the file where it is now, read back through the
    //    readers and, in export.pdb, byte for byte, and Undo puts every
    //    row back. The fixture's Engine library names no file its
    //    rekordbox export names (its paths were anonymized apart), so the
    //    Engine row is a finding of its own in the same save.
    if (runs(4)) {
        const FixtureStick f(fixture, "seabass_moved_file_relink");
        const fs::path &stick = f.stick;
        const fs::path &pioneer = f.pioneer;
        const fs::path &engine = f.engine;
        const std::vector<domain::Track> before = f.readAll();

        // A track both rekordbox catalogs list, pointed at a path of
        // exactly its old length: export.pdb's fields keep their span, and
        // a path is written exactly or not at all. And an Engine row,
        // whatever its path.
        fs::path rekordboxFile;
        domain::MovedFileFinding rekordboxFinding = f.relinkableRekordboxFinding(rekordboxFile);
        assert(rekordboxFinding.rows.size() == 2 && "a track both rekordbox catalogs list, with a same-length path");
        domain::MovedFileFinding engineFinding;
        fs::path engineFile;
        for (const auto &candidate : before) {
            if (candidate.format == "engine" && !candidate.filePath.empty()) {
                engineFinding.expectedPath = candidate.filePath;
                engineFinding.rows = {candidate};
                engineFile = stick / "Contents" / "E" / pathFromUtf8(candidate.filePath).filename();
                break;
            }
        }
        assert(engineFinding.rows.size() == 1 && "an Engine row");
        write(rekordboxFile, "audio bytes");
        write(engineFile, "other audio bytes");
        rekordboxFinding.candidates.push_back(
            {fileAt(rekordboxFile), domain::MovedFileCandidate::Confidence::High, "the same"});
        engineFinding.candidates.push_back({fileAt(engineFile), domain::MovedFileCandidate::Confidence::High, "the same"});
        const std::string oldRekordboxPath = rekordboxFinding.expectedPath;
        const std::string newRekordboxPath = pathToUtf8(rekordboxFile);
        const std::string oldEnginePath = engineFinding.expectedPath;
        const std::string newEnginePath = pathToUtf8(engineFile);
        // The analysis the rows name, which the relink carries to the folder
        // the new path gives (#551), and its bytes for Undo.
        std::string oldDat;
        for (const auto &r : rekordboxFinding.rows) {
            if (r.format == "rekordbox") {
                oldDat = r.analysisFile;
            }
        }
        const std::string newStickPath = "/" + application::stickRelativePathOf(newRekordboxPath, pathToUtf8(stick));
        assert(!oldDat.empty() && !analysisInItsFolder(oldDat, newStickPath) && "its analysis is in the old path's folder");
        const fs::path oldDatFile = stick / pathFromUtf8(oldDat.substr(1));
        const std::string oldDatBytes = testing::fileBytes(oldDatFile);
        assert(!oldDatBytes.empty());

        // A longer path, a shorter one, or one that is not ASCII, is
        // refused before anything is staged; the Engine row takes any
        // path. Shorter too: export.pdb would store it padded with spaces,
        // a file name that ends in spaces.
        {
            const fs::path tooLong = stick / "Contents" / std::string(300, 'x') / rekordboxFile.filename();
            const std::string refusal =
                relinkRefusalFor(pathToQString(pioneer), rekordboxFinding, pathToUtf8(tooLong));
            assert(refusal.find("characters") != std::string::npos && "a longer path is refused, with the reason");
            const fs::path old = pathFromUtf8(oldRekordboxPath);
            const std::string folder = pathToUtf8(old.parent_path().filename());
            assert(folder.size() > 1);
            const fs::path shorter = old.parent_path().parent_path() / folder.substr(1) / old.filename();
            const std::string shorterRefusal =
                relinkRefusalFor(pathToQString(pioneer), rekordboxFinding, pathToUtf8(shorter));
            if (shorterRefusal.find("exactly") == std::string::npos) {
                std::cerr << "a path one character shorter: \"" << shorterRefusal << "\"\n";
            }
            assert(shorterRefusal.find("exactly") != std::string::npos
                   && "a shorter path is refused too, with the length export.pdb takes");
            const std::string notAscii = relinkRefusalFor(pathToQString(pioneer), rekordboxFinding,
                                                          pathToUtf8(stick / "Contents" / "Caf\xC3\xA9.mp3"));
            assert(notAscii.find("ASCII") != std::string::npos);
            assert(relinkRefusalFor(pathToQString(pioneer), engineFinding, pathToUtf8(tooLong)).empty());
        }

        auto rekordboxChange = std::make_shared<RelinkMovedFileChange>(
            pathToQString(pioneer), pathToQString(engine), rekordboxFinding, rekordboxFinding.candidates[0].file);
        auto engineChange = std::make_shared<RelinkMovedFileChange>(pathToQString(pioneer), pathToQString(engine),
                                                                    engineFinding, engineFinding.candidates[0].file);
        assert(rekordboxChange->id() == movedFileChangeId(oldRekordboxPath)
               && "the same id as repair A, so one replaces the other");
        assert(rekordboxChange->formatsTouched() == (QStringList{"rekordbox", "onelibrary"}));
        assert(engineChange->formatsTouched() == QStringList{"engine"});
        const auto result =
            save({rekordboxChange, engineChange}, pathToQString(pioneer), pathToQString(engine));
        if (!result.error.isEmpty()) {
            std::cerr << "save failed: " << result.error.toStdString() << "\n";
        }
        assert(result.error.isEmpty() && result.skippedIds.isEmpty());
        assert(result.appliedIds == (QStringList{rekordboxChange->id(), engineChange->id()}));

        const std::vector<domain::Track> after = f.readAll();
        int pointed = 0;
        int enginePointed = 0;
        for (const auto &r : after) {
            if (key(r.filePath) == key(newRekordboxPath)) {
                ++pointed;
                if (r.filename != pathToUtf8(rekordboxFile.filename())) {
                    std::cerr << r.format << " row's filename: \"" << r.filename << "\"\n";
                }
                assert(r.filename == pathToUtf8(rekordboxFile.filename()) && "the filename follows the path");
            }
            if (key(r.filePath) == key(newEnginePath)) {
                ++enginePointed;
                assert(r.format == "engine");
            }
            assert(key(r.filePath) != key(oldRekordboxPath) && "no row names the old path any more");
            assert(key(r.filePath) != key(oldEnginePath));
        }
        assert(pointed == 2 && "both rekordbox catalogs' rows point at the new path");
        std::string newDat;
        for (const auto &r : after) {
            if (key(r.filePath) == key(newRekordboxPath)) {
                assert(analysisInItsFolder(r.analysisFile, newStickPath) && "and at analysis in the folder it gives");
                assert(newDat.empty() || newDat == r.analysisFile);
                newDat = r.analysisFile;
            }
        }
        assert(fs::is_regular_file(stick / pathFromUtf8(newDat.substr(1))) && "which is there");
        assert(anlzNamesPlace(testing::fileBytes(stick / pathFromUtf8(newDat.substr(1))), newStickPath) && "naming the new path");
        assert(!fs::exists(oldDatFile) && "the old analysis went, as no row names it");
        assert(enginePointed == 1 && "and Engine's at its own");
        assert(fs::is_regular_file(rekordboxFile) && fs::is_regular_file(engineFile) && "the files were not moved");
        {
            // A stick with nothing of Seabass's kept: the relink writes the
            // rows and nothing of Seabass's beside them.
            const fs::path root =
                pathFromUtf8(infrastructure::paths::normalStickRootForCatalogPath(pathToUtf8(pioneer)));
            const bool none = !fs::exists(infrastructure::paths::stickKeptRekordboxAnalysisDir(root))
                              && !fs::exists(infrastructure::paths::stickKeptEngineAnalysisDir(root))
                              && !fs::exists(infrastructure::paths::stickAnalysisLedger(root))
                              && !fs::exists(pathFromUtf8(beatGridLedgerFileOf(pathToUtf8(root))));
            if (!none) {
                std::cerr << "a relink wrote something of Seabass's on a stick that had none\n";
            }
            assert(none && "a relink on a stick with nothing of Seabass's writes nothing of Seabass's");
        }
        // Byte for byte in export.pdb: the path and the name exactly as
        // given, with nothing after them.
        for (const auto &r : rekordboxFinding.rows) {
            if (r.format != "rekordbox") {
                continue;
            }
            const auto raw = rawPdbPath(pioneer / "rekordbox" / "export.pdb", static_cast<uint32_t>(std::stoul(r.sourceId)));
            assert(raw.has_value());
            if (raw->filePath != rekordboxPathOnStick(pathToUtf8(pioneer), newRekordboxPath)) {
                std::cerr << "stored file_path: \"" << raw->filePath << "\"\n";
            }
            assert(raw->filePath == rekordboxPathOnStick(pathToUtf8(pioneer), newRekordboxPath));
            assert(raw->filename == pathToUtf8(rekordboxFile.filename()));
        }

        const auto undone = save({std::make_shared<RestoreBackupsChange>(result.backups)}, pathToQString(pioneer),
                                 pathToQString(engine));
        assert(undone.error.isEmpty());
        int restored = 0;
        int engineRestored = 0;
        for (const auto &r : f.readAll()) {
            restored += key(r.filePath) == key(oldRekordboxPath) ? 1 : 0;
            engineRestored += key(r.filePath) == key(oldEnginePath) ? 1 : 0;
            assert(key(r.filePath) != key(newRekordboxPath) && key(r.filePath) != key(newEnginePath));
        }
        assert(restored == 2 && engineRestored == 1 && "undo put every row back");
        for (const auto &r : f.readAll()) {
            if (key(r.filePath) == key(oldRekordboxPath) && r.format == "rekordbox") {
                assert(r.analysisFile == oldDat && "and the analysis they named");
            }
        }
        assert(testing::fileBytes(oldDatFile) == oldDatBytes && "the old analysis back byte for byte");
        assert(!fs::exists(stick / pathFromUtf8(newDat.substr(1))) && "the new one taken away");
        std::cout << "case 4 (repair B points every catalog at the file, exactly, and undoes) OK\n";
    }

    // 5. Repair B when the catalogs spell the file differently (#103
    //    review): rows are grouped into one finding by normalizedPathKey,
    //    so the finding's own spelling is one catalog's, and each catalog
    //    is looked up by the spelling of ITS row. Here OneLibrary spells
    //    the folder in capitals (the finding's spelling), export.pdb as it
    //    was, and an Engine row in small letters.
    if (runs(5)) {
        const FixtureStick f(fixture, "seabass_moved_file_spellings");
        fs::path newFile;
        const domain::MovedFileFinding found = f.relinkableRekordboxFinding(newFile);
        assert(found.rows.size() == 2);
        std::string rekordboxSpelling;
        std::string oneLibraryOld;
        for (const auto &r : found.rows) {
            (r.format == "rekordbox" ? rekordboxSpelling : oneLibraryOld) = r.filePath;
        }
        const std::string oneLibrarySpelling = withFolderCase(rekordboxSpelling, true);
        const std::string engineSpelling = withFolderCase(rekordboxSpelling, false);
        assert(oneLibrarySpelling != rekordboxSpelling && engineSpelling != rekordboxSpelling
               && oneLibrarySpelling != engineSpelling && "three spellings of one path");
        // Each spelling written into its catalog as it is, so that it
        // holds whether or not the folder is on disk yet.
        const auto onStick = [&](const std::string &path) {
            return "/" + pathToGenericUtf8(pathFromUtf8(path).lexically_relative(f.stick));
        };
        assert(spellOneLibraryRows(f.pioneer, onStick(oneLibraryOld), onStick(oneLibrarySpelling)) >= 1);
        std::string engineRowId;
        for (const auto &r : f.readAll()) {
            if (r.format == "engine" && !r.filePath.empty()) {
                engineRowId = r.sourceId;
                break;
            }
        }
        assert(!engineRowId.empty());
        spellEngineRow(f.engine, engineRowId, pathToGenericUtf8(pathFromUtf8(engineSpelling).lexically_relative(f.engine)));

        domain::MovedFileFinding finding;
        finding.expectedPath = oneLibrarySpelling;  // as the first row spells it
        for (const char *format : {"onelibrary", "rekordbox", "engine"}) {
            for (const auto &r : f.readAll()) {
                if (r.format == format && !r.filePath.empty() && key(r.filePath) == key(rekordboxSpelling)) {
                    finding.rows.push_back(r);
                }
            }
        }
        assert(finding.rows.size() == 3 && "one row in each catalog");
        for (const auto &r : finding.rows) {
            const std::string &spelled = r.format == "onelibrary" ? oneLibrarySpelling
                                         : r.format == "rekordbox" ? rekordboxSpelling
                                                                   : engineSpelling;
            if (r.filePath != spelled) {
                std::cerr << r.format << " spells it \"" << r.filePath << "\", expected \"" << spelled << "\"\n";
            }
            assert(r.filePath == spelled && "each catalog its own spelling");
        }
        write(newFile, "audio bytes");
        // The folder is on disk now, in the stick's own spelling, as it is
        // on a real stick: the new file is in it. A FAT or exFAT stick, and
        // macOS's own disk, find it by any spelling, and asking the
        // filesystem for the path answers in the disk's spelling, not the
        // row's. On a filesystem that tells case apart a link per other
        // spelling stands in for that, so the lookup meets it here too.
        const fs::path folder = pathFromUtf8(rekordboxSpelling).parent_path();
        assert(fs::is_directory(folder) && "the old file's folder is on disk");
        for (const std::string &other : {oneLibrarySpelling, engineSpelling}) {
            const fs::path otherFolder = pathFromUtf8(other).parent_path();
            if (!fs::exists(otherFolder)) {
                const std::string notLinked = seabass::testing::linkFolder(folder, otherFolder);
                if (!notLinked.empty()) {
                    std::cerr << notLinked << "\n";
                }
                assert(notLinked.empty());
            }
            assert(fs::equivalent(otherFolder, folder) && "every spelling of the folder finds it");
        }
        // export.pdb's lookup tries a row's path as the row spells it
        // first, and the disk's spelling after it.
        const auto spellings = rekordboxLookupSpellings(pathToUtf8(f.pioneer), engineSpelling);
        if (spellings.empty() || spellings.front() != onStick(engineSpelling)) {
            std::cerr << "export.pdb would look \"" << engineSpelling << "\" up as \""
                      << (spellings.empty() ? std::string() : spellings.front()) << "\" first\n";
        }
#if defined(_WIN32) && defined(__GLIBCXX__)
        // libstdc++ on Windows (a MinGW build) does not ask Windows for a
        // path's final spelling: canonical() keeps the letters it was
        // given, so the filesystem's spelling is the row's own and there
        // is no second one to try. A limit of the
        // product built so, asserted to see the day it changes (#185).
        // MSVC's canonical() asks Windows for the final path, the disk's
        // spelling, as on every other platform.
        std::cout << "case 5: under MinGW the lookup has the row's own spelling only (libstdc++'s canonical() "
                     "keeps the letters it is given)\n";
        assert(spellings == std::vector<std::string>{onStick(engineSpelling)} && "only its own spelling (MinGW)");
#else
        assert(spellings.size() == 2 && spellings.front() == onStick(engineSpelling)
               && spellings.back() == onStick(rekordboxSpelling) && "its own spelling first, then the disk's");
#endif
        assert(rekordboxLookupSpellings(pathToUtf8(f.pioneer), rekordboxSpelling)
                   == std::vector<std::string>{onStick(rekordboxSpelling)}
               && "once when the two agree");
        finding.candidates.push_back({fileAt(newFile), domain::MovedFileCandidate::Confidence::High, "the same"});
        assert(relinkRefusalFor(pathToQString(f.pioneer), finding, pathToUtf8(newFile)).empty());
        auto change = std::make_shared<RelinkMovedFileChange>(pathToQString(f.pioneer), pathToQString(f.engine),
                                                              finding, finding.candidates[0].file);
        const auto result = save({change}, pathToQString(f.pioneer), pathToQString(f.engine));
        if (!result.error.isEmpty()) {
            std::cerr << "save failed: " << result.error.toStdString() << "\n";
        }
        assert(result.error.isEmpty() && result.skippedIds.isEmpty());
        std::set<std::string> pointedFormats;
        for (const auto &r : f.readAll()) {
            assert(key(r.filePath) != key(rekordboxSpelling) && "no catalog names the old path in any spelling");
            if (key(r.filePath) == key(pathToUtf8(newFile))) {
                pointedFormats.insert(r.format);
            }
        }
        if (pointedFormats.size() != 3) {
            std::cerr << "pointed at the file: " << pointedFormats.size() << " catalog(s)\n";
        }
        assert(pointedFormats == (std::set<std::string>{"rekordbox", "onelibrary", "engine"})
               && "every catalog's row points at the file");
        std::cout << "case 5 (repair B finds each catalog's row by its own spelling) OK\n";
    }

    // 6. A row the finding lists that the write no longer finds fails the
    //    change, and the save puts back what it had written: here the
    //    Engine row went between the scan and the save, after export.pdb
    //    and OneLibrary were written. Never a skip that reports success
    //    with the catalogs disagreeing.
    if (runs(6)) {
        const FixtureStick f(fixture, "seabass_moved_file_vanished");
        fs::path newFile;
        domain::MovedFileFinding finding = f.relinkableRekordboxFinding(newFile);
        assert(finding.rows.size() == 2);
        domain::Track gone = finding.rows[0];
        gone.format = "engine";
        gone.sourceId = "999999";
        finding.rows.push_back(gone);
        write(newFile, "audio bytes");
        finding.candidates.push_back({fileAt(newFile), domain::MovedFileCandidate::Confidence::High, "the same"});
        const fs::path pdb = f.pioneer / "rekordbox" / "export.pdb";
        const std::string pdbBefore = read(pdb);
        const std::set<std::string> before = f.snapshot();
        auto change = std::make_shared<RelinkMovedFileChange>(pathToQString(f.pioneer), pathToQString(f.engine),
                                                              finding, finding.candidates[0].file);
        const auto result = save({change}, pathToQString(f.pioneer), pathToQString(f.engine));
        if (result.error.isEmpty()) {
            std::cerr << "the save succeeded with a row missing\n";
        }
        assert(!result.error.isEmpty() && result.appliedIds.isEmpty());
        assert(result.error.contains("Engine") && "the failure names the catalog");
        assert(result.rolledBack && "and everything it had written went back");
        assert(read(pdb) == pdbBefore && "export.pdb as it was");
        assert(f.snapshot() == before && "every catalog as it was");
        std::cout << "case 6 (a row gone since the scan fails the relink, and nothing stays written) OK\n";
    }

    // 7. Repair B checks the file is still the one the scan matched, as
    //    repair A does: another size refuses it. And a file back at the
    //    old path refuses it too: the catalogs already resolve there.
    if (runs(7)) {
        const FixtureStick f(fixture, "seabass_moved_file_relink_changed");
        fs::path newFile;
        const domain::MovedFileFinding finding = f.relinkableRekordboxFinding(newFile);
        assert(finding.rows.size() == 2);
        write(newFile, "audio bytes");
        const domain::Track file = fileAt(newFile);
        const std::set<std::string> before = f.snapshot();
        const auto relink = [&]() {
            return save({std::make_shared<RelinkMovedFileChange>(pathToQString(f.pioneer), pathToQString(f.engine),
                                                                 finding, file)},
                        pathToQString(f.pioneer), pathToQString(f.engine));
        };

        write(newFile, "audio bytes, and more");
        auto result = relink();
        if (!result.error.contains("changed since the scan")) {
            std::cerr << "a changed file: \"" << result.error.toStdString() << "\"\n";
        }
        assert(result.error.contains("changed since the scan"));
        assert(f.snapshot() == before);

        write(newFile, "audio bytes");
        // The old name reads as not there, and this Mac only cannot open it
        // (#477).
        infrastructure::doubtAboutNameForTesting = [&](const fs::path &path) {
            return path.filename() == pathFromUtf8(finding.expectedPath).filename()
                ? infrastructure::nameTroubleCode(infrastructure::NameTrouble::Unopenable)
                : std::error_code();
        };
        result = relink();
        infrastructure::doubtAboutNameForTesting = nullptr;
        if (!result.error.contains("cannot be told") || f.snapshot() != before) {
            std::cerr << "an old name this Mac cannot open: \"" << result.error.toStdString() << "\"\n";
        }
        assert(result.error.contains("cannot be told"));
        assert(f.snapshot() == before);

        write(pathFromUtf8(finding.expectedPath), "back where the catalogs expect it");
        result = relink();
        if (!result.error.contains("there again")) {
            std::cerr << "a file back at the old path: \"" << result.error.toStdString() << "\"\n";
        }
        assert(result.error.contains("there again"));
        assert(f.snapshot() == before);
        std::cout << "case 7 (repair B refuses a file changed since the scan, or an old path found again) OK\n";
    }

    // Ten files moved back by one save, as Move All Back stages them: the
    // stick, where each one is now, and the save's record.
    struct TenMoved
    {
        std::unique_ptr<ScratchStick> scratch;
        fs::path pioneer;
        std::vector<fs::path> expected;
        std::vector<fs::path> moved;
        SaveLoopResult result;
    };
    const auto tenMovedBack = [](const std::string &name) {
        TenMoved t;
        t.scratch = std::make_unique<ScratchStick>(seabass::testing::scratchRoot() / name);
        const fs::path &stick = t.scratch->path;
        t.pioneer = stick / "PIONEER";
        write(t.pioneer / "rekordbox" / "export.pdb", "pdb");
        std::vector<std::shared_ptr<PendingChange>> changes;
        for (int i = 0; i < 10; ++i) {
            const std::string name = "Track" + std::to_string(i) + ".mp3";
            t.expected.push_back(stick / "Contents" / "Old" / name);
            t.moved.push_back(stick / "Contents" / "New" / name);
            write(t.moved.back(), "audio " + std::to_string(i));
            domain::MovedFileFinding finding;
            finding.expectedPath = pathToUtf8(t.expected.back());
            finding.rows = {row("rekordbox", std::to_string(i + 1), finding.expectedPath, name)};
            finding.candidates.push_back(
                {fileAt(t.moved.back()), domain::MovedFileCandidate::Confidence::High, "the same"});
            changes.push_back(std::make_shared<RelocateMovedFileChange>(finding, finding.candidates[0].file, pathToQString(t.pioneer)));
        }
        t.result = save(changes, pathToQString(t.pioneer), {});
        assert(t.result.error.isEmpty() && t.result.appliedIds.size() == 10);
        for (int i = 0; i < 10; ++i) {
            assert(fs::is_regular_file(t.expected[i]) && !fs::exists(t.moved[i]));
        }
        return t;
    };
    const auto allTenWhereTheSaveLeftThem = [](const TenMoved &t) {
        for (size_t i = 0; i < 10; ++i) {
            if (!fs::is_regular_file(t.expected[i]) || read(t.expected[i]) != "audio " + std::to_string(i)) {
                std::cerr << "file " << i << " is not where the save left it\n";
                return false;
            }
        }
        return true;
    };

    // 8. An undo of the ten that meets an obstacle at one of them (a file
    //    put where one of them goes back to) moves none of them: Undo is
    //    all or nothing for moves too, and says it failed.
    if (runs(8)) {
        TenMoved t = tenMovedBack("seabass_moved_file_undo_obstacle");
        write(t.moved[4], "someone else's file");
        const auto undone =
            save({std::make_shared<RestoreBackupsChange>(t.result.backups)}, pathToQString(t.pioneer), {});
        assert(!undone.error.isEmpty() && "the undo failed, and says so");
        assert(allTenWhereTheSaveLeftThem(t) && "all ten where they were before the undo");
        assert(read(t.moved[4]) == "someone else's file" && "the obstacle untouched");
        for (size_t i = 0; i < 10; ++i) {
            assert(i == 4 || !fs::exists(t.moved[i]));
        }
        std::cout << "case 8 (an undo that meets an obstacle at one of ten moves leaves all ten) OK\n";
    }

    // 9. An undo whose note of a move fails partway (the pre-restore
    //    record's manifest cannot be written, as on a full stick) moves
    //    back what it had moved and reports the failure: no file stays
    //    where half an undo left it, and no exception leaves restore().
    if (runs(9)) {
        TenMoved t = tenMovedBack("seabass_moved_file_undo_note_fails");
        // A folder, with a file in it, where the manifest's write goes
        // first (writeFileDurablyAtomic's temporary file): the write fails
        // as it would on a full stick, and the record stays removable.
        std::vector<fs::path> blocks;
        infrastructure::backup::FilesystemBackupStore::setBeforeRestoreMoveForTesting(
            [&](const std::string &recordDir, std::size_t index) {
                if (index == 4) {
                    const fs::path block = pathFromUtf8(recordDir) / ".manifest.tmp-seabass-write";
                    write(block / "in the way", "x");
                    blocks.push_back(block);
                }
            });
        const auto unlock = [&]() {
            for (const auto &block : blocks) {
                std::error_code ec;
                fs::remove_all(block, ec);
            }
            blocks.clear();
        };
        const auto undone =
            save({std::make_shared<RestoreBackupsChange>(t.result.backups)}, pathToQString(t.pioneer), {});
        unlock();
        assert(!undone.error.isEmpty() && "the undo failed, and says so");
        if (!allTenWhereTheSaveLeftThem(t)) {
            std::cerr << "undo error: " << undone.error.toStdString() << "\n";
        }
        assert(allTenWhereTheSaveLeftThem(t) && "all ten where they were before the undo");
        for (size_t i = 0; i < 10; ++i) {
            assert(!fs::exists(t.moved[i]));
        }

        // The store itself, called directly: a bool, not an exception.
        infrastructure::backup::FilesystemBackupStore store(t.result.backups[0].backupDir.toStdString());
        bool threw = false;
        bool restored = true;
        try {
            restored = store.restore(t.result.backups[0].id.toStdString());
        } catch (const std::exception &e) {
            threw = true;
            std::cerr << "restore() threw: " << e.what() << "\n";
        }
        unlock();
        infrastructure::backup::FilesystemBackupStore::setBeforeRestoreMoveForTesting({});
        assert(!threw && !restored && !store.lastRestoreError().empty());
        assert(allTenWhereTheSaveLeftThem(t) && "and again all ten where they were");
        std::cout << "case 9 (an undo whose move note fails partway moves back what it moved) OK\n";
    }

    // 10. A note of a move holds the file's size, and Undo refuses to move
    //     back a file of another size: the stick changed since (a
    //     rekordbox export rewrote it, someone replaced it), and moving
    //     that file away is not undoing this save.
    if (runs(10)) {
        TenMoved t = tenMovedBack("seabass_moved_file_undo_other_file");
        write(t.expected[7], "a different file, replaced since the save");
        const auto undone =
            save({std::make_shared<RestoreBackupsChange>(t.result.backups)}, pathToQString(t.pioneer), {});
        if (!undone.error.contains("bytes")) {
            std::cerr << "undo of a replaced file: \"" << undone.error.toStdString() << "\"\n";
        }
        assert(!undone.error.isEmpty() && undone.error.contains("bytes") && "refused, saying why");
        assert(read(t.expected[7]) == "a different file, replaced since the save" && !fs::exists(t.moved[7]));
        for (size_t i = 0; i < 10; ++i) {
            assert(i == 7 || (fs::is_regular_file(t.expected[i]) && !fs::exists(t.moved[i])));
        }
        std::cout << "case 10 (undo refuses to move back a file whose size changed) OK\n";
    }

    // 11. The same for a save that fails after the move: the file at the
    //     place it was moved to is no longer the one moved there, so the
    //     rollback leaves it and says it could not put the stick back.
    if (runs(11)) {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_moved_file_rollback_other_file");
        const fs::path &stick = scratch.path;
        const fs::path pioneer = stick / "PIONEER";
        const fs::path expected = stick / "Contents" / "Old" / "Track.mp3";
        const fs::path moved = stick / "Contents" / "New" / "Track.mp3";
        write(pioneer / "rekordbox" / "export.pdb", "pdb");
        write(moved, "audio bytes");
        domain::MovedFileFinding finding;
        finding.expectedPath = pathToUtf8(expected);
        finding.rows = {row("rekordbox", "7", pathToUtf8(expected), "Track")};
        finding.candidates.push_back({fileAt(moved), domain::MovedFileCandidate::Confidence::High, "the same"});
        const auto result =
            save({std::make_shared<RelocateMovedFileChange>(finding, finding.candidates[0].file, pathToQString(pioneer)),
                  std::make_shared<ScriptedChange>("b", [&](SaveContext &) {
                      write(expected, "replaced by something else meanwhile");
                      return ChangeOutcome::failure("the next change refused");
                  })},
                 pathToQString(pioneer), {});
        assert(result.failedId == "b");
        assert(!result.rolledBack && "the rollback could not put the stick back, and says so");
        assert(read(expected) == "replaced by something else meanwhile" && !fs::exists(moved)
               && "the other file was not moved away");
        std::cout << "case 11 (a failed save does not move back a file whose size changed) OK\n";
    }

    // 12. An undo of two saves whose second restore fails after the first
    //     moved its file back: the first one's move goes back too (the
    //     store reports it, SaveContext::noteMovedForRollback), so the
    //     undo is all or nothing across its records as well.
    if (runs(12)) {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_moved_file_undo_two_saves");
        const fs::path &stick = scratch.path;
        const fs::path pioneer = stick / "PIONEER";
        write(pioneer / "rekordbox" / "export.pdb", "pdb");
        std::vector<UndoableBackup> backups;
        std::vector<fs::path> expected;
        std::vector<fs::path> moved;
        for (int i = 0; i < 2; ++i) {
            const std::string name = "Track" + std::to_string(i) + ".mp3";
            expected.push_back(stick / "Contents" / "Old" / name);
            moved.push_back(stick / "Contents" / "New" / name);
            write(moved.back(), "audio " + std::to_string(i));
            domain::MovedFileFinding finding;
            finding.expectedPath = pathToUtf8(expected.back());
            finding.rows = {row("rekordbox", std::to_string(i + 1), finding.expectedPath, name)};
            finding.candidates.push_back(
                {fileAt(moved.back()), domain::MovedFileCandidate::Confidence::High, "the same"});
            const auto result = save({std::make_shared<RelocateMovedFileChange>(finding, finding.candidates[0].file, pathToQString(pioneer))},
                                     pathToQString(pioneer), {});
            assert(result.error.isEmpty() && result.backups.size() == 1);
            backups.push_back(result.backups[0]);
        }
        // The undo restores the newer record first: Track1 moves back,
        // then the older one meets an obstacle.
        write(moved[0], "someone else's file");
        const auto undone = save({std::make_shared<RestoreBackupsChange>(backups)}, pathToQString(pioneer), {});
        assert(!undone.error.isEmpty() && "the undo failed, and says so");
        if (!fs::is_regular_file(expected[1])) {
            std::cerr << "undo error: " << undone.error.toStdString() << "\n";
        }
        assert(fs::is_regular_file(expected[1]) && !fs::exists(moved[1])
               && "the first restore's move went back with the failed undo");
        assert(fs::is_regular_file(expected[0]) && read(moved[0]) == "someone else's file");
        std::cout << "case 12 (an undo of two saves that fails at the second puts the first one's move back) OK\n";
    }

    // The pre-restore records a store holds, by id.
    const auto preRestoreRecords = [](const TenMoved &t) {
        std::vector<std::string> ids;
        infrastructure::backup::FilesystemBackupStore store(t.result.backups[0].backupDir.toStdString());
        for (const auto &record : store.list()) {
            if (record.label == "pre-restore") {
                ids.push_back(record.id);
            }
        }
        return ids;
    };

    // 13. A rename that fails partway through an undo (a folder put where
    //     the fifth file goes back to, after the check and before the
    //     move): the four already moved go back, the undo fails saying
    //     why, nothing it had restored was kept, and no pre-restore record
    //     is left for a restore that wrote nothing.
    if (runs(13)) {
        TenMoved t = tenMovedBack("seabass_moved_file_undo_rename_fails");
        fs::path planted;
        infrastructure::backup::FilesystemBackupStore::setBeforeRestoreMoveForTesting(
            [&](const std::string &, std::size_t index) {
                if (index == 4) {
                    planted = t.moved[5];  // newest first: the fifth move is Track5
                    write(planted / "in the way", "x");
                }
            });
        const auto undone =
            save({std::make_shared<RestoreBackupsChange>(t.result.backups)}, pathToQString(t.pioneer), {});
        infrastructure::backup::FilesystemBackupStore::setBeforeRestoreMoveForTesting({});
        if (!undone.error.contains("could not move")) {
            std::cerr << "undo error: " << undone.error.toStdString() << "\n";
        }
        assert(!planted.empty() && "the fifth move was reached");
        assert(undone.error.contains("could not move") && "the failed rename is named");
        assert(undone.error.contains("Nothing it had restored was kept") && "and it is true");
        std::error_code ec;
        fs::remove_all(planted, ec);
        assert(allTenWhereTheSaveLeftThem(t) && "the four moved went back");
        for (size_t i = 0; i < 10; ++i) {
            assert(!fs::exists(t.moved[i]));
        }
        assert(preRestoreRecords(t).empty() && "a restore that wrote nothing keeps no record");
        std::cout << "case 13 (a rename failing partway through an undo moves back what it had moved) OK\n";
    }

    // 14. The stuck path: the fifth rename fails and so do the moves back.
    //     Obstacles, not permissions (a CI runner as root ignores those):
    //     a non-empty folder where the fifth file goes, and one where each
    //     file already moved has to go back to. The files that could not
    //     be put back are named, the pre-restore record that notes them is
    //     kept, and the message does NOT say nothing was kept.
    if (runs(14)) {
        TenMoved t = tenMovedBack("seabass_moved_file_undo_stuck");
        bool locked = false;
        std::vector<fs::path> planted;
        infrastructure::backup::FilesystemBackupStore::setBeforeRestoreMoveForTesting(
            [&](const std::string &, std::size_t index) {
                if (index == 4) {
                    // Newest first: Track9 to Track6 have moved, Track5 is next.
                    planted.push_back(t.moved[5]);
                    for (int i = 6; i < 10; ++i) {
                        planted.push_back(t.expected[i]);
                    }
                    for (const auto &folder : planted) {
                        write(folder / "in the way", "x");
                    }
                    locked = true;
                }
            });
        const auto undone =
            save({std::make_shared<RestoreBackupsChange>(t.result.backups)}, pathToQString(t.pioneer), {});
        infrastructure::backup::FilesystemBackupStore::setBeforeRestoreMoveForTesting({});
        std::error_code ec;
        for (const auto &folder : planted) {
            fs::remove_all(folder, ec);
        }
        std::cerr << "undo error: " << undone.error.toStdString() << "\n";
        assert(locked && "the fifth move was reached");
        assert(!undone.error.isEmpty());
        assert(!undone.error.contains("Nothing it had restored was kept") && "not said when it is not true");
        assert(undone.error.contains("could not be returned"));
        // Track9 to Track6 were moved and are stuck where the undo put
        // them: each named, as the store spells a path (the platform's
        // own separators: backslashes on Windows).
        for (int i = 6; i < 10; ++i) {
            assert(fs::is_regular_file(t.moved[i]) && !fs::exists(t.expected[i]));
            assert(undone.error.contains(QString::fromStdString(pathToUtf8(t.moved[i]))) && "each stuck file is named");
        }
        for (int i = 0; i < 5; ++i) {
            assert(fs::is_regular_file(t.expected[i]) && "the moves not reached were not made");
        }
        assert(preRestoreRecords(t).size() == 1 && "the record noting the stuck moves is kept");
        std::cout << "case 14 (moves that cannot be put back are named and their record kept) OK\n";
    }

    // 15. An Engine row is found by its own path, and by the disk's
    //     spelling of it when no row has that path (#103 review). Seabass
    //     writes a row it adds in the disk's spelling (createEngineTrack
    //     asks the filesystem), and its readback, playlist edits and copy
    //     analysis look it up by the rekordbox row's path, which may spell
    //     a folder otherwise: rekordbox made "ABBA", a later row says
    //     "Abba". And two rows that differ only in a folder's case are two
    //     rows: each is found by its own path, never the other's.
    if (runs(15)) {
        const FixtureStick f(fixture, "seabass_moved_file_engine_spellings");
        std::vector<std::string> ids;
        for (const auto &r : f.readAll()) {
            if (r.format == "engine" && !r.filePath.empty() && ids.size() < 3) {
                ids.push_back(r.sourceId);
            }
        }
        assert(ids.size() == 3 && "three Engine rows");
        // On disk the folder is "ABBA". A disk that does not tell case
        // apart finds it as "Abba" too; elsewhere a link stands in.
        const fs::path disk = f.stick / "Contents" / "ABBA";
        const fs::path other = f.stick / "Contents" / "Abba";
        fs::create_directories(disk);
        if (!fs::exists(other)) {
            const std::string notLinked = seabass::testing::linkFolder(disk, other);
            if (!notLinked.empty()) {
                std::cerr << notLinked << "\n";
            }
            assert(notLinked.empty());
        }
        assert(fs::equivalent(disk, other));
        write(disk / "added.mp3", "audio bytes");
        write(disk / "twice.mp3", "audio bytes");

        const std::string engine = pathToUtf8(f.engine);
        // A row in the disk's spelling, as Seabass adds one.
        spellEngineRow(f.engine, ids[0], "../Contents/ABBA/added.mp3");
        // Two rows for one file, its folder in two spellings.
        spellEngineRow(f.engine, ids[1], "../Contents/ABBA/twice.mp3");
        spellEngineRow(f.engine, ids[2], "../Contents/Abba/twice.mp3");
        const auto idsOf = [&](const fs::path &file) {
            std::vector<std::string> found;
            for (const std::int64_t id : infrastructure::engine::engineTrackIdsForFile(engine, engine, pathToUtf8(file))) {
                found.push_back(std::to_string(id));
            }
            return found;
        };
        const auto said = [](const std::vector<std::string> &found) {
            std::string out;
            for (const auto &id : found) {
                out += (out.empty() ? "" : ",") + id;
            }
            return "[" + out + "]";
        };

#if defined(_WIN32) && defined(__GLIBCXX__)
        // libstdc++ on Windows (a MinGW build) does not ask Windows for a
        // path's final spelling: fs::relative() keeps "Abba" as given, so
        // the disk's spelling is never tried and a row is found only by
        // its own. A limit of the product built so, asserted to see the
        // day it changes (#185). MSVC's asks Windows, as the shipped
        // build does.
        const bool findsTheDisksSpelling = false;
        std::cout << "case 15: under MinGW a row is found by its own spelling only (libstdc++'s fs::relative() "
                     "keeps the letters it is given)\n";
#else
        const bool findsTheDisksSpelling = true;
#endif
        const auto byOtherSpelling = idsOf(other / "added.mp3");
        const std::vector<std::string> expectedByOther =
            findsTheDisksSpelling ? std::vector<std::string>{ids[0]} : std::vector<std::string>{};
        if (byOtherSpelling != expectedByOther) {
            std::cerr << "Abba/added.mp3 found " << said(byOtherSpelling) << ", expected " << said(expectedByOther) << "\n";
        }
        assert(byOtherSpelling == expectedByOther && "found through another spelling of its folder, where the system is asked");
        assert(idsOf(disk / "added.mp3") == std::vector<std::string>{ids[0]} && "and through its own");

        const auto upper = idsOf(disk / "twice.mp3");
        const auto mixed = idsOf(other / "twice.mp3");
        if (upper != std::vector<std::string>{ids[1]} || mixed != std::vector<std::string>{ids[2]}) {
            std::cerr << "ABBA/twice.mp3 found " << said(upper) << " (row " << ids[1] << "), Abba/twice.mp3 found "
                      << said(mixed) << " (row " << ids[2] << ")\n";
        }
        assert(upper == std::vector<std::string>{ids[1]} && mixed == std::vector<std::string>{ids[2]}
               && "two rows that differ only in case: each found by its own path");

        // And pointed elsewhere the same way: through another spelling,
        // and only the row of the spelling given.
        assert(infrastructure::engine::setEngineTrackPath(engine, engine, pathToUtf8(other / "added.mp3"),
                                                          pathToUtf8(disk / "moved.mp3"))
               == (findsTheDisksSpelling ? 1 : 0));
        assert(seabass::testing::sqlScalar(pathToUtf8(f.engine / "Database2" / "m.db"),
                                           "SELECT count(*) FROM Track WHERE id = " + ids[0] + " AND path = '../Contents/ABBA/"
                                               + (findsTheDisksSpelling ? "moved" : "added") + ".mp3';")
               == 1);
        assert(infrastructure::engine::setEngineTrackPath(engine, engine, pathToUtf8(other / "twice.mp3"),
                                                          pathToUtf8(disk / "moved twice.mp3"))
               == 1);
        assert(seabass::testing::sqlScalar(pathToUtf8(f.engine / "Database2" / "m.db"),
                                           "SELECT count(*) FROM Track WHERE id = " + ids[1]
                                               + " AND path = '../Contents/ABBA/twice.mp3';")
               == 1 && "the other row is left alone");
        std::cout << "case 15 (an Engine row is found by its own spelling first, then by the disk's) OK\n";
    }

    // 16. Moving back renames and may make a folder. In a library whose
    //     Contents is a link to the music folder on the computer both
    //     would happen in the user's own folder (#179): refused, with the
    //     reason, and nothing behind the link moves or appears. The same
    //     when only the folder the file goes into is a link.
    if (runs(16) && seabass::testing::diskHoldsNoLinks(seabass::testing::scratchRoot())) {
        std::cout << "case 16 (moving back through a link to a folder elsewhere) NOT CHECKED here: "
                     "this disk holds no links\n";
    } else if (runs(16)) {
        const fs::path music = seabass::testing::scratchRoot() / "seabass_moved_file_music";
        const fs::path elsewhere = seabass::testing::scratchRoot() / "seabass_moved_file_elsewhere";
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_moved_file_linked");
        const fs::path &stick = scratch.path;
        const fs::path pioneer = stick / "PIONEER";
        write(pioneer / "rekordbox" / "export.pdb", "pdb");
        write(music / "New" / "Track.mp3", "the user's own file");
        fs::create_directories(elsewhere);

        const auto moveBack = [&](const fs::path &expected, const fs::path &moved) {
            domain::MovedFileFinding finding;
            finding.expectedPath = pathToUtf8(expected);
            finding.rows = {row("rekordbox", "7", pathToUtf8(expected), "Track")};
            finding.candidates.push_back({fileAt(moved), domain::MovedFileCandidate::Confidence::High, "the same"});
            return save({std::make_shared<RelocateMovedFileChange>(finding, finding.candidates[0].file, pathToQString(pioneer))},
                        pathToQString(pioneer), {});
        };

        // The whole of Contents is the link.
        const std::string notLinked = seabass::testing::linkFolder(music, stick / "Contents");
        if (!notLinked.empty()) {
            std::cerr << notLinked << "\n";
        }
        assert(notLinked.empty() && "a check that cannot make its link has checked nothing");
        auto result = moveBack(stick / "Contents" / "Old" / "Track.mp3", stick / "Contents" / "New" / "Track.mp3");
        assert(!result.error.isEmpty() && result.error.contains("not moved back") && result.error.contains("link"));
        assert(read(music / "New" / "Track.mp3") == "the user's own file");
        assert(!fs::exists(music / "Old") && "no folder made behind the link");
        const std::string notUnlinked = seabass::testing::unlinkFolder(stick / "Contents");
        assert(notUnlinked.empty());

        // Only the folder it would go into is a link: the file is the
        // stick's own and stays where it is.
        write(stick / "Contents" / "New" / "Track.mp3", "on the stick");
        const std::string notLinkedOld = seabass::testing::linkFolder(elsewhere, stick / "Contents" / "Old");
        assert(notLinkedOld.empty());
        result = moveBack(stick / "Contents" / "Old" / "Sub" / "Track.mp3", stick / "Contents" / "New" / "Track.mp3");
        assert(!result.error.isEmpty() && result.error.contains("Nothing is moved back") && result.error.contains("link"));
        assert(read(stick / "Contents" / "New" / "Track.mp3") == "on the stick");
        assert(fs::is_empty(elsewhere) && "nothing made or moved behind the link");
        const std::string notUnlinkedOld = seabass::testing::unlinkFolder(stick / "Contents" / "Old");
        assert(notUnlinkedOld.empty());

        // With no link anywhere, the same move lands as case 1's does.
        result = moveBack(stick / "Contents" / "Old" / "Sub" / "Track.mp3", stick / "Contents" / "New" / "Track.mp3");
        assert(result.error.isEmpty());
        assert(read(stick / "Contents" / "Old" / "Sub" / "Track.mp3") == "on the stick");
        assert(read(music / "New" / "Track.mp3") == "the user's own file");
        std::error_code ec;
        fs::remove_all(music, ec);
        fs::remove_all(elsewhere, ec);
        std::cout << "case 16 (moving back through a link to a folder elsewhere is refused, nothing there moves) OK\n";
    }

    // 17. Where the DJ first put the cue points goes with a relinked file
    //     (#192): a record under the old name would read as a track's that
    //     is no longer on the stick, and the next move would take
    //     Seabass's own place for the DJ's.
    if (runs(17)) {
        using Status = infrastructure::local::CueOriginsLookup::Status;
        const FixtureStick f(fixture, "seabass_moved_file_origins");
        const std::string root = infrastructure::paths::normalStickRootForCatalogPath(pathToUtf8(f.pioneer));
        infrastructure::local::StickCueOriginsStore store(pathFromUtf8(root));
        const auto require = [](bool ok, const std::string &what) {
            if (!ok) {
                std::cerr << "case 17 FAILED: " << what << "\n";
                std::exit(1);
            }
        };
        const auto keyOf = [&](const std::string &file) {
            return key(application::stickRelativePathOf(file, root));
        };
        const auto line = [](const std::string &library, int pad, double first, double last) {
            domain::CueOrigin out;
            out.library = library;
            out.origin.kind = domain::CuePoint::Kind::Hot;
            out.origin.hotCueNumber = pad;
            out.origin.positionMs = first;
            out.lastMs = last;
            out.movedBy = out.lastBy = "align-cues";
            out.firstUnix = out.lastUnix = 1;
            return out;
        };
        const auto linesAt = [&](const std::string &file) {
            const auto found = store.find(keyOf(file));
            return found.status == Status::Found ? found.record.cues : std::vector<domain::CueOrigin>{};
        };

        fs::path rekordboxFile;
        domain::MovedFileFinding rekordboxFinding = f.relinkableRekordboxFinding(rekordboxFile);
        require(rekordboxFinding.rows.size() == 2, "a relinkable rekordbox track");
        write(rekordboxFile, "audio bytes");
        domain::MovedFileFinding engineFinding;
        for (const auto &r : f.readAll()) {
            if (r.format == "engine" && !r.filePath.empty() && key(r.filePath) != key(rekordboxFinding.expectedPath)) {
                engineFinding.expectedPath = r.filePath;
                engineFinding.rows = {r};
                break;
            }
        }
        require(engineFinding.rows.size() == 1, "an Engine row");
        const fs::path engineFile = f.stick / "Contents" / "Moved" / "engine one.mp3";
        write(engineFile, "other audio bytes");
        const std::string oldRb = rekordboxFinding.expectedPath;
        const std::string newRb = pathToUtf8(rekordboxFile);
        const std::string oldEn = engineFinding.expectedPath;
        const std::string newEn = pathToUtf8(engineFile);
        const auto relink = [&](const domain::MovedFileFinding &finding, const fs::path &file) {
            return std::make_shared<RelinkMovedFileChange>(pathToQString(f.pioneer), pathToQString(f.engine), finding,
                                                           fileAt(file));
        };
        const auto undo = [&](const SaveLoopResult &of) {
            const auto undone = save({std::make_shared<RestoreBackupsChange>(of.backups)}, pathToQString(f.pioneer),
                                     pathToQString(f.engine));
            require(undone.error.isEmpty(), "the undo lands: " + undone.error.toStdString());
        };

        // The rekordbox libraries' lines, and Engine's own of a track only
        // Engine has; what is under the new name already stays, before them.
        const domain::CueOrigin device = line("rekordbox:pioneer/a.dat", 1, 4298, 4310);
        const domain::CueOrigin one = line("onelibrary:pioneer/b.dat", 2, 100, 120);
        const domain::CueOrigin engine = line("engine", 1, 500, 510);
        const domain::CueOrigin gone = line("rekordbox:pioneer/c.dat", 3, 700, 710);
        const domain::CueOrigin earlier = line("engine", 4, 900, 910);
        store.keep({keyOf(oldRb), "/old", {device, one}});
        store.keep({keyOf(oldEn), "/old", {engine, gone}});
        store.keep({keyOf(newEn), "/earlier", {earlier}});

        // A pulled stick: the lines are under the new name before any row
        // is, and stay under the old one until the save ends.
        const std::string pdbBefore = read(f.pioneer / "rekordbox" / "export.pdb");
        bool ahead = false;
        infrastructure::local::setCueOriginsAfterWriteHookForTesting([&](const std::string &) {
            if (!ahead && linesAt(newRb).size() == 2) {
                ahead = linesAt(oldRb).size() == 2 && read(f.pioneer / "rekordbox" / "export.pdb") == pdbBefore;
                require(ahead, "the new name has the lines first, the old name still has them");
            }
        });
        const auto result = save({relink(rekordboxFinding, rekordboxFile), relink(engineFinding, engineFile)},
                                 pathToQString(f.pioneer), pathToQString(f.engine));
        infrastructure::local::setCueOriginsAfterWriteHookForTesting({});
        require(result.error.isEmpty() && result.appliedIds.size() == 2, "the relinks land");
        require(linesAt(newRb) == std::vector<domain::CueOrigin>{device, one}, "the rekordbox lines have the new name");
        require(ahead, "written before the rows were");
        require(store.find(keyOf(newRb)).record.stickPath == "/" + application::stickRelativePathOf(newRb, root),
                "with the new path");
        require(store.find(keyOf(oldRb)).status == Status::None, "nothing is left under the old one");
        require(linesAt(newEn) == std::vector<domain::CueOrigin>{earlier, engine}, "Engine's lines follow the ones there");
        require(linesAt(oldEn) == std::vector<domain::CueOrigin>{gone}, "a library not pointed keeps its lines");
        undo(result);
        require(linesAt(oldRb) == std::vector<domain::CueOrigin>{device, one} && linesAt(newRb).empty()
                    && linesAt(oldEn) == std::vector<domain::CueOrigin>{engine, gone}
                    && linesAt(newEn) == std::vector<domain::CueOrigin>{earlier},
                "Undo puts every record back");

        // A cue moved by an earlier change of the same save, in the
        // scratch copy of m.db or not: its line goes along.
        domain::CuePoint was;
        was.kind = domain::CuePoint::Kind::Hot;
        was.hotCueNumber = 1;
        was.positionMs = 510;
        domain::CuePoint to = was;
        to.positionMs = 530;
        for (const bool scratch : {false, true}) {
            const auto moveCue = std::make_shared<ScriptedChange>("move", [&](SaveContext &ctx) {
                FormatWriteSession &session =
                    sharedFormatWriteSession(ctx, "engine", pathToUtf8(f.engine), scratch ? 1000 : 1, "test");
                require(session.usesScratch() == scratch, "m.db is written where the case says");
                recordCueMoves(ctx, pathToUtf8(f.engine), engineFinding.rows.front(), "engine", {was}, {to}, "align-cues");
                return ChangeOutcome::success();
            });
            const auto both = save({moveCue, relink(engineFinding, engineFile)}, pathToQString(f.pioneer),
                                   pathToQString(f.engine));
            require(both.error.isEmpty() && both.appliedIds.size() == 2, "a move and a relink in one save land");
            const auto joined = linesAt(newEn);
            require(joined.size() == 2 && joined[1].origin.positionMs == 500 && joined[1].lastMs == 530,
                    "the relinked track has the line as the move left it");
            require(linesAt(oldEn) == std::vector<domain::CueOrigin>{gone}, "and the old name has not");
            undo(both);
        }

        // A relink that is refused leaves the records alone.
        write(pathFromUtf8(oldEn), "back again");
        const auto refused = save({relink(engineFinding, engineFile)}, pathToQString(f.pioneer), pathToQString(f.engine));
        require(refused.appliedIds.isEmpty(), "a file back at the old name refuses the relink");
        require(linesAt(oldEn) == std::vector<domain::CueOrigin>{engine, gone}, "and its lines stay");
        fs::remove(pathFromUtf8(oldEn));
        domain::MovedFileFinding tooMany = engineFinding;
        tooMany.rows.push_back(tooMany.rows.front());
        const auto failed = save({relink(tooMany, engineFile)}, pathToQString(f.pioneer), pathToQString(f.engine));
        require(failed.appliedIds.isEmpty(), "a row that is gone fails the relink");
        require(linesAt(oldEn) == std::vector<domain::CueOrigin>{engine, gone}
                    && linesAt(newEn) == std::vector<domain::CueOrigin>{earlier},
                "and the records are as they were");

        // One that cannot be read stays where it is, and the relink lands:
        // under the old name, then under the new one.
        for (const std::string &damagedName : {oldEn, newEn}) {
            const fs::path file = infrastructure::local::cueOriginsFile(pathFromUtf8(root), keyOf(damagedName));
            const std::string good = read(file);
            std::string bad = good;
            const std::string path = damagedName == oldEn ? "/old" : "/earlier";
            bad.replace(bad.find(path), path.size(), std::string(path.size(), 'z'));
            write(file, bad);
            const auto landed = save({relink(engineFinding, engineFile)}, pathToQString(f.pioneer),
                                     pathToQString(f.engine));
            require(landed.error.isEmpty() && landed.appliedIds.size() == 1, "a damaged record never stops a relink");
            require(read(file) == bad, "and is not written over");
            require(linesAt(damagedName == oldEn ? newEn : oldEn).size() == (damagedName == oldEn ? 1u : 2u),
                    "nor is the other name's");
            undo(landed);
            write(file, good);
        }
        std::cout << "case 17 (a relinked file keeps the first places of its cue points) OK\n";
    }

    // 18. export.pdb stores a relinked file as OneLibrary stores it, from
    //     the strings (#187): through a link inside the stick, the link's
    //     spelling, where fs::relative() stored its target's.
    if (runs(18)) {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_moved_file_spelled");
        const fs::path &stick = scratch.path;
        const fs::path pioneer = stick / "PIONEER";
        write(pioneer / "rekordbox" / "export.pdb", "pdb");
        write(stick / "Contents" / "Spelled" / "Track.mp3", "audio bytes");
        if (seabass::testing::diskHoldsNoLinks(stick)) {
            std::cout << "case 18: a file reached through a link inside the stick NOT CHECKED here: "
                         "this disk holds no links\n";
        } else {
            const std::string notLinked =
                seabass::testing::linkFolder(stick / "Contents" / "Spelled", stick / "Contents" / "SpelledLink");
            if (!notLinked.empty()) {
                std::cerr << notLinked << "\n";
            }
            assert(notLinked.empty() && "a check that cannot make its link has checked nothing");
            const std::string stored =
                rekordboxPathOnStick(pathToUtf8(pioneer), pathToUtf8(stick / "Contents" / "SpelledLink" / "Track.mp3"));
            const std::string notUnlinked = seabass::testing::unlinkFolder(stick / "Contents" / "SpelledLink");
            assert(notUnlinked.empty());
            if (stored != "/Contents/SpelledLink/Track.mp3") {
                std::cerr << "export.pdb would store \"" << stored << "\"\n";
            }
            assert(stored == "/Contents/SpelledLink/Track.mp3" && "the spelling asked for, not the link's target's");
        }
        assert(rekordboxPathOnStick(pathToUtf8(pioneer), pathToUtf8(stick / "Contents" / "A" / "b.mp3"))
               == "/Contents/A/b.mp3");
        // A file beside the stick has no path there, and neither catalog
        // is pointed at it: refused at scan time, before export.pdb is
        // read, where a full path would have been stored.
        const std::string beside = pathToUtf8(stick.parent_path() / "Beside" / "Track.mp3");
        assert(rekordboxPathOnStick(pathToUtf8(pioneer), beside).empty());
        for (const char *format : {"rekordbox", "onelibrary"}) {
            domain::Track row;
            row.format = format;
            row.filePath = pathToUtf8(stick / "Contents" / "Gone" / "Track.mp3");
            row.sourceId = "1";
            domain::MovedFileFinding finding;
            finding.expectedPath = row.filePath;
            finding.rows = {row};
            const std::string refusal = relinkRefusalFor(pathToQString(pioneer), finding, beside);
            if (refusal.find("not on the stick") == std::string::npos) {
                std::cerr << format << ": a file beside the stick: \"" << refusal << "\"\n";
            }
            assert(refusal.find("not on the stick") != std::string::npos);
        }
        std::cout << "case 18 (export.pdb stores a relinked file's own spelling, as OneLibrary does) OK\n";
    }

    // 19. A relink to a file beside the stick that reaches Save without the
    //     scan's refusal (staged as it is, relinkRefusalFor() never asked)
    //     fails at Save before export.pdb is written, and nothing stays
    //     written (#187: the check again in apply()).
    if (runs(19)) {
        const FixtureStick f(fixture, "seabass_moved_file_beside");
        fs::path onStick;
        domain::MovedFileFinding finding = f.relinkableRekordboxFinding(onStick);
        assert(finding.rows.size() == 2);
        const fs::path besideDir = f.stick.parent_path() / "seabass_moved_file_beside-elsewhere";
        const fs::path beside = besideDir / onStick.filename();
        write(beside, "audio bytes");
        finding.candidates.push_back({fileAt(beside), domain::MovedFileCandidate::Confidence::High, "the same"});
        assert(relinkRefusalFor(pathToQString(f.pioneer), finding, pathToUtf8(beside)).find("not on the stick")
                   != std::string::npos
               && "precondition: the scan would have refused it");
        const fs::path pdb = f.pioneer / "rekordbox" / "export.pdb";
        const std::string pdbBefore = read(pdb);
        const std::set<std::string> before = f.snapshot();
        auto change = std::make_shared<RelinkMovedFileChange>(pathToQString(f.pioneer), pathToQString(f.engine),
                                                              finding, finding.candidates[0].file);
        const auto result = save({change}, pathToQString(f.pioneer), pathToQString(f.engine));
        if (!result.error.contains("not on the stick")) {
            std::cerr << "a relink beside the stick at Save: \"" << result.error.toStdString() << "\"\n";
        }
        assert(result.error.contains("not on the stick") && result.appliedIds.isEmpty());
        assert(read(pdb) == pdbBefore && "export.pdb as it was");
        assert(f.snapshot() == before && "every catalog as it was");
        std::error_code ec;
        fs::remove_all(besideDir, ec);
        std::cout << "case 19 (a relink beside the stick fails at Save, nothing written) OK\n";
    }

    // 20. The relink's analysis (#551 review): a set with an empty .EXT
    //     stays where it is and the relink goes on, the summary saying so
    //     (M2, S4); and a cue point removed in the same save as the relink,
    //     before it or after it, is gone from the files the rows name when
    //     the save is done (M1).
    if (runs(20)) {
        const auto setUp = [&](const std::string &name, fs::path &file, std::string &oldDat) {
            auto f = std::make_unique<FixtureStick>(fixture, name);
            domain::MovedFileFinding finding = f->relinkableRekordboxFinding(file);
            assert(finding.rows.size() == 2);
            write(file, "audio bytes");
            finding.candidates.push_back({fileAt(file), domain::MovedFileCandidate::Confidence::High, "the same"});
            for (const auto &r : finding.rows) {
                if (r.format == "rekordbox") {
                    oldDat = r.analysisFile;
                }
            }
            assert(!oldDat.empty());
            return std::make_pair(std::move(f), finding);
        };
        const auto namedNow = [](const FixtureStick &f, const fs::path &file, const std::string &format) {
            for (const auto &r : f.readAll()) {
                if (r.format == format && key(r.filePath) == key(pathToUtf8(file))) {
                    return r;
                }
            }
            return domain::Track{};
        };
        {
            fs::path file;
            std::string oldDat;
            auto [f, finding] = setUp("seabass_moved_file_20a", file, oldDat);
            const fs::path ext = f->stick / pathFromUtf8(oldDat.substr(1, oldDat.size() - 4) + "EXT");
            assert(fs::exists(ext) && "the set has an .EXT");
            testing::ownAnalysisFile(ext);  // not the fixture's, which it is a link to
            std::ofstream(ext, std::ios::binary | std::ios::trunc).flush();
            auto change = std::make_shared<RelinkMovedFileChange>(pathToQString(f->pioneer), pathToQString(f->engine), finding,
                                                                  finding.candidates[0].file);
            const auto result = save({change}, pathToQString(f->pioneer), pathToQString(f->engine));
            if (!result.error.isEmpty() || !result.skippedIds.isEmpty()) {
                std::cerr << "FAILED: case 20, an empty .EXT failed the relink: " << result.error.toStdString() << "\n";
                return 1;
            }
            if (namedNow(*f, file, "rekordbox").analysisFile != oldDat || namedNow(*f, file, "onelibrary").analysisFile != oldDat) {
                std::cerr << "FAILED: case 20, the rows do not name the analysis where it stayed\n";
                return 1;
            }
            if (!result.notes.join("\n").contains(QStringLiteral("its analysis stays"))) {
                std::cerr << "FAILED: case 20, the summary does not say the analysis stayed: "
                          << result.notes.join(" | ").toStdString() << "\n";
                return 1;
            }
            std::cout << "  an empty .EXT: relinked, the analysis stays, said: OK\n";
        }
        for (const bool relinkFirst : {true, false}) {
            fs::path file;
            std::string oldDat;
            auto [f, finding] = setUp(std::string("seabass_moved_file_20") + (relinkFirst ? "r" : "c"), file, oldDat);
            domain::Track row;
            for (const auto &r : finding.rows) {
                if (r.format == "rekordbox") {
                    row = r;
                }
            }
            // A hot cue it has removed, or, with none, one added on pad A.
            const auto hot = std::find_if(row.cues.begin(), row.cues.end(),
                                          [](const auto &c) { return c.kind == domain::CuePoint::Kind::Hot; });
            const bool added = hot == row.cues.end();
            domain::CuePoint cue;
            cue.kind = domain::CuePoint::Kind::Hot;
            cue.hotCueNumber = 1;
            cue.positionMs = 1234.0;
            if (!added) {
                cue = *hot;
            }
            std::shared_ptr<PendingChange> edit =
                added ? std::shared_ptr<PendingChange>(std::make_shared<AddCueChange>(
                            QStringLiteral("rekordbox"), pathToQString(f->pioneer), QString::fromStdString(row.sourceId), 1234.0,
                            QStringLiteral("hot"), 1, QStringLiteral("#FF0000"), QString(), false, 0.0,
                            QString::fromStdString(row.title)))
                      : std::shared_ptr<PendingChange>(std::make_shared<gui::RemoveJunkCueChange>(
                            pathToQString(f->pioneer), row, std::vector<domain::CuePoint>{cue}));
            std::vector<std::shared_ptr<PendingChange>> changes{
                std::make_shared<RelinkMovedFileChange>(pathToQString(f->pioneer), pathToQString(f->engine), finding,
                                                        finding.candidates[0].file),
                edit};
            if (!relinkFirst) {
                std::swap(changes[0], changes[1]);
            }
            const auto result = save(changes, pathToQString(f->pioneer), pathToQString(f->engine));
            const std::string label = relinkFirst ? "the relink staged first" : "the relink staged second";
            if (!result.error.isEmpty() || result.appliedIds.size() != 2) {
                std::cerr << "FAILED: case 20, " << label << ": " << result.error.toStdString() << "\n";
                return 1;
            }
            const domain::Track now = namedNow(*f, file, "rekordbox");
            if (now.analysisFile == oldDat || fs::exists(f->stick / pathFromUtf8(oldDat.substr(1)))) {
                std::cerr << "FAILED: case 20, " << label << ": the analysis was not carried\n";
                return 1;
            }
            const auto still = [&](const std::vector<domain::CuePoint> &cues) {
                return std::any_of(cues.begin(), cues.end(), [&](const auto &c) {
                    return c.kind == cue.kind && c.hotCueNumber == cue.hotCueNumber && std::fabs(c.positionMs - cue.positionMs) < 2.0;
                });
            };
            if (still(now.cues) != added || still(namedNow(*f, file, "onelibrary").cues) != added) {
                std::cerr << "FAILED: case 20, " << label << ": the files the rows name "
                          << (added ? "lack the added cue" : "have the removed cue again") << "\n";
                return 1;
            }
            std::cout << "  a cue " << (added ? "added" : "removed") << ", " << label << ": OK\n";
        }
        std::cout << "case 20 (the relink's analysis: damaged, and with a cue edit) OK\n";
    }

    // 21. A relink and the analysis folder repair of the same song in one
    //     save (#551 review, M5, S10): relinked first, the repair has
    //     nothing left to move and says so, not that the analysis stays;
    //     repaired first, the relink carries the analysis on from where the
    //     repair put it. Either way it ends in the new path's folder. Also
    //     for a song only exportLibrary.db lists (#551 review, M7).
    if (runs(21)) {
        for (const int variant : {0, 1, 2, 3}) {
            const bool relinkFirst = variant % 2 == 0;
            const bool onlyOneLibrary = variant >= 2;
            const std::string label = std::string(relinkFirst ? "relinked first" : "repaired first")
                + (onlyOneLibrary ? ", only in exportLibrary.db" : "");
            fs::path file;
            auto f = std::make_unique<FixtureStick>(fixture, "seabass_moved_file_21" + std::to_string(variant));
            domain::MovedFileFinding finding = f->relinkableRekordboxFinding(file);
            if (onlyOneLibrary) {
                std::erase_if(finding.rows, [](const auto &r) { return r.format != "onelibrary"; });
            }
            write(file, "audio bytes");
            finding.candidates.push_back({fileAt(file), domain::MovedFileCandidate::Confidence::High, "the same"});
            const std::string root = pathToUtf8(f->stick);
            gui::AnalysisFolderFix fix;
            fix.trackPath = "/" + application::stickRelativePathOf(finding.expectedPath, root);
            for (const auto &r : finding.rows) {
                if (r.format == (onlyOneLibrary ? "onelibrary" : "rekordbox")) {
                    fix.oldDat = r.analysisFile;
                }
            }
            fix.rekordbox = !onlyOneLibrary;
            fix.oneLibrary = true;
            fix.name = QStringLiteral("the song");
            if (fix.oldDat.empty() || gui::analysisInItsFolder(fix.oldDat, fix.trackPath)) {
                std::cerr << "FAILED: case 21: the fixture's song has its analysis in its own folder, so this proves nothing\n";
                return 1;
            }
            std::vector<std::shared_ptr<PendingChange>> changes{
                std::make_shared<RelinkMovedFileChange>(pathToQString(f->pioneer), pathToQString(f->engine), finding,
                                                        finding.candidates[0].file),
                std::make_shared<gui::FixAnalysisFolderChange>(pathToQString(f->pioneer), std::vector{fix})};
            if (!relinkFirst) {
                std::swap(changes[0], changes[1]);
            }
            const auto result = save(changes, pathToQString(f->pioneer), pathToQString(f->engine));
            const QString notes = result.notes.join(" | ");
            if (!result.error.isEmpty()) {
                std::cerr << "FAILED: case 21, " << label << ": " << result.error.toStdString() << "\n";
                return 1;
            }
            const std::string newPath = "/" + application::stickRelativePathOf(pathToUtf8(file), root);
            for (const char *format : {"rekordbox", "onelibrary"}) {
                if (onlyOneLibrary && std::string(format) == "rekordbox") {
                    continue;
                }
                std::string named;
                for (const auto &r : f->readAll()) {
                    if (r.format == format && key(r.filePath) == key(pathToUtf8(file))) {
                        named = r.analysisFile;
                    }
                }
                if (named.empty() || !gui::analysisInItsFolder(named, newPath) || !fs::exists(f->stick / pathFromUtf8(named.substr(1)))) {
                    std::cerr << "FAILED: case 21, " << label << ": " << format
                              << "'s row does not name an analysis in the new path's folder (notes: " << notes.toStdString() << ")\n";
                    return 1;
                }
            }
            if (notes.contains(QStringLiteral("stays"))) {
                std::cerr << "FAILED: case 21, " << label << ": the summary says the analysis stays: " << notes.toStdString() << "\n";
                return 1;
            }
            if (relinkFirst && !notes.contains(QStringLiteral("nothing was left to move"))) {
                std::cerr << "FAILED: case 21, " << label << ": the summary does not say nothing was left to move: "
                          << notes.toStdString() << "\n";
                return 1;
            }
            std::cout << "  " << label << ": OK\n";
        }
        std::cout << "case 21 (a relink and the folder repair of one song in one save) OK\n";
    }

    // 22. (#645) Undo of a song moved back, on a stick where a library has
    //     come to name its place since. The libraries that named it before
    //     are why it was moved: they stop nothing. Any other one that lists
    //     it refuses, one that does not read is asked about.
    if (runs(22)) {
        fs::path moved;
        const FixtureStick f(fixture, "seabass_moved_file_newer_library");
        const domain::MovedFileFinding both = f.relinkableRekordboxFinding(moved);
        assert(!both.rows.empty());
        const fs::path expected = pathFromUtf8(both.expectedPath);
        const fs::path db = f.engine / "Database2" / "m.db";
        const fs::path oneLibrary = f.pioneer / "rekordbox" / "exportLibrary.db";
        const ScratchStick aside(seabass::testing::scratchRoot() / "seabass_moved_file_newer_library_aside");
        fs::create_directories(aside.path);
        std::string engineId;
        for (const auto &r : f.readAll()) {
            if (r.format == "engine") {
                assert(key(r.filePath) != key(both.expectedPath) && "the fixture's Engine library does not name the place");
                engineId = engineId.empty() ? r.sourceId : engineId;
            }
        }
        assert(!engineId.empty());
        fs::copy(f.engine, aside.path / "engine-without", fs::copy_options::recursive);
        spellEngineRow(f.engine, engineId, "../" + application::stickRelativePathOf(both.expectedPath, pathToUtf8(f.stick)));
        fs::copy(f.engine, aside.path / "engine-with", fs::copy_options::recursive);
        const auto engineIs = [&](const char *which) {
            fs::remove_all(f.engine);
            if (which != nullptr) {
                fs::copy(aside.path / which, f.engine, fs::copy_options::recursive);
            }
        };
        const QString name = QString::fromStdString(pathToUtf8(expected.filename()));
        write(moved, "audio bytes");

        const auto told = [](const char *when, const SaveLoopResult &result, bool ok) {
            if (!ok) {
                std::cerr << "FAILED, 22, " << when << ": " << result.error.toStdString() << " / "
                          << result.notes.join(QStringLiteral(" / ")).toStdString() << "\n";
            }
            return ok;
        };
        // Moves the song back to where `rows` name it.
        const auto moveBack = [&](const std::vector<domain::Track> &rows) {
            domain::MovedFileFinding finding = both;
            finding.rows = rows;
            finding.candidates = {{fileAt(moved), domain::MovedFileCandidate::Confidence::High, "the same"}};
            const auto result = save({std::make_shared<RelocateMovedFileChange>(finding, finding.candidates[0].file, pathToQString(f.pioneer))},
                                     pathToQString(f.pioneer), {});
            const bool ok = told("the save", result, result.error.isEmpty() && fs::exists(expected) && !fs::exists(moved));
            assert(ok);
            return result.backups;
        };
        const auto undo = [&](const std::vector<UndoableBackup> &backups, const UndoAsked &yes = {}) {
            const auto change = std::make_shared<RestoreBackupsChange>(backups);
            change->allowOver(yes);
            return save({change}, pathToQString(f.pioneer), {});
        };
        const auto stays = [&] { return fs::exists(expected) && read(expected) == "audio bytes" && !fs::exists(moved); };
        const auto went = [&] { return !fs::exists(expected) && fs::exists(moved) && read(moved) == "audio bytes"; };

        const auto changedSince = [](const SaveLoopResult &result) {
            return result.notes.join(QLatin1Char(' ')).contains(QStringLiteral("was changed since that save"));
        };
        // rekordbox and OneLibrary name the place, as they did before.
        engineIs(nullptr);
        std::vector<UndoableBackup> backups = moveBack(both.rows);
        const SaveLoopResult plain = undo(backups);
        const bool plainGoes = told("no other library", plain, plain.error.isEmpty() && went() && !changedSince(plain));
        assert(plainGoes);

        // An Engine library made since lists it.
        backups = moveBack(both.rows);
        engineIs("engine-with");
        const SaveLoopResult newer = undo(backups);
        const bool refused = told("an Engine library made since", newer, newer.undoOtherLibrary && newer.undoAsk.empty() && stays()
            && newer.error.contains(QStringLiteral("the Engine library")) && newer.error.contains(name)
            && newer.error.contains(QStringLiteral("away from its place")) && newer.error.contains(QStringLiteral("Moved files in Library Health")));
        assert(refused);
        // The same for a save that did not finish, and for Carry On's put-back.
        for (const bool carryOn : {false, true}) {
            const auto change = std::make_shared<RestoreBackupsChange>(backups);
            if (carryOn) {
                change->keepWrittenTimes();
            } else {
                change->compareAfterCutOff({}, false);
            }
            const SaveLoopResult result = save({change}, pathToQString(f.pioneer), {});
            const bool kept = told(carryOn ? "Carry On" : "after a cut-off save", result, result.undoOtherLibrary && stays()
                && result.error.contains(QStringLiteral("discard your changes")) == carryOn);
            assert(kept);
        }

        // It does not read: asked, and with a yes the song stays.
        write(db, std::string(8192, 'x'));
        const SaveLoopResult asked = undo(backups);
        const bool asks = told("an Engine library that does not read", asked, asked.undoAsk.size() == 1 && stays()
            && asked.error.contains(QStringLiteral("can't read the Engine library"))
            && asked.error.contains(QStringLiteral("song that save moved")) && asked.error.contains(QStringLiteral("stays where it is")));
        assert(asks);
        const SaveLoopResult yes = undo(backups, asked.undoAsk);
        const bool left = told("after the yes", yes, yes.error.isEmpty() && stays()
            && yes.notes.join(QLatin1Char(' ')).contains(QStringLiteral("One song that save moved stays where it is")));
        assert(left);
        // The yes counts only while it doesn't read: listing the song it
        // refuses, without the song nothing is in the way.
        engineIs("engine-with");
        const SaveLoopResult readsAgain = undo(backups, asked.undoAsk);
        const bool stillRefused = told("reads again and lists it", readsAgain, readsAgain.undoOtherLibrary && stays());
        assert(stillRefused);
        engineIs("engine-without");
        const SaveLoopResult without = undo(backups, asked.undoAsk);
        const bool withoutGoes = told("reads again without it", without, without.error.isEmpty() && went() && !changedSince(without));
        assert(withoutGoes);

        // There before the save, but not naming the place then.
        backups = moveBack(both.rows);
        engineIs("engine-with");
        const SaveLoopResult since = undo(backups);
        const bool sinceRefused = told("an Engine library that names it only since", since, since.undoOtherLibrary && stays());
        assert(sinceRefused);

        // A record by a Seabass that did not note who named the place: as
        // before, with a line in the log.
        const fs::path note = pathFromUtf8(backups[0].backupDir.toStdString()) / pathFromUtf8(backups[0].id.toStdString()) / ".named-before";
        const bool noted = fs::remove(note);
        assert(noted && "the save noted who named the place");
        const SaveLoopResult old = undo(backups);
        const std::string log = read(pathFromUtf8(infrastructure::backup::operationLogForStickRoot(pathToUtf8(f.stick))));
        const bool oldGoes = told("a record without the note", old, old.error.isEmpty() && went()
            && log.find("did not note which of them named the place") != std::string::npos);
        assert(oldGoes);

        // Engine named it before too, and was written since: it goes back all
        // the same, and the summary says so.
        std::vector<domain::Track> all = both.rows;
        all.push_back(row("engine", engineId, both.expectedPath, "the song"));
        engineIs("engine-with");
        backups = moveBack(all);
        const bool written = seabass::testing::sqlExec(pathToUtf8(db), "UPDATE Track SET title = 'written since' WHERE id = " + engineId + ";");
        assert(written);
        fs::last_write_time(db, fs::last_write_time(db) + std::chrono::minutes(5));
        const SaveLoopResult again = undo(backups);
        const QString notes = again.notes.join(QLatin1Char(' '));
        const bool said = told("a library written since that named it before", again, again.error.isEmpty() && went()
            && notes.contains(QStringLiteral("The Engine library was changed since that save")) && notes.contains(name)
            && !notes.contains(QStringLiteral("rekordbox library")));
        assert(said);
        engineIs(nullptr);

        // OneLibrary as the newer one.
        fs::rename(oneLibrary, aside.path / "one.db");
        std::vector<domain::Track> onlyRekordbox = both.rows;
        std::erase_if(onlyRekordbox, [](const auto &r) { return r.format != "rekordbox"; });
        assert(onlyRekordbox.size() == 1);
        backups = moveBack(onlyRekordbox);
        fs::rename(aside.path / "one.db", oneLibrary);
        const SaveLoopResult one = undo(backups);
        const bool oneRefused = told("a OneLibrary made since", one, one.undoOtherLibrary && stays()
            && one.error.contains(QStringLiteral("OneLibrary there uses it")));
        assert(oneRefused);
        fs::rename(expected, moved);

        // The note of who named the place is there and can't be read: not an
        // old record. rekordbox lists the song, so Undo refuses, and says to
        // press again; once it reads, the song goes back.
        backups = moveBack(both.rows);
        const auto isTheNote = [](const fs::path &file) -> std::optional<std::size_t> {
            return file.filename() == ".named-before" ? std::optional<std::size_t>(3) : std::nullopt;
        };
        {
            const seabass::testing::ReadStops stops(isTheNote);
            const SaveLoopResult unread = undo(backups);
            const bool noteRefused = told("the note can't be read", unread, unread.undoOtherLibrary && stays()
                && unread.error.contains(QStringLiteral("could not read its note")));
            assert(noteRefused);
            const auto putBack = std::make_shared<RestoreBackupsChange>(backups);
            putBack->keepWrittenTimes();
            const SaveLoopResult carryOn = save({putBack}, pathToQString(f.pioneer), {});
            const bool carryOnRefused = told("the note can't be read, Carry On", carryOn, carryOn.undoOtherLibrary && stays()
                && carryOn.error.contains(QStringLiteral("could not read its note"))
                && carryOn.error.contains(QStringLiteral("then press Carry On again"))
                && carryOn.error.contains(QStringLiteral("discard your changes")));
            assert(carryOnRefused);
        }
        const SaveLoopResult reads = undo(backups);
        const bool readsGoes = told("the note reads again", reads, reads.error.isEmpty() && went());
        assert(readsGoes);

        // Two songs moved back by one save. The second one no library lists,
        // which Undo doesn't need to know.
        const fs::path otherMoved = moved.parent_path() / "Another Song.mp3";
        const fs::path otherExpected = expected.parent_path() / "Another Song.mp3";
        write(otherMoved, "other bytes");
        const auto relocate = [&](const fs::path &from, const std::string &to, const std::vector<domain::Track> &rows) {
            domain::MovedFileFinding finding;
            finding.expectedPath = to;
            finding.rows = rows;
            finding.candidates.push_back({fileAt(from), domain::MovedFileCandidate::Confidence::High, "the same"});
            return std::make_shared<RelocateMovedFileChange>(finding, finding.candidates[0].file, pathToQString(f.pioneer));
        };
        const auto moveTwo = [&] {
            return save({relocate(moved, both.expectedPath, both.rows),
                         relocate(otherMoved, pathToUtf8(otherExpected), {row("rekordbox", "9999", pathToUtf8(otherExpected), "Another")})},
                        pathToQString(f.pioneer), {});
        };
        const auto otherIs = [&](const fs::path &there, const fs::path &notThere) {
            return fs::exists(there) && read(there) == "other bytes" && !fs::exists(notThere);
        };
        {
            // The note can't be read as the second one is added: the save
            // stops before that song moves, and puts the first one back.
            const seabass::testing::ReadStops stops(isTheNote);
            const SaveLoopResult stopped = moveTwo();
            const bool putBack = told("the note can't be read during the save", stopped,
                stopped.error.contains(QStringLiteral("could not read the note of the songs")) && went() && otherIs(otherMoved, otherExpected));
            assert(putBack);
        }
        const SaveLoopResult two = moveTwo();
        const bool twoSaved = told("two songs saved", two, two.error.isEmpty() && stays() && otherIs(otherExpected, otherMoved));
        assert(twoSaved);
        engineIs("engine-with");
        const SaveLoopResult twoRefused = undo(two.backups);
        const bool bothStay = told("two songs, one of them listed", twoRefused, twoRefused.undoOtherLibrary && stays()
            && otherIs(otherExpected, otherMoved) && twoRefused.error.contains(name) && !twoRefused.error.contains(QStringLiteral("2 songs")));
        assert(bothStay);
        engineIs(nullptr);
        const SaveLoopResult twoUndone = undo(two.backups);
        const bool bothGo = told("two songs undone", twoUndone, twoUndone.error.isEmpty() && went() && otherIs(otherMoved, otherExpected));
        assert(bothGo);

        // One save that made a song and moved another, beside an Engine
        // library that does not read. Did it name the moved one's place
        // before, only the new song is asked about and stays; did it not,
        // both.
        const fs::path made = f.stick / "Contents" / "New Song.mp3";
        for (const bool engineNamedIt : {true, false}) {
            const char *which = engineNamedIt ? "made and moved, Engine named it" : "made and moved, Engine did not name it";
            std::vector<domain::Track> rows = both.rows;
            if (engineNamedIt) {
                rows.push_back(row("engine", engineId, both.expectedPath, "the song"));
            }
            engineIs(engineNamedIt ? "engine-with" : "engine-without");
            const SaveLoopResult mixed = save({std::make_shared<ScriptedChange>("makes", [&](SaveContext &ctx) {
                                                   ctx.backupOnceRemovable(pathToUtf8(made), "test-made");
                                                   write(made, "new bytes");
                                                   return ChangeOutcome::success();
                                               }),
                                               relocate(moved, both.expectedPath, rows)},
                                              pathToQString(f.pioneer), {});
            const bool mixedSaved = told(which, mixed, mixed.error.isEmpty() && stays() && fs::exists(made));
            assert(mixedSaved);
            write(db, std::string(8192, 'x'));
            const SaveLoopResult question = undo(mixed.backups);
            const bool mixedAsked = told(which, question, question.undoAsk.size() == 1 && stays() && fs::exists(made)
                && question.error.contains(engineNamedIt ? QStringLiteral("the song that save copied is used there")
                                                         : QStringLiteral("the 2 songs that save copied or moved are used there")));
            assert(mixedAsked);
            const SaveLoopResult answered = undo(mixed.backups, question.undoAsk);
            const QString summary = answered.notes.join(QLatin1Char(' '));
            const bool mixedLeft = told(which, answered, answered.error.isEmpty() && fs::exists(made) && read(made) == "new bytes"
                && (engineNamedIt ? went() : stays()) && summary.contains(QStringLiteral("One song that save copied stays"))
                && summary.contains(QStringLiteral("One song that save moved stays")) != engineNamedIt);
            assert(mixedLeft);
            fs::remove(made);
            if (!engineNamedIt) {
                fs::rename(expected, moved);
            }
        }
        std::cout << "case 22 (Undo leaves a song moved back where a newer library lists it) OK\n";
    }

    std::cout << "moved_file_change_test: all cases OK\n";
    return 0;
}
