// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// What a Cover Art repair saved through a scratch copy costs in flushes,
// and what it leaves when the flush of its images fails.
//
// The repair writes one transaction per track to the scratch copy of m.db
// and one image per track under Artwork/. Both used to be flushed per
// track: SQLite's own syncs of the scratch copy, and a durable write
// (file flush, rename, folder flush) per image. Six flushes a track, about
// 11 ms each with the temporary folder on a disk: a 1,467 track repair
// took 100 s, where on a ramdisk it took 4. Now the scratch copy is never
// flushed (nothing in it has to survive a crash), and the images are
// written unflushed and made durable together, with one flush of the
// filesystem, before the scratch copy goes onto the stick.
//
// Counted, not timed: a count is the same on every machine. The proof of
// "once per save, not once per track" is that 5 tracks and 40 cost the
// same.
//
// On a COPY of tests/fixtures/anonymized_library.

#include <QCoreApplication>
#include <QString>

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "engine_change_fixture.hpp"
#include "gui/edit/changes/repair_artwork_change.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/engine_artwork.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"
#include "infrastructure/scratch_database_vfs.hpp"
#include "infrastructure/work_counters.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using gui::RepairArtworkChange;
using gui::SaveLoopResult;
using infrastructure::WorkCounters;
using infrastructure::WorkCountersSnapshot;

namespace
{

void writeFile(const fs::path &file, const std::string &bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
}

// Every name under the library's Artwork/.
std::set<std::string> artworkNames(const testing::EngineChangeStick &stick)
{
    std::set<std::string> out;
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(stick.engine / "Artwork", ec)) {
        out.insert(pathToUtf8(entry.path().filename()));
    }
    return out;
}

struct Repair
{
    testing::EngineChangeStick stick;
    std::vector<std::shared_ptr<gui::PendingChange>> changes;
    // Where each cover lands under Artwork/, and the bytes it holds.
    std::vector<std::pair<std::string, std::string>> images;
};

// `tracks` tracks of the fixture, each given a cover of its own to repair
// to, in one save of `countHint` (over 1000: through a scratch copy).
Repair makeRepair(const fs::path &fixture, const std::string &name, int tracks, int countHint)
{
    Repair repair{testing::makeEngineChangeStick(fixture, name), {}};
    testing::levelImportCounter(repair.stick);
    const auto ids = testing::sqlRows(repair.stick.db, "SELECT id FROM Track ORDER BY id LIMIT "
                                                           + std::to_string(tracks) + ";");
    assert(static_cast<int>(ids.size()) == tracks && "the fixture has the tracks");
    for (const auto &row : ids) {
        const std::int64_t track = std::stoll(row.at(0));
        const fs::path image = repair.stick.root / "covers" / ("t" + std::to_string(track) + ".jpg");
        const std::string bytes = std::string("\xFF\xD8\xFF", 3) + "COVER OF TRACK " + std::to_string(track);
        writeFile(image, bytes);
        repair.images.emplace_back(infrastructure::engine::artworkFileForImage(repair.stick.engineUtf8(), pathToUtf8(image)),
                                   bytes);
        infrastructure::engine::ArtworkEntry entry;
        entry.trackId = track;
        entry.storage = infrastructure::engine::ArtworkStorage::ImportedPath;
        entry.imageOnStick = pathToUtf8(image);
        entry.libraryCoversInDatabase = false;
        repair.changes.push_back(std::make_shared<RepairArtworkChange>(repair.stick.enginePath(), entry, countHint,
                                                                       repair.changes.empty(), nullptr));
    }
    return repair;
}

// A change that writes what its repair writes and is then rolled back
// while the save goes on: what the save loop does with a change that meets
// a damaged Engine row (#107).
class RolledBackRepair : public gui::PendingChange
{
public:
    explicit RolledBackRepair(std::shared_ptr<gui::PendingChange> inner) : m_inner(std::move(inner)) {}
    QString id() const override { return m_inner->id(); }
    QString description() const override { return m_inner->description(); }
    QString unit() const override { return m_inner->unit(); }
    QStringList formatsTouched() const override { return m_inner->formatsTouched(); }
    QStringList targetPaths() const override { return m_inner->targetPaths(); }
    std::vector<gui::BackupTarget> filesToBackup(gui::SaveContext &ctx) const override
    {
        return m_inner->filesToBackup(ctx);
    }
    void beforeSave(gui::SaveContext &ctx) override { m_inner->beforeSave(ctx); }
    gui::ChangeOutcome apply(gui::SaveContext &ctx) override
    {
        const gui::ChangeOutcome outcome = m_inner->apply(ctx);
        assert(outcome.ok && "the repair itself went through");
        throw infrastructure::engine::DamagedEngineRowError("damaged on purpose");
    }

private:
    std::shared_ptr<gui::PendingChange> m_inner;
};

// A change that fails, so the save fails there and goes back whole.
class FailingChange : public gui::PendingChange
{
public:
    QString id() const override { return QStringLiteral("fails:1"); }
    QString description() const override { return QStringLiteral("fails on purpose"); }
    QString unit() const override { return QStringLiteral("tracks"); }
    QStringList formatsTouched() const override { return {}; }
    gui::ChangeOutcome apply(gui::SaveContext &) override
    {
        return gui::ChangeOutcome::failure(QStringLiteral("failed on purpose"));
    }
};

// Whether `path` is `folder` or lies in it, by path elements: on Windows
// one may be spelled with / and the other with a backslash.
bool isSameOrUnder(const std::string &path, const fs::path &folder)
{
    const fs::path p = pathFromUtf8(path).lexically_normal();
    const fs::path f = folder.lexically_normal();
    return std::mismatch(f.begin(), f.end(), p.begin(), p.end()).first == f.end();
}

// Counts the flushes asked for under `folder`, answering Done to all.
int *countFlushesUnder(const fs::path &folder)
{
    static int asked = 0;
    asked = 0;
    infrastructure::setFilesystemFlushForTests([folder](const std::string &path, std::error_code &) {
        if (isSameOrUnder(path, folder)) {
            ++asked;
        }
        return infrastructure::FilesystemFlush::Done;
    });
    return &asked;
}

WorkCountersSnapshot countedSave(const Repair &repair, SaveLoopResult &saved)
{
    WorkCounters::instance().reset();
    saved = testing::saveChanges(repair.changes, repair.stick.pioneerPath(), repair.stick.enginePath());
    return WorkCounters::instance().snapshot();
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc < 2) {
        std::cerr << "usage: artwork_repair_flush_count_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    const fs::path fixture = pathFromUtf8(argv[1]);
    // From here on every flush SQLite gets is counted.
    infrastructure::installScratchDatabaseVfs();

    // Case 1: through a scratch copy, 40 tracks cost what 5 do.
    {
        // Every flush of the images comes before their renames: when the
        // filesystem or one of its files is flushed, no cover is at its
        // name yet.
        const std::vector<std::pair<std::string, std::string>> *watched = nullptr;
        int flushesAfterARename = 0;
        int fileFlushesSeen = 0;
        const auto anyCoverAtItsName = [&] {
            if (watched == nullptr) {
                return false;
            }
            for (const auto &[file, bytes] : *watched) {
                if (!file.empty() && fs::exists(pathFromUtf8(file))) {
                    return true;
                }
            }
            return false;
        };
        infrastructure::setFilesystemFlushForTests([&](const std::string &path, std::error_code &) {
            // Only the images' own flush: the save flushes the stick again
            // after the scratch copy is back, covers renamed by then.
            const bool images = watched != nullptr
                && pathFromUtf8(path).lexically_normal()
                    == pathFromUtf8(watched->front().first).parent_path().lexically_normal();
            if (images && anyCoverAtItsName()) {
                ++flushesAfterARename;
            }
            return infrastructure::FilesystemFlush::Done;
        });
        infrastructure::setFileFlushObserverForTests([&](const std::string &) {
            ++fileFlushesSeen;
            if (anyCoverAtItsName()) {
                ++flushesAfterARename;
            }
        });
        SaveLoopResult savedFew;
        const Repair few = makeRepair(fixture, "flush_count_few", 5, 5000);
        const WorkCountersSnapshot fewCounts = countedSave(few, savedFew);
        assert(savedFew.error.isEmpty() && savedFew.appliedIds.size() == 5);

        SaveLoopResult savedMany;
        const Repair many = makeRepair(fixture, "flush_count_many", 40, 5000);
        watched = &many.images;
        const WorkCountersSnapshot manyCounts = countedSave(many, savedMany);
        infrastructure::setFilesystemFlushForTests({});
        infrastructure::setFileFlushObserverForTests({});
#if !defined(_WIN32) && !defined(__APPLE__)
        // Linux only: syncfs() leaves a FAT stick's device cache unflushed,
        // so one file is flushed after it. macOS's full volume sync flushes
        // the cache itself, and Windows flushes each file (not reached with
        // the stand-in above answering Done).
        assert(fileFlushesSeen > 0 && "the file flush was seen");
#else
        (void)fileFlushesSeen;
#endif
        assert(flushesAfterARename == 0 && "no flush of the images after a rename");
        if (!savedMany.error.isEmpty()) {
            std::cerr << "save: " << savedMany.error.toStdString() << "\n";
        }
        assert(savedMany.error.isEmpty() && savedMany.appliedIds.size() == 40);
        std::cout << "5 tracks:  " << fewCounts.describe() << "\n40 tracks: " << manyCounts.describe() << "\n";

        // The scratch copy is flushed by nobody: SQLite's syncs of it are
        // the ones that grew with the tracks.
        assert(manyCounts.sqliteSyncs == fewCounts.sqliteSyncs && "no SQLite flush per track");
        assert(manyCounts.sqliteSyncs == 0 && "no SQLite flush of the scratch copy at all");
        // The images: no durable write and no folder flush per image, one
        // flush of the filesystem for all of them.
        assert(manyCounts.durableFileWrites == fewCounts.durableFileWrites && "no durable write per image");
        assert(manyCounts.directorySyncs == fewCounts.directorySyncs && "no folder flush per image");
        assert(manyCounts.filesystemFlushes == fewCounts.filesystemFlushes && "one filesystem flush per save");
        // And one file flush for it: syncfs() leaves vfat's and exFAT's
        // data in the device's write cache, a file's fsync takes it out.
        assert(manyCounts.fileFlushes == fewCounts.fileFlushes && "no file flush per image");
#if defined(__linux__)
        // The other is the log's: its first "backed up" line is on the stick
        // before the save writes there (#457).
        assert(manyCounts.fileFlushes == 2 && "the log's flush, and the device's write cache flushed once after syncfs()");
#endif

        // And every image is there, whole, under its own name, with no
        // temp beside it.
        for (const auto &[file, bytes] : many.images) {
            assert(!file.empty() && testing::fileBytes(pathFromUtf8(file)) == bytes && "each cover whole at its name");
        }
        for (const std::string &n : artworkNames(many.stick)) {
            assert(n.find(".tmp-seabass-write") == std::string::npos && "no temp left in Artwork/");
        }
        std::cout << "case 1 (through a scratch copy, 40 tracks cost the flushes 5 do) OK\n";
    }

    // Case 2: changes written straight to the stick's m.db keep their
    // durable write per image: there each change's commit names its image
    // on the stick, so the image has to be durable before it.
    {
        SaveLoopResult saved;
        const Repair direct = makeRepair(fixture, "flush_count_direct", 5, 5);
        const WorkCountersSnapshot counts = countedSave(direct, saved);
        assert(saved.error.isEmpty() && saved.appliedIds.size() == 5);
        assert(counts.durableFileWrites >= 5 && "one durable write per image without a scratch copy");
        // The stick's own m.db is no scratch copy: SQLite flushes it.
        assert(counts.sqliteSyncs > 0 && "the stick's m.db is flushed by SQLite");
        std::cout << "case 2 (straight to the stick, a durable write per image) OK\n";
    }

    // Case 3: the flush of the images fails. The save fails with it and
    // says what it could not write; the stick's m.db is as it was, and no
    // image the save wrote is at its name, nor its temp beside it.
    for (const auto answer : {infrastructure::FilesystemFlush::Failed, infrastructure::FilesystemFlush::Done}) {
        const bool fails = answer == infrastructure::FilesystemFlush::Failed;
        const Repair repair = makeRepair(fixture, fails ? "flush_count_failed" : "flush_count_flushed", 5, 5000);
        const std::string dbBefore = testing::fileBytes(pathFromUtf8(repair.stick.db));
        const auto namesBefore = artworkNames(repair.stick);
        const fs::path artworkFolder = repair.stick.engine / "Artwork";
        int askedForArtwork = 0;
        infrastructure::setFilesystemFlushForTests([&](const std::string &path, std::error_code &error) {
            if (!isSameOrUnder(path, artworkFolder)) {
                return infrastructure::FilesystemFlush::Done;
            }
            ++askedForArtwork;
            if (answer == infrastructure::FilesystemFlush::Failed) {
                error = std::error_code(EIO, std::generic_category());
            }
            return answer;
        });
        SaveLoopResult saved;
        countedSave(repair, saved);
        infrastructure::setFilesystemFlushForTests({});

        assert(askedForArtwork == 1 && "the images are flushed once, together");
        if (!fails) {
            assert(saved.error.isEmpty() && saved.appliedIds.size() == 5);
            for (const auto &[file, bytes] : repair.images) {
                assert(testing::fileBytes(pathFromUtf8(file)) == bytes && "each cover whole at its name");
            }
            continue;
        }
        std::cerr << "the failed save says: " << saved.error.toStdString() << "\n";
        assert(!saved.error.isEmpty() && "a failed flush fails the save");
        assert(saved.error.contains(QStringLiteral("could not write")) && "and says what it could not write");
        assert(saved.appliedIds.isEmpty() && "nothing is reported as saved");
        assert(testing::fileBytes(pathFromUtf8(repair.stick.db)) == dbBefore && "m.db is as it was");
        for (const auto &[file, bytes] : repair.images) {
            assert(!fs::exists(pathFromUtf8(file)) && "no cover of the failed save at its name");
        }
        assert(artworkNames(repair.stick) == namesBefore && "Artwork/ as it was, no temp in it");
        std::cout << "case 3 (a failed flush of the images fails the save and leaves nothing at a name) OK\n";
    }

    // Case 4: a change rolled back while the save goes on takes its image
    // with it; the changes around it keep theirs.
    {
        Repair repair = makeRepair(fixture, "flush_count_rolled_back", 5, 5000);
        repair.changes[2] = std::make_shared<RolledBackRepair>(repair.changes[2]);
        const auto namesBefore = artworkNames(repair.stick);
        SaveLoopResult saved;
        countedSave(repair, saved);
        if (!saved.error.isEmpty()) {
            std::cerr << "save: " << saved.error.toStdString() << "\n";
        }
        // A change left alone counts as applied, and as left alone.
        assert(saved.error.isEmpty() && saved.appliedIds.size() == 5 && "the save goes on past it");
        assert(saved.leftAloneIds.size() == 1 && "only the rolled back change is left alone");
        for (std::size_t i = 0; i < repair.images.size(); ++i) {
            const auto &[file, bytes] = repair.images[i];
            if (i == 2) {
                assert(!fs::exists(pathFromUtf8(file)) && "the rolled back change's cover is not at its name");
            } else {
                assert(testing::fileBytes(pathFromUtf8(file)) == bytes && "the others' covers whole at their names");
            }
        }
        for (const std::string &n : artworkNames(repair.stick)) {
            assert(n.find(".tmp-seabass-write") == std::string::npos && "no temp left in Artwork/");
        }
        assert(artworkNames(repair.stick).size() == namesBefore.size() + 4);
        std::cout << "case 4 (a change rolled back mid-save takes its cover with it) OK\n";
    }

    // Case 5: a save that fails at a later change flushes no image and
    // leaves none, at a name or as a temp.
    {
        Repair repair = makeRepair(fixture, "flush_count_save_failed", 5, 5000);
        repair.changes.push_back(std::make_shared<FailingChange>());
        const std::string dbBefore = testing::fileBytes(pathFromUtf8(repair.stick.db));
        const auto namesBefore = artworkNames(repair.stick);
        const int *asked = countFlushesUnder(repair.stick.engine / "Artwork");
        SaveLoopResult saved;
        countedSave(repair, saved);
        infrastructure::setFilesystemFlushForTests({});
        assert(!saved.error.isEmpty() && saved.appliedIds.isEmpty());
        assert(*asked == 0 && "a failed save commits no image");
        assert(testing::fileBytes(pathFromUtf8(repair.stick.db)) == dbBefore && "m.db is as it was");
        assert(artworkNames(repair.stick) == namesBefore && "Artwork/ as it was, no temp in it");
        std::cout << "case 5 (a save that fails later commits no cover) OK\n";
    }

    // Case 6: the images are flushed and renamed, but their folder cannot
    // be flushed, so their names may not survive a pull. The save fails
    // and says what it could not write, and its rollback takes the covers
    // away again: m.db is as it was, Artwork/ too.
    {
        const Repair repair = makeRepair(fixture, "flush_count_folder_sync_failed", 5, 5000);
        const std::string dbBefore = testing::fileBytes(pathFromUtf8(repair.stick.db));
        const auto namesBefore = artworkNames(repair.stick);
        const fs::path artworkFolder = (repair.stick.engine / "Artwork").lexically_normal();
        int failedForArtwork = 0;
        infrastructure::setDirectorySyncFailureForTests([&](const std::string &folder) {
            if (pathFromUtf8(folder).lexically_normal() != artworkFolder) {
                return std::error_code();
            }
            ++failedForArtwork;
            return std::error_code(EIO, std::generic_category());
        });
        SaveLoopResult saved;
        countedSave(repair, saved);
        infrastructure::setDirectorySyncFailureForTests({});
        std::cerr << "the failed save says: " << saved.error.toStdString() << "\n";
        assert(failedForArtwork >= 1 && "the folder flush was asked for");
        assert(!saved.error.isEmpty() && "a folder that cannot be flushed fails the save");
        assert(saved.error.contains(QStringLiteral("could not write")) && "and says what it could not write");
        assert(saved.appliedIds.isEmpty() && "nothing is reported as saved");
        assert(testing::fileBytes(pathFromUtf8(repair.stick.db)) == dbBefore && "m.db is as it was");
        for (const auto &[file, bytes] : repair.images) {
            assert(!fs::exists(pathFromUtf8(file)) && "no cover of the failed save at its name");
        }
        assert(artworkNames(repair.stick) == namesBefore && "Artwork/ as it was, no temp in it");
        std::cout << "case 6 (a folder that cannot be flushed fails the save and takes the covers away) OK\n";
    }

    std::cout << "artwork_repair_flush_count_test: all cases passed\n";
    return 0;
}
