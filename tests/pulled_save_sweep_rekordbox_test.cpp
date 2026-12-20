// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #308, slice 2: the stick pulled at every durable write step of a real rekordbox change.
//
// Copy Cues on a rekordbox stick writes the analysis files (.DAT and .EXT), the DeviceLibrary rows
// (export.pdb, held until the change has landed) and Device Library Plus (exportLibrary.db). The save is
// run once to count its durable steps under the stick, then again with the stick pulled at every step
// from 0 on: every write or flush from the Nth step fails with EIO. Whatever the pull catches, every file
// that is not as it was must have its original bytes in the undo copy the save made, and the save must
// return, with an error unless it finished.

#include <QString>

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/copy_cues_change.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"

#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using namespace seabass::gui;
using namespace seabass::domain;
namespace fs = std::filesystem;
namespace sb = seabass::infrastructure::stick_backup;

namespace
{
// The hook is given the path as the code under test spelled it, which on Windows can mix "/" and a backslash.
bool underPrefix(std::string path, std::string prefix)
{
    std::replace(path.begin(), path.end(), '\\', '/');
    std::replace(prefix.begin(), prefix.end(), '\\', '/');
    return path.rfind(prefix, 0) == 0;
}

using Files = std::map<std::string, std::string>;

bool isSqliteSidecar(const std::string &name)
{
    return name.size() >= 4 && name.compare(name.size() - 4, 4, "-shm") == 0;  // rebuilt by SQLite on any open
}

Files snapshot(const fs::path &pioneer)
{
    Files files;
    for (const auto &entry : fs::recursive_directory_iterator(pioneer)) {
        if (!entry.is_regular_file() || isSqliteSidecar(seabass::pathToUtf8(entry.path().filename()))) {
            continue;
        }
        std::ifstream in(entry.path(), std::ios::binary);
        files["PIONEER/" + seabass::pathToGenericUtf8(fs::relative(entry.path(), pioneer))] =
            std::string(std::istreambuf_iterator<char>(in), {});
    }
    return files;
}

fs::path freshCopy(const fs::path &scratch)
{
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);
    const fs::path source = seabass::pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library" / "rekordbox";
    fs::copy(source, scratch / "PIONEER", fs::copy_options::recursive);
    return scratch / "PIONEER";
}

bool hasHotCues(const Track &track)
{
    for (const CuePoint &cue : track.cues) {
        if (cue.kind == CuePoint::Kind::Hot) {
            return true;
        }
    }
    return false;
}

// A source with hot cues and another track, both listed in both formats.
DuplicatesCopyOp pickOp(const fs::path &pioneer)
{
    seabass::infrastructure::rekordbox::KaitaiRekordboxReader reader(seabass::pathToUtf8(pioneer));
    seabass::infrastructure::onelibrary::OneLibraryReader plus(seabass::pathToUtf8(pioneer));
    const std::vector<Track> rekordbox = reader.readAll();
    std::map<std::string, bool> inPlus;
    for (const Track &track : plus.readAll()) {
        inPlus[track.filePath] = true;
    }
    for (const Track &source : rekordbox) {
        if (source.filePath.empty() || !hasHotCues(source) || !inPlus.count(source.filePath)) {
            continue;
        }
        for (const Track &target : rekordbox) {
            if (target.sourceId != source.sourceId && !target.filePath.empty() && inPlus.count(target.filePath)) {
                DuplicatesCopyOp op;
                op.source = source;
                op.targets = {target};
                return op;
            }
        }
    }
    return {};
}

SaveLoopResult copyThroughSave(const fs::path &pioneer, const DuplicatesCopyOp &op)
{
    auto &noProgress = seabass::application::NullProgressReporter::instance();
    seabass::application::CancellationToken token;
    const QString root = pathToQString(pioneer);
    SaveContext ctx(token, noProgress, {}, root, {});
    std::vector<std::shared_ptr<PendingChange>> changes = {
        std::make_shared<CopyCuesChange>(QStringLiteral("rekordbox"), root, QStringLiteral("group"), op)};
    return runSaveLoop(changes, ctx);
}

// Entry name -> bytes over every undo copy of this save.
Files keptBy(const SaveLoopResult &result)
{
    Files kept;
    for (const auto &backup : result.backups) {
        const fs::path archive = pathFromQString(backup.backupDir) / pathFromQString(backup.id) / "backup.zip";
        if (!fs::exists(archive)) {
            continue;
        }
        try {
            sb::PosixArchiveFile file(archive, sb::PosixArchiveFile::OpenMode::ReadOnly);
            const sb::Zip64Reader reader = sb::Zip64Reader::open(file);
            for (std::size_t i = 0; i < reader.entries().size(); ++i) {
                if (!reader.entries()[i].isDirectory) {
                    kept[reader.entries()[i].name] = reader.readEntryToString(i);
                }
            }
        } catch (const std::exception &) {
            // An undo copy that does not read is no copy: the check finds the file without one.
        }
    }
    return kept;
}
}  // namespace

int main()
{
    seabass::tests::assumeNothingElseRunning();
    const fs::path scratch = seabass::testing::scratchRoot() / "seabass_pulled_save_sweep_rekordbox";
    const std::string prefix = seabass::pathToUtf8(scratch);

    fs::path pioneer = freshCopy(scratch);
    const DuplicatesCopyOp op = pickOp(pioneer);
    assert(!op.targets.empty() && "the fixture has a source with hot cues and a second track in both formats");

    std::size_t steps = 0;
    {
        seabass::infrastructure::setDurableStepFailureForTests([&](const std::string &path, seabass::infrastructure::DurableStep) {
            if (underPrefix(path, prefix)) {
                ++steps;
            }
            return 0;
        });
        const SaveLoopResult result = copyThroughSave(pioneer, op);
        seabass::infrastructure::setDurableStepFailureForTests({});
        assert(result.error.isEmpty() && result.appliedIds.size() == 1 && "the copy lands with no pull");
    }
    std::cout << "the copy has " << steps << " durable steps under the stick\n";
    assert(steps >= 4 && "the analysis files and both libraries are written durably");

    // Two ways to pull: every write from step N on fails with EIO (the stick is there and refuses), or the
    // whole stick folder is renamed away at step N (it is gone: reads fail as well, and so do the steps
    // that follow, with no such file). Either way the folder is put back afterwards, as a replug would, and
    // the undo copy must hold the original bytes of every file that is not as it was.
    for (const bool folderGone : {false, true}) {
#if defined(_WIN32)
        // Windows will not rename a folder that has a file open in it, and the save has one open at every step:
        // the folder cannot be taken away mid-write there, so only the EIO pull runs.
        if (folderGone) {
            continue;
        }
#endif
        std::size_t pulledMidSave = 0;
        std::size_t changedWithoutCopy = 0;
        std::size_t leftoversBeforeUndo = 0;  // half-written files the pulls left, for the undo to clear
        const fs::path away = fs::path(scratch) += ".gone";
        for (std::size_t pullAt = 0; pullAt <= steps + 1; ++pullAt) {
            pioneer = freshCopy(scratch);
            const Files before = snapshot(pioneer);
            std::size_t seen = 0;
            bool taken = false;
            seabass::infrastructure::setDurableStepFailureForTests([&](const std::string &path, seabass::infrastructure::DurableStep) {
                if (!underPrefix(path, prefix)) {
                    return 0;
                }
                if (seen++ < pullAt) {
                    return 0;
                }
                if (folderGone && !taken) {
                    taken = true;
                    std::error_code ec;
                    fs::remove_all(away, ec);
                    fs::rename(scratch, away, ec);
                    assert(!ec && "the stick folder can be moved away");
                }
                return EIO;
            });
            const SaveLoopResult result = copyThroughSave(pioneer, op);
            seabass::infrastructure::setDurableStepFailureForTests({});
            if (taken) {
                std::error_code ec;
                // Nothing was made at the place of the stick after it was gone (on a real computer that is the
                // mount point, a folder of the internal disk, which the next mount must find as it was).
                if (fs::exists(scratch, ec)) {
                    for (const auto &entry : fs::recursive_directory_iterator(scratch, ec)) {
                        std::cerr << "  at step " << pullAt << ", after the stick was gone, the save made " << entry.path() << "\n";
                    }
                }
                assert(!fs::exists(scratch, ec) && "a save does not make folders where the stick was");
                fs::rename(away, scratch, ec);  // the replug
                assert(!ec && "the stick folder comes back");
            }

            // The records of the save carry the root of the stick they are on (#308), so that the undo of
            // them makes folders only while it is a stick root.
            for (const auto &backup : result.backups) {
                assert(pathFromQString(backup.stickRoot) == scratch && "a record of the save carries its stick's root");
            }
            const bool finished = result.error.isEmpty() && result.appliedIds.size() == 1;
            if (!finished) {
                ++pulledMidSave;
                assert(!result.error.isEmpty() && "a save the pull stopped says so");
            }
            const Files after = snapshot(pioneer);
            const Files kept = keptBy(result);
            // The replug finds the interrupted save (#48): the note in the stick's backups folder names the
            // records of a save that did not finish, so that Undo is offered.
            {
                const std::string backupDir = seabass::pathToUtf8(scratch / "Seabass" / "backups");
                const std::vector<std::string> noted = seabass::infrastructure::backup::interruptedSaveRecords(backupDir);
                bool changedAny = false;
                for (const auto &[name, original] : before) {
                    const auto now = after.find(name);
                    changedAny = changedAny || now == after.end() || now->second != original;
                }
                const char *style = folderGone ? "folder gone" : "EIO";
                // A save that finished leaves the note for the session to clear (LibraryEditSession), so none is
                // asked of runSaveLoop here.
                if (!finished && changedAny && noted.empty()) {
                    ++changedWithoutCopy;
                    std::cerr << style << " at step " << pullAt << ": files changed and no note names the records of the save\n";
                }
                if (!finished && !noted.empty()) {
                    // What the session does on opening: the noted records are the undo of the interrupted save.
                    std::vector<UndoableBackup> backups;
                    for (const std::string &id : noted) {
                        backups.push_back({QString::fromStdString(backupDir), QString::fromStdString(id)});
                    }
                    seabass::application::CancellationToken token;
                    auto &noProgress = seabass::application::NullProgressReporter::instance();
                    SaveContext undoCtx(token, noProgress, {}, pathToQString(pioneer), {});
                    std::vector<std::shared_ptr<PendingChange>> undoChanges = {std::make_shared<RestoreBackupsChange>(backups)};
                    const SaveLoopResult undone = runSaveLoop(undoChanges, undoCtx);
                    if (!undone.error.isEmpty()) {
                        ++changedWithoutCopy;
                        std::cerr << style << " at step " << pullAt << ": the undo of the noted records says " << undone.error.toStdString() << "\n";
                    }
                    for (const auto &[name, bytes] : after) {
                        leftoversBeforeUndo += name.find(".tmp-seabass-write") != std::string::npos ? 1 : 0;
                    }
                    const Files restored = snapshot(pioneer);
                    // The undo of the interrupted save leaves no half-written file of it behind (#301).
                    for (const auto &[name, bytes] : restored) {
                        if (name.find(".tmp-seabass-write") != std::string::npos) {
                            ++changedWithoutCopy;
                            std::cerr << style << " at step " << pullAt << ": after the undo of the noted records " << name
                                      << " is left behind\n";
                        }
                    }
                    for (const auto &[name, original] : before) {
                        const auto now = restored.find(name);
                        if (now == restored.end() || now->second != original) {
                            ++changedWithoutCopy;
                            std::cerr << style << " at step " << pullAt << ": after the undo of the noted records " << name
                                      << " is not as it was\n";
                        }
                    }
                }
            }
            for (const auto &[name, original] : before) {
                const auto now = after.find(name);
                if (now != after.end() && now->second == original) {
                    continue;
                }
                const auto copy = kept.find(name);
                if (copy == kept.end() || copy->second != original) {
                    ++changedWithoutCopy;
                    std::cerr << (folderGone ? "folder gone" : "EIO") << " at step " << pullAt << ": " << name
                              << (now == after.end() ? " is gone" : " is not as it was")
                              << " and the undo copy does not hold its original bytes\n";
                }
            }
        }
        std::cout << (folderGone ? "folder renamed away: " : "EIO: ") << pulledMidSave << " of " << steps + 2
                  << " pulls caught the save before it finished\n";
        std::cout << "  " << leftoversBeforeUndo << " half-written file(s) were left by the pulls before the undo\n";
        assert((!folderGone || leftoversBeforeUndo > 0) && "the folder-gone pulls leave half-written files for the undo to clear, or the check proves nothing");
        assert(pulledMidSave > 0 && "the sweep pulls the stick mid-save somewhere");
        assert(changedWithoutCopy == 0 && "no file is changed without its original in the undo copy");
    }
    std::cout << "pulled_save_sweep_rekordbox: every pull point of a Copy Cues save leaves Undo able to put every changed file back\n";
    return 0;
}
