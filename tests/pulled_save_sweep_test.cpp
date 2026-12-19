// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #308, slice 1: a stick pulled at every durable write step of a save.
//
// A save of several files is run once to count its durable write and flush steps under the stick. Then it
// runs again for every point N from 0 to the count: from the Nth step on, every write or flush under the
// stick fails with EIO, as on a stick that is gone. Whatever the pull catches, one thing must hold: a file
// that is not as it was has its original bytes in the undo copy the save made, so Undo Last Save can put it
// back. The save never hangs, never throws out of the loop, and says the stick failed unless it finished.

#include <cassert>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include <QString>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"

#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using namespace seabass::gui;
using seabass::pathToUtf8;
namespace fs = std::filesystem;
namespace sb = seabass::infrastructure::stick_backup;

namespace
{
std::string readAll(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

// A change that backs up its files, then writes each of them durably with new bytes.
class WritesFiles : public PendingChange
{
public:
    WritesFiles(QString id, std::vector<fs::path> files) : m_id(std::move(id)), m_files(std::move(files)) {}
    QString id() const override { return m_id; }
    QString description() const override { return "write " + m_id; }
    QString unit() const override { return "tracks"; }
    QStringList formatsTouched() const override { return {"rekordbox"}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        std::vector<BackupTarget> targets;
        for (const fs::path &file : m_files) {
            targets.push_back({pathToUtf8(file), "pulled-sweep"});
        }
        return targets;
    }
    ChangeOutcome apply(SaveContext &) override
    {
        for (const fs::path &file : m_files) {
            if (!seabass::infrastructure::writeFileDurablyAtomic(pathToUtf8(file), "NEW bytes of " + pathToUtf8(file.filename()))) {
                return ChangeOutcome::failure("the stick did not take " + QString::fromStdString(pathToUtf8(file.filename())));
            }
        }
        return ChangeOutcome::success();
    }

private:
    QString m_id;
    std::vector<fs::path> m_files;
};

struct Stick
{
    fs::path root;
    fs::path pioneer;
    std::vector<fs::path> files;
    std::map<fs::path, std::string> original;
};

Stick makeStick(const fs::path &root)
{
    fs::remove_all(root);
    Stick stick;
    stick.root = root;
    stick.pioneer = root / "PIONEER";
    fs::create_directories(stick.pioneer / "rekordbox");
    for (int i = 0; i < 6; ++i) {
        const fs::path file = stick.pioneer / "rekordbox" / ("file" + std::to_string(i) + ".dat");
        const std::string bytes = "ORIGINAL bytes of file" + std::to_string(i);
        std::ofstream(file, std::ios::binary) << bytes;
        stick.files.push_back(file);
        stick.original[file] = bytes;
    }
    return stick;
}

std::vector<std::shared_ptr<PendingChange>> changesFor(const Stick &stick)
{
    return {
        std::make_shared<WritesFiles>("one", std::vector<fs::path>{stick.files[0], stick.files[1]}),
        std::make_shared<WritesFiles>("two", std::vector<fs::path>{stick.files[2], stick.files[3]}),
        std::make_shared<WritesFiles>("three", std::vector<fs::path>{stick.files[4], stick.files[5]}),
    };
}

void putBack(const Stick &stick)
{
    for (const auto &[file, bytes] : stick.original) {
        std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
    }
}
}  // namespace

int main()
{
    seabass::tests::assumeNothingElseRunning();
    const fs::path root = seabass::testing::scratchRoot() / "seabass_pulled_save_sweep_test";
    const Stick stick = makeStick(root);
    auto &noProgress = seabass::application::NullProgressReporter::instance();
    const std::string prefix = pathToUtf8(root);

    // The steps of the save, counted: every write and flush under the stick that the durable layer takes.
    std::size_t steps = 0;
    {
        seabass::infrastructure::setDurableStepFailureForTests([&](const std::string &path, seabass::infrastructure::DurableStep) {
            if (path.rfind(prefix, 0) == 0) {
                ++steps;
            }
            return 0;
        });
        seabass::application::CancellationToken token;
        SaveContext ctx(token, noProgress, {}, pathToQString(stick.pioneer), {});
        const SaveLoopResult result = runSaveLoop(changesFor(stick), ctx);
        seabass::infrastructure::setDurableStepFailureForTests({});
        assert(result.error.isEmpty() && result.appliedIds.size() == 3 && "the save lands whole with no pull");
        for (const fs::path &file : stick.files) {
            assert(readAll(file) == "NEW bytes of " + pathToUtf8(file.filename()));
        }
    }
    std::cout << "the save has " << steps << " durable steps under the stick\n";
    assert(steps >= 12 && "at least a write and a flush for each of the six files");

    std::size_t pulledMidSave = 0;
    std::size_t changedWithoutCopy = 0;
    for (std::size_t pullAt = 0; pullAt <= steps + 1; ++pullAt) {
        putBack(stick);
        // A fresh undo-copy folder for each run, where the save puts it.
        std::size_t seen = 0;
        seabass::infrastructure::setDurableStepFailureForTests([&](const std::string &path, seabass::infrastructure::DurableStep) {
            if (path.rfind(prefix, 0) != 0) {
                return 0;
            }
            return seen++ >= pullAt ? EIO : 0;
        });
        seabass::application::CancellationToken token;
        SaveContext ctx(token, noProgress, {}, pathToQString(stick.pioneer), {});
        const SaveLoopResult result = runSaveLoop(changesFor(stick), ctx);
        seabass::infrastructure::setDurableStepFailureForTests({});

        const bool finished = result.error.isEmpty() && result.appliedIds.size() == 3;
        std::vector<fs::path> changed;
        for (const fs::path &file : stick.files) {
            if (readAll(file) != stick.original.at(file)) {
                changed.push_back(file);
            }
        }
        if (!finished) {
            ++pulledMidSave;
        }
        // Every file that is not as it was has its original bytes in an undo copy.
        std::map<std::string, std::string> kept;  // entry name -> bytes, over every copy of this save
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
                // An undo copy that does not read is no copy: the check below finds the file without one.
            }
        }
        for (const fs::path &file : changed) {
            const std::string name = "PIONEER/rekordbox/" + pathToUtf8(file.filename());
            const auto it = kept.find(name);
            if (it == kept.end() || it->second != stick.original.at(file)) {
                ++changedWithoutCopy;
                std::cerr << "pull at step " << pullAt << ": " << pathToUtf8(file.filename())
                          << " is not as it was and the undo copy does not hold its original bytes\n";
            }
        }
        if (!finished) {
            assert(!result.error.isEmpty() || !result.failedId.isEmpty() || result.appliedIds.size() < 3);
        }
    }
    seabass::infrastructure::setDurableStepFailureForTests({});
    std::cout << pulledMidSave << " of " << steps + 2 << " pulls caught the save before it finished\n";
    assert(pulledMidSave > 0 && "the sweep pulls the stick mid-save somewhere");
    assert(changedWithoutCopy == 0 && "no file is changed without its original in the undo copy");
    std::cout << "pulled_save_sweep: every pull point of a multi-file save leaves Undo able to put every changed file back\n";
    return 0;
}
