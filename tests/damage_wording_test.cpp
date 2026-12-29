// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A track whose analysis file a pulled stick damaged between the page's
// read and Save is left alone, and the save's summary says so: its
// analysis file for cue points is damaged or empty, on the library it
// names. Not that its cues changed on the stick, that its analysis file is
// gone, or that they could not be read again (#424's look before Save),
// none of which is what is known. On a scratch copy of
// tests/fixtures/cue-offsets, one track read, then its file damaged, then
// one change of the kind saved:
//
//   copy-cues-onelibrary          Copy Cues onto a OneLibrary row whose own
//                                 .DAT is cut to 0 bytes
//   copy-cues-onelibrary-ext-gone the same with its .EXT taken away too
//   copy-cues-engine-row-gone     Copy Cues onto an Engine row taken out of
//                                 m.db, nothing damaged: its cues could not
//                                 be read again, and the note says so
//   restore-metadata-onelibrary   Restore Metadata's cues onto that row
//   repair-onelibrary             a consistency repair onto that row
//   cleanup-onelibrary            Clean Up whose kept copy's OneLibrary row,
//                                 which gets the merged cues, has that .DAT
//   cleanup-onelibrary-damaged-at-scan  the same, the .DAT damaged already
//                                 when the page read the row
//   cleanup-copy-names-another-file  the same Clean Up, nothing damaged, the
//                                 removed copy's OneLibrary row another
//                                 song's: left alone as that, nothing written
//   sync-onelibrary               Sync Cue Points onto that row, .EXT taken
//                                 away too: its cues read as none
//   sync-export-onelibrary        the same from Sync after Rekordbox Export
//   sync-from-onelibrary          Sync Cue Points from that row onto Engine
//   align-onelibrary              Align Cue Points on that row
//   align-onelibrary-files-gone   the same with both files taken away: gone,
//                                 not damaged and not changed
//
// None of them is a track that changed on the stick since it was chosen
// (#425): nothing of it is staged again or marked so.
//
// One ctest per case: the case is the first argument.

#include <QCoreApplication>
#include <QString>
#include <QStringList>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/duplicate_cleanup.hpp"
#include "domain/library_consistency.hpp"
#include "domain/local_restore.hpp"
#include "domain/metadata_restore.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/align_cues_change.hpp"
#include "gui/edit/changes/cleanup_group_change.hpp"
#include "gui/edit/changes/copy_cues_change.hpp"
#include "gui/edit/changes/repair_issue_change.hpp"
#include "gui/edit/changes/restore_metadata_change.hpp"
#include "gui/edit/changes/sync_plan_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "onelibrary_rows_fixture.hpp"
#include "scratch_path.hpp"

// After the project headers: sqlcipher_dyn.hpp names SQLITE_OK itself.
#include <sqlite3.h>

using namespace seabass;
using namespace seabass::gui;
using domain::CuePoint;
using domain::Track;
namespace fs = std::filesystem;
namespace rb = seabass::infrastructure::rekordbox;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        ++failures;
    }
}

std::string readAll(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// The fixture's file with cues, and a second one.
const char *const File = "beats-C-badcrc-44100.mp3";
const char *const OtherFile = "beats-D-lame-44100.mp3";

struct Stick
{
    fs::path root;
    std::string str() const { return pathToUtf8(root); }
    std::string pioneer() const { return pathToUtf8(root / "PIONEER"); }
    QString pioneerQ() const { return pathToQString(root / "PIONEER"); }
    QString engineQ() const { return pathToQString(root / "Engine Library"); }
};

Stick freshStick(const std::string &name)
{
    Stick stick{testing::scratchRoot() / ("seabass_damage_wording_" + name)};
    std::error_code ec;
    fs::remove_all(stick.root, ec);
    fs::create_directories(stick.root.parent_path());
    fs::copy(pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "cue-offsets" / "stick", stick.root,
             fs::copy_options::recursive);
    return stick;
}

bool isFile(const Track &row, const std::string &file)
{
    return pathFromUtf8(row.filePath).filename() == pathFromUtf8(file);
}

std::optional<Track> deviceLibraryRowOf(const Stick &stick, const std::string &file)
{
    rb::KaitaiRekordboxReader reader(stick.pioneer());
    std::vector<Track> rows = reader.readTracks();
    reader.fillCues(rows);
    for (Track &row : rows) {
        if (isFile(row, file)) {
            row.format = "rekordbox";
            return row;
        }
    }
    return std::nullopt;
}

std::optional<Track> oneLibraryRowOf(const Stick &stick, const std::string &file)
{
    infrastructure::onelibrary::OneLibraryReader reader(stick.pioneer(), infrastructure::ReadFor::Writing);
    for (const Track &row : reader.readTracks()) {
        if (isFile(row, file)) {
            auto withCues = testing::oneLibraryRowWithCues(stick.str(), row.sourceId);
            if (withCues) {
                withCues->format = "onelibrary";
            }
            return withCues;
        }
    }
    return std::nullopt;
}

SaveLoopResult save(const Stick &stick, std::vector<std::shared_ptr<PendingChange>> changes)
{
    LibraryCatalogCache::instance().invalidate("rekordbox", stick.pioneer());
    LibraryCatalogCache::instance().invalidate("onelibrary", stick.pioneer());
    application::CancellationToken token;
    SaveContext ctx(token, application::NullProgressReporter::instance(), {}, stick.pioneerQ(), stick.engineQ());
    return runSaveLoop(changes, ctx);
}

CuePoint memory(double positionMs)
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Memory;
    cue.positionMs = positionMs;
    return cue;
}

// A byte for byte copy of the row's audio in a folder of its own as a
// second DeviceLibrary row with no cues: the copy Clean Up removes.
std::optional<Track> deviceLibraryCopyOf(const Stick &stick, const Track &device)
{
    const fs::path audio = pathFromUtf8(device.filePath);
    const fs::path copy = audio.parent_path() / "removed copy" / audio.filename();
    fs::create_directories(copy.parent_path());
    fs::copy_file(audio, copy, fs::copy_options::overwrite_existing);
    std::uint32_t id = 0;
    {
        rb::PdbRowWriter rows(pathToUtf8(stick.root / "PIONEER" / "rekordbox" / "export.pdb"));
        rb::PdbRowWriter::NewTrack row;
        row.pathOnStick = "/" + pathToGenericUtf8(fs::relative(copy, stick.root));
        row.title = device.title.empty() ? pathToUtf8(audio.stem()) : device.title;
        row.durationSeconds = static_cast<int>(std::lround(device.durationSeconds));
        row.sampleRateHz = 44100;
        row.date = "2026-11-28";
        id = rows.addTrack(row);
        if (!rows.commit()) {
            return std::nullopt;
        }
    }
    return testing::deviceLibraryRowWithCues(stick.str(), std::to_string(id));
}

// The stick with File's OneLibrary row given analysis files of its own,
// that row as the page read it, and the other file's DeviceLibrary row.
struct Scene
{
    Stick stick;
    Track row;
    Track device;
    Track other;
    fs::path ext;
    fs::path dat;
};

std::optional<Scene> scene(const std::string &name)
{
    Scene s{freshStick(name), {}, {}, {}, {}, {}};
    const std::optional<Track> device = deviceLibraryRowOf(s.stick, File);
    const std::optional<Track> other = deviceLibraryRowOf(s.stick, OtherFile);
    if (!device || !other || device->cues.empty() || other->cues.empty()) {
        check(false, name + ": the fixture's two DeviceLibrary rows with cues");
        return std::nullopt;
    }
    const auto own = testing::giveOneLibraryItsOwnAnalysis(s.stick.str(), device->sourceId, false);
    const std::optional<Track> row = own ? testing::oneLibraryRowWithCues(s.stick.str(), own->own) : std::nullopt;
    if (!row || row->cues.empty()) {
        check(false, name + ": the OneLibrary row with analysis files of its own");
        return std::nullopt;
    }
    s.row = *row;
    s.row.format = "onelibrary";
    s.device = *device;
    s.other = *other;
    s.ext = pathFromUtf8(rb::extAnlzPath(s.stick.pioneer(), s.row.analysisFile));
    s.dat = pathFromUtf8(rb::datAnlzPath(s.stick.pioneer(), s.row.analysisFile));
    check(fs::exists(s.ext) && fs::exists(s.dat), name + ": the row's own analysis has both files");
    return s;
}

// What a pulled stick leaves, after the page read the row.
void damage(const Scene &s, bool extGone)
{
    {
        std::ofstream empty(s.dat, std::ios::binary | std::ios::trunc);
    }
    if (extGone) {
        fs::remove(s.ext);
    }
}

// The .DAT and the .EXT cut after their first 20 bytes: shorter than their
// header says, as a pulled stick leaves them.
void truncateAnalysisFiles(const Scene &s)
{
    for (const auto &path : {s.dat, s.ext}) {
        const std::string bytes = readAll(path);
        std::ofstream cut(path, std::ios::binary | std::ios::trunc);
        cut.write(bytes.data(), std::min<std::size_t>(20, bytes.size()));
    }
}

// The change was left alone and said once, as damaged, on `library`, with
// `alsoLeft`; nothing says it changed, is gone or could not be read again;
// its analysis files are as damaged as they were.
// Sync Cue Points and Align Cue Points skip the track rather than leave it
// alone (`skips`).
void saidDamaged(const std::string &name, const Scene &s, const SaveLoopResult &result, const QString &changeId,
                 const QString &library, const QString &alsoLeft, bool skips = false)
{
    const std::string extBefore = fs::exists(s.ext) ? readAll(s.ext) : "gone";
    const std::string datBefore = readAll(s.dat);
    const QString notes = result.notes.join(QLatin1Char(' '));
    std::cout << "  " << name << ": notes \"" << notes.toStdString() << "\"\n";
    check(result.error.isEmpty(), name + ": the save goes through: " + result.error.toStdString());
    check((skips ? result.skippedIds : result.leftAloneIds).contains(changeId),
          name + ": left alone: " + result.leftAloneIds.join(QLatin1Char(' ')).toStdString());
    check(result.changedSinceStagedIds.isEmpty(), name + ": not given as changed on the stick since it was chosen");
    check(notes.contains(QStringLiteral("was left alone on ") + library
                         + QStringLiteral(": its analysis file for cue points is damaged or empty, so its cue points "
                                          "were not written there.")),
          name + ": the note says where and that the file is damaged");
    check(alsoLeft.isEmpty() || notes.contains(alsoLeft), name + ": the note says what else was left alone");
    check(notes.contains(QStringLiteral("Analyse again repairs the file")), name + ": the note says what helps");
    check(notes.count(QStringLiteral("beats-C-badcrc-44100")) == 1 && notes.count(QStringLiteral("was left alone on")) == 1,
          name + ": the track is named once, and nothing else");
    check(result.notes.size() == 1, name + ": one note");
    check(!notes.contains(QStringLiteral("changed on the stick")), name + ": nothing says it changed");
    check(!notes.contains(QStringLiteral("not on the stick any more")), name + ": nothing says the file is gone");
    check(!notes.contains(QStringLiteral("could not be read again")), name + ": nothing says it could not be read");
    check(readAll(s.dat) == datBefore && (fs::exists(s.ext) ? readAll(s.ext) : "gone") == extBefore,
          name + ": the analysis files are as the stick left them");
}

void copyCuesOneLibrary(const std::string &name, bool extGone)
{
    const std::optional<Scene> s = scene(name);
    if (!s) {
        return;
    }
    // The other file's cues as OneLibrary lists them, copied onto the
    // row.
    const std::optional<Track> source = oneLibraryRowOf(s->stick, OtherFile);
    if (!source || source->cues.empty()) {
        return check(false, name + ": the other file's OneLibrary row with cues");
    }
    DuplicatesCopyOp op;
    op.source = *source;
    op.targets = {s->row};
    op.targetShiftMs = {0.0};
    const auto change =
        std::make_shared<CopyCuesChange>(QStringLiteral("onelibrary"), s->stick.pioneerQ(), QStringLiteral("group"), op);
    damage(*s, extGone);
    saidDamaged(name, *s, save(s->stick, {change}), change->id(), QStringLiteral("OneLibrary"),
                QStringLiteral("The other copies in its group kept their cue points too."));
}

// Every track of m.db with its cue blobs, as one string to compare.
std::string tracksAndCuesOf(const fs::path &mdb)
{
    std::string out;
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(pathToUtf8(mdb).c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT t.id, hex(p.quickCues), hex(p.loops) FROM Track t LEFT JOIN PerformanceData p "
                                   "ON p.trackId = t.id ORDER BY t.id",
                               -1, &stmt, nullptr)
            == SQLITE_OK) {
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                for (int column = 0; column < 3; ++column) {
                    const auto *text = sqlite3_column_text(stmt, column);
                    out += text ? reinterpret_cast<const char *>(text) : "-";
                    out += column < 2 ? "|" : "\n";
                }
            }
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return out;
}

// File's Engine row as the page reads it.
std::optional<Track> engineRowOf(const Stick &stick, const std::string &file)
{
    infrastructure::engine::LibdjinteropEngineReader reader(pathToUtf8(stick.root / "Engine Library"));
    reader.setCorrectMp3CueTiming(true);
    for (Track &row : reader.readAll()) {
        if (isFile(row, file)) {
            row.format = "engine";
            return row;
        }
    }
    return std::nullopt;
}

// The track's Engine row taken out of m.db after the page read it: its
// cues do not read at all, which is not damage. The track is left alone,
// the note says its cues could not be read again, and nothing calls it
// damaged.
void copyCuesEngineRowGone()
{
    const std::string name = "copy-cues-engine-row-gone";
    const Stick stick = freshStick(name);
    const std::optional<Track> target = engineRowOf(stick, File);
    const std::optional<Track> source = engineRowOf(stick, OtherFile);
    if (!target || !source || source->cues.empty()) {
        return check(false, name + ": the fixture's two Engine rows, the source with cues");
    }
    DuplicatesCopyOp op;
    op.source = *source;
    op.targets = {*target};
    op.targetShiftMs = {0.0};
    const auto change =
        std::make_shared<CopyCuesChange>(QStringLiteral("engine"), stick.engineQ(), QStringLiteral("group"), op);
    const fs::path mdb = stick.root / "Engine Library" / "Database2" / "m.db";
    {
        sqlite3 *db = nullptr;
        const bool open = sqlite3_open(pathToUtf8(mdb).c_str(), &db) == SQLITE_OK;
        const std::string sql = "DELETE FROM Track WHERE id = " + target->sourceId;
        check(open && sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK && sqlite3_changes(db) == 1,
              name + ": the row is taken out of m.db");
        sqlite3_close(db);
    }
    const std::string mdbBefore = tracksAndCuesOf(mdb);
    check(mdbBefore.find('|') != std::string::npos, name + ": m.db's tracks read");
    const SaveLoopResult result = save(stick, {change});
    const QString notes = result.notes.join(QLatin1Char(' '));
    std::cout << "  " << name << ": notes \"" << notes.toStdString() << "\"\n";
    check(result.error.isEmpty(), name + ": the save goes through: " + result.error.toStdString());
    check(result.leftAloneIds.contains(change->id()),
          name + ": left alone: " + result.leftAloneIds.join(QLatin1Char(' ')).toStdString());
    check(notes.contains(QString::fromStdString(target->title)
                         + QStringLiteral(" was left alone: its cues could not be read again at Save, so Seabass "
                                          "cannot tell what changed on the stick.")),
          name + ": the note says its cues could not be read again");
    check(!notes.contains(QStringLiteral("damaged")), name + ": nothing calls it damaged");
    check(result.changedSinceStagedIds.isEmpty(), name + ": not given as changed on the stick since it was chosen");
    check(tracksAndCuesOf(mdb) == mdbBefore, name + ": no track or cue of m.db changed");
}

void restoreMetadataOneLibrary()
{
    const std::string name = "restore-metadata-onelibrary";
    const std::optional<Scene> s = scene(name);
    if (!s) {
        return;
    }
    domain::MetadataRestoreProposal proposal;
    proposal.stickTrack = s->row;
    proposal.cues = s->row.cues;
    proposal.cues.push_back(memory(7000.0));
    proposal.cuesOffered = true;
    const auto change = std::make_shared<RestoreMetadataChange>(QStringLiteral("onelibrary"), s->stick.pioneerQ(),
                                                                QString::fromStdString(s->row.sourceId), proposal, 1);
    damage(*s, false);
    saidDamaged(name, *s, save(s->stick, {change}), change->id(), QStringLiteral("OneLibrary"),
                QStringLiteral("Nothing else of it was restored there."));
}

void repairOneLibrary()
{
    const std::string name = "repair-onelibrary";
    const std::optional<Scene> s = scene(name);
    if (!s) {
        return;
    }
    domain::LibraryConsistencyIssue issue;
    issue.survivor = s->row;
    issue.survivorCues = s->row.cues;
    issue.survivorCues.push_back(memory(7000.0));
    const auto change = std::make_shared<RepairIssueChange>(s->stick.pioneerQ(), issue, 1);
    damage(*s, false);
    saidDamaged(name, *s, save(s->stick, {change}), change->id(), QStringLiteral("OneLibrary"),
                QStringLiteral("Its repair was left alone, the broken rows with it."));
}

// The removed copy's own OneLibrary row: the other file's row copied (its
// cues with it, so OneLibrary gets merged cues and nothing but the damage
// stops the group), its analysis files copied to a folder of their own,
// and the copy pointed at the removed copy's file. One song's rows, as a
// scan folds them by the file they name.
std::optional<Track> oneLibraryRowOfTheCopy(const Stick &stick, const Track &copy)
{
    const std::optional<Track> other = oneLibraryRowOf(stick, OtherFile);
    if (!other || other->cues.empty() || other->analysisFile.empty()) {
        return std::nullopt;
    }
    const std::string dat = "/PIONEER/USBANLZ/P0OW/REMOVED/ANLZ0000.DAT";
    const fs::path from = (stick.root / pathFromUtf8(other->analysisFile.substr(1))).parent_path();
    const fs::path to = (stick.root / pathFromUtf8(dat.substr(1))).parent_path();
    fs::create_directories(to);
    for (const char *extension : {"DAT", "EXT", "2EX"}) {
        const fs::path file = from / (std::string("ANLZ0000.") + extension);
        if (fs::exists(file)) {
            fs::copy_file(file, to / file.filename(), fs::copy_options::overwrite_existing);
        }
    }
    const std::string id = testing::copyOneLibraryRow(stick.str(), other->sourceId);
    const std::string onStick = "/" + pathToGenericUtf8(fs::relative(pathFromUtf8(copy.filePath), stick.root));
    testing::execOnOneLibrary(stick.str(), "UPDATE content SET path = '" + onStick + "', analysisDataFilePath = '" + dat
                                               + "' WHERE content_id = " + id);
    std::optional<Track> row = testing::oneLibraryRowWithCues(stick.str(), id);
    if (!row || row->filePath != copy.filePath || row->cues.empty()) {
        return std::nullopt;
    }
    row->format = "onelibrary";
    return row;
}

enum class CleanupCase { Damaged, DamagedAtScan, CopyNamesAnotherFile };

// DamagedAtScan: the file was damaged already when the page read the row,
// so its cues read back as staged and only the look at Save finds the
// damage. CopyNamesAnotherFile: nothing damaged, but the OneLibrary row
// handed over as the removed copy's names another song's file (#626).
void cleanupOneLibrary(const std::string &name, CleanupCase which)
{
    const bool atScan = which == CleanupCase::DamagedAtScan;
    std::optional<Scene> s = scene(name);
    if (!s) {
        return;
    }
    if (atScan) {
        // Both files cut short, as a pulled stick leaves them with bytes in
        // them: the reader marks the row damaged and finds no cues in
        // either (an empty .DAT it takes for no file and marks nothing).
        // The row's cues are then as the Save reads them, none, and only
        // the look at the files finds the damage.
        truncateAnalysisFiles(*s);
        std::optional<Track> asRead = testing::oneLibraryRowWithCues(s->stick.str(), s->row.sourceId);
        if (!asRead || !asRead->cuesDamaged) {
            return check(false, name + ": the page reads the row as damaged");
        }
        asRead->format = "onelibrary";
        s->row = *asRead;
    }
    std::optional<Track> doomed = deviceLibraryCopyOf(s->stick, s->device);
    if (!doomed) {
        return check(false, name + ": the copy to remove");
    }
    doomed->format = "rekordbox";
    const auto ref = [](const Track &row) {
        domain::CatalogRowRef r;
        r.format = row.format;
        r.sourceId = row.sourceId;
        r.cues = row.cues;
        r.analysisFile = row.analysisFile;
        r.cuesDamaged = row.cuesDamaged;
        r.annotation = domain::TrackAnnotation{row.rating, row.comment};
        return r;
    };
    const std::optional<Track> copyInOneLibrary = which == CleanupCase::CopyNamesAnotherFile
        ? oneLibraryRowOf(s->stick, OtherFile)
        : oneLibraryRowOfTheCopy(s->stick, *doomed);
    if (!copyInOneLibrary || copyInOneLibrary->cues.empty()) {
        return check(false, name + ": a OneLibrary row with cues for the copy");
    }
    domain::DuplicateCleanupPlan plan;
    plan.survivor = s->device;
    plan.survivor.catalogRows = {ref(s->device), ref(s->row)};
    doomed->catalogRows = {ref(*doomed), ref(*copyInOneLibrary)};
    plan.toRemove = {*doomed};
    plan.group.tracks = {plan.survivor, *doomed};
    plan.removedShiftMs = {0.0};
    plan.mergedCuesForSurvivor = s->device.cues;
    plan.mergedCuesForSurvivor.push_back(memory(7000.0));
    check(domain::catalogNeedsMergedCues(plan, "onelibrary"), name + ": OneLibrary gets the merged cues");
    const auto change = std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), s->stick.pioneerQ(), plan, 2);
    if (which == CleanupCase::CopyNamesAnotherFile) {
        const fs::path pdb = s->stick.root / "PIONEER" / "rekordbox" / "export.pdb";
        const fs::path db = s->stick.root / "PIONEER" / "rekordbox" / "exportLibrary.db";
        const std::string pdbBefore = readAll(pdb);
        const std::string dbBefore = readAll(db);
        const SaveLoopResult result = save(s->stick, {change});
        const QString notes = result.notes.join(QLatin1Char(' '));
        std::cout << "  " << name << ": notes \"" << notes.toStdString() << "\"\n";
        check(result.error.isEmpty(), name + ": the save goes through: " + result.error.toStdString());
        check(result.leftAloneIds.contains(change->id()) && result.notedIds.contains(change->id()),
              name + ": left alone by the loop, as still to do");
        check(notes.contains(QStringLiteral("That entry in OneLibrary names another file now.")),
              name + ": the note says the row names another file");
        check(readAll(pdb) == pdbBefore && readAll(db) == dbBefore, name + ": nothing of either library is written");
        check(fs::exists(pathFromUtf8(doomed->filePath)), name + ": the copy is not removed");
        return;
    }
    if (!atScan) {
        damage(*s, false);
    }
    saidDamaged(name, *s, save(s->stick, {change}), change->id(), QStringLiteral("OneLibrary"),
                QStringLiteral("Its group was left as it was, so none of its copies was removed."));
    // The note says why, so the summary points at it and gives no second
    // reason of its own.
    check(change->notesWhyLeftAlone(), name + ": the summary points at the note");
}

// The two sides of a sync, `target` getting one memory cue more than
// `source` has.
std::shared_ptr<SyncPlanChange> syncOf(const Stick &stick, const Track &source, const Track &target, bool asExport)
{
    domain::SyncPlan plan;
    plan.kind = domain::SyncPlan::Kind::Conflict;
    plan.match.trackA = source;
    plan.match.trackB = target;
    plan.direction = domain::SyncPlan::Direction::ToB;
    plan.cuesToApply = source.cues;
    plan.cuesToApply.push_back(memory(7000.0));
    auto change = std::make_shared<SyncPlanChange>(stick.pioneerQ(), stick.engineQ(), plan, 1);
    change->setCheckTargetAsRead(true);
    change->setLeftAloneAsChosen(asExport);
    return change;
}

void syncOntoOneLibrary(const std::string &name, bool asExport)
{
    const std::optional<Scene> s = scene(name);
    if (!s) {
        return;
    }
    const std::optional<Track> engine = engineRowOf(s->stick, File);
    if (!engine) {
        return check(false, name + ": the fixture's Engine row");
    }
    const auto change = syncOf(s->stick, *engine, s->row, asExport);
    damage(*s, true);
    saidDamaged(name, *s, save(s->stick, {change}), change->id(), QStringLiteral("OneLibrary"), {}, !asExport);
}

void syncFromOneLibrary()
{
    const std::string name = "sync-from-onelibrary";
    const std::optional<Scene> s = scene(name);
    if (!s) {
        return;
    }
    const std::optional<Track> engine = engineRowOf(s->stick, File);
    if (!engine) {
        return check(false, name + ": the fixture's Engine row");
    }
    const auto change = syncOf(s->stick, s->row, *engine, false);
    damage(*s, true);
    const std::string engineBefore = tracksAndCuesOf(s->stick.root / "Engine Library" / "Database2" / "m.db");
    saidDamaged(name, *s, save(s->stick, {change}), change->id(), QStringLiteral("OneLibrary"),
                QStringLiteral("Nothing was copied from it."), true);
    check(tracksAndCuesOf(s->stick.root / "Engine Library" / "Database2" / "m.db") == engineBefore,
          name + ": no cue of Engine's changed");
}

void alignOneLibrary(const std::string &name, bool filesGone)
{
    const std::optional<Scene> s = scene(name);
    if (!s) {
        return;
    }
    std::vector<CuePoint> aligned = s->row.cues;
    aligned.front().positionMs += 20.0;
    const auto change = std::make_shared<AlignCuesChange>(s->stick.pioneerQ(), s->row, aligned, 0.0, 1);
    if (!filesGone) {
        damage(*s, true);
        saidDamaged(name, *s, save(s->stick, {change}), change->id(), QStringLiteral("OneLibrary"), {}, true);
        return;
    }
    fs::remove(s->ext);
    fs::remove(s->dat);
    const SaveLoopResult result = save(s->stick, {change});
    const QString notes = result.notes.join(QLatin1Char(' '));
    std::cout << "  " << name << ": notes \"" << notes.toStdString() << "\"\n";
    check(result.error.isEmpty(), name + ": the save goes through: " + result.error.toStdString());
    check(result.skippedIds.contains(change->id()), name + ": left alone");
    check(notes.contains(QStringLiteral("was left alone: its cue points could not be read again.")),
          name + ": the note says its cue points could not be read");
    check(!notes.contains(QStringLiteral("changed")) && !notes.contains(QStringLiteral("damaged")),
          name + ": nothing says they changed or are damaged");
    check(result.changedSinceStagedIds.isEmpty(), name + ": not given as changed on the stick since it was chosen");
    check(!fs::exists(s->ext) && !fs::exists(s->dat), name + ": no analysis file is made");
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc < 2) {
        std::cerr << "usage: damage_wording_test CASE\n";
        return 2;
    }
    const std::string which = argv[1];
    if (which == "copy-cues-onelibrary") {
        copyCuesOneLibrary(which, false);
    } else if (which == "copy-cues-onelibrary-ext-gone") {
        copyCuesOneLibrary(which, true);
    } else if (which == "copy-cues-engine-row-gone") {
        copyCuesEngineRowGone();
    } else if (which == "restore-metadata-onelibrary") {
        restoreMetadataOneLibrary();
    } else if (which == "repair-onelibrary") {
        repairOneLibrary();
    } else if (which == "cleanup-onelibrary") {
        cleanupOneLibrary(which, CleanupCase::Damaged);
    } else if (which == "cleanup-onelibrary-damaged-at-scan") {
        cleanupOneLibrary(which, CleanupCase::DamagedAtScan);
    } else if (which == "cleanup-copy-names-another-file") {
        cleanupOneLibrary(which, CleanupCase::CopyNamesAnotherFile);
    } else if (which == "sync-onelibrary") {
        syncOntoOneLibrary(which, false);
    } else if (which == "sync-export-onelibrary") {
        syncOntoOneLibrary(which, true);
    } else if (which == "sync-from-onelibrary") {
        syncFromOneLibrary();
    } else if (which == "align-onelibrary") {
        alignOneLibrary(which, false);
    } else if (which == "align-onelibrary-files-gone") {
        alignOneLibrary(which, true);
    } else {
        std::cerr << "unknown case " << which << "\n";
        return 2;
    }
    if (failures > 0) {
        std::cerr << which << ": " << failures << " failure(s)\n";
        return 1;
    }
    std::cout << which << " OK\n";
    return 0;
}
