// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Bug #625: a row taken out of export.pdb with another one kept in its place
// gives that one its My Tags in exportExt.pdb too, where players that do not
// read OneLibrary find them. Bug #638: a deleted track's go with it. On scratch copies of tests/fixtures/mytags; the
// audio files are made up, and none has an analysis file.
//
// Cases (argv[1]):
//   bytes     a row taken out is byte for byte what rekordbox wrote for it
//   removed   the same for a track whose tags go with it
//   order     a track is given a tag and is then deleted, or is deleted while
//             others pass theirs on
//   chain     a track is given a tag and passes it on; one file, one write
//   strict    a table of tagged tracks of another form is refused, nothing
//             changed
//   only      Clean Up, a tag only on the removed copy
//   both      Clean Up, the same tag on both copies
//   two       Clean Up, two removed copies with one tag in common
//   untagged  Clean Up, the removed copy has no tag: the file is not written
//   damaged   Clean Up with a file it cannot trust: byte for byte as it was,
//             the copy is removed all the same and the save says so
//   undo      Undo Last Save brings exportExt.pdb back byte for byte
//   cancelled a cancel after the first of two groups: its tag has moved
//   repair    Library Health's repair of a row whose file is gone, with Undo
//   failed    a later change fails: the file is as before the save
//   commit    OneLibrary's scratch copy cannot be put on the stick: the file
//             is never written
//   changed   another export of the file is put there after the group is
//             done: left as it is, the save says so, and Undo Last Save asks
//             before it goes over it
//   delete    Delete from Stick, with Undo Last Save
//   several   two tracks at once, one of them with two rows; the third's stay
//   firstgone two tracks at once, the first of them gone before the save
//   kept      a delete that leaves the track alone (it is in a playlist)
//   back      a later change fails: the deleted track's tags are back
//   mixed     Clean Up and a delete in one save, of the kept copy as well
//   unread    a delete with a file it cannot trust, or that another program
//             changed during the save: it stays, and the save says so

#include <QCoreApplication>
#include <QString>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "application/path_key.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "application/use_cases/collapse_catalog_rows.hpp"
#include "domain/duplicate_cleanup.hpp"
#include "domain/library_consistency.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/cleanup_group_change.hpp"
#include "gui/edit/changes/delete_tracks_change.hpp"
#include "gui/edit/changes/moved_tag_links.hpp"
#include "gui/edit/changes/repair_issue_change.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/export_ext_tags.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/undo_fingerprint.hpp"
#include "mytag_fixture.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
using infrastructure::rekordbox::PdbRowWriter;
using infrastructure::rekordbox::TagLinksUnknown;
using seabass::testing::ExportExtFile;
namespace fs = std::filesystem;

namespace
{

// tests/fixtures/mytags/README.md
constexpr std::uint32_t kEight = 2382471205;
constexpr std::uint32_t kFifteen = 2226801761;
constexpr std::uint32_t kNine = 1374247041;

using Ids = std::set<std::uint32_t>;
using ByTrack = std::map<std::string, Ids>;

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAIL: ") << what << "\n";
    failures += ok ? 0 : 1;
}

struct Stick
{
    fs::path root;
    fs::path pioneer() const { return root / "PIONEER"; }
    fs::path ext() const { return pioneer() / "rekordbox" / "exportExt.pdb"; }
};

std::string bytesOf(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

std::vector<domain::Track> deviceRows(const Stick &stick)
{
    infrastructure::rekordbox::KaitaiRekordboxReader reader(pathToUtf8(stick.pioneer()));
    auto rows = reader.readTracks();
    reader.fillCues(rows);
    return rows;
}

std::vector<domain::Track> plusRows(const Stick &stick)
{
    infrastructure::onelibrary::OneLibraryReader reader(pathToUtf8(stick.pioneer()), infrastructure::ReadFor::Writing);
    auto rows = reader.readTracks();
    reader.fillCues(rows);
    return rows;
}

Stick freshStick(const std::string &name, int number = 1)
{
    const Stick stick{testing::scratchRoot() / ("seabass_moved_tag_links_" + name)};
    std::error_code ec;
    fs::remove_all(stick.root, ec);
    fs::create_directories(stick.root);
    fs::copy(pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "mytags" / ("export" + std::to_string(number)) / "PIONEER",
             stick.pioneer(), fs::copy_options::recursive);
    for (const domain::Track &row : deviceRows(stick)) {
        const fs::path file = pathFromUtf8(row.filePath);
        fs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << "audio of row " << row.sourceId;
    }
    return stick;
}

ByTrack tagsOf(const std::vector<domain::Track> &rows)
{
    ByTrack tags;
    for (const domain::Track &row : rows) {
        Ids &ids = tags[row.sourceId];
        for (const auto &tag : row.myTags.tags) {
            ids.insert(tag.id);
        }
        check(row.myTags.read(), "the tags of row " + row.sourceId + " of " + row.format + " read");
    }
    return tags;
}

// Both files of the stick say the same, and this.
void checkTags(const Stick &stick, const ByTrack &expected, const std::string &what)
{
    check(tagsOf(deviceRows(stick)) == expected, what + ": exportExt.pdb");
    check(tagsOf(plusRows(stick)) == expected, what + ": OneLibrary");
}

domain::Track copyOf(const Stick &stick, const std::string &id)
{
    auto rows = deviceRows(stick);
    const auto plus = plusRows(stick);
    rows.insert(rows.end(), plus.begin(), plus.end());
    for (const domain::Track &file : application::collapseCatalogRows(rows)) {
        if (domain::rowIdIn(file, "rekordbox") == id) {
            return file;
        }
    }
    check(false, "the stick lists row " + id);
    return {};
}

domain::DuplicateCleanupPlan planOf(const Stick &stick, const std::string &kept, const std::vector<std::string> &removed)
{
    domain::DuplicateCleanupPlan plan;
    plan.survivor = copyOf(stick, kept);
    plan.group.tracks = {plan.survivor};
    for (const std::string &id : removed) {
        plan.toRemove.push_back(copyOf(stick, id));
        plan.group.tracks.push_back(plan.toRemove.back());
        plan.removedShiftMs.push_back(0.0);
    }
    return plan;
}

std::shared_ptr<PendingChange> cleanUp(const Stick &stick, const std::string &kept, const std::vector<std::string> &removed)
{
    return std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), pathToQString(stick.pioneer()),
                                                planOf(stick, kept, removed), 1);
}

SaveLoopResult save(const Stick &stick, const std::vector<std::shared_ptr<PendingChange>> &changes,
                    application::CancellationToken token = {})
{
    LibraryCatalogCache::instance().invalidate("rekordbox", pathToUtf8(stick.pioneer()));
    LibraryCatalogCache::instance().invalidate("onelibrary", pathToUtf8(stick.pioneer()));
    SaveContext ctx(token, application::NullProgressReporter::instance(), {}, pathToQString(stick.pioneer()), QString());
    SaveLoopResult result = runSaveLoop(changes, ctx);
    for (const QString &note : result.notes) {
        std::cout << "note: " << note.toStdString() << "\n";
    }
    if (!result.error.isEmpty()) {
        std::cout << "error: " << result.error.toStdString() << "\n";
    }
    return result;
}

bool saysTagsStayed(const SaveLoopResult &result)
{
    return std::count_if(result.notes.begin(), result.notes.end(),
                         [](const QString &note) { return note.contains(QLatin1String("exportExt.pdb")); })
        == 1;
}

void checkCleaned(const SaveLoopResult &result, const std::string &what)
{
    check(result.error.isEmpty() && result.appliedIds.size() == 1 && result.leftAloneIds.isEmpty(), what + " is cleaned up");
    check(!saysTagsStayed(result), what + ": the save has nothing to say of the tags");
}

// The one page of a table, without the number of the edit that wrote it last.
std::string pageOf(const ExportExtFile &file, std::size_t at)
{
    std::string page = file.bytes.substr(at, file.pageLength());
    page.replace(16, 4, 4, '\0');
    return page;
}

void bytesCase()
{
    // rekordbox took track 3's one tag out between these two exports. Track
    // 2's is made the same one in both, so that it is there already.
    const Stick before = freshStick("bytes_before", 1);
    const Stick after = freshStick("bytes_after", 2);
    for (const Stick *stick : {&before, &after}) {
        ExportExtFile file(stick->ext());
        file.put(file.tagged(2).row + 8, kFifteen);
        file.save();
    }
    const ExportExtFile was(before.ext());
    PdbRowWriter writer(pathToUtf8(before.ext()), PdbRowWriter::Format::ExportExt);
    check(writer.taggedTracks() == Ids{1, 2, 3}, "the tracks that have a tag");
    check(writer.moveTagLinks({{3, 2}}) == 1, "one row is changed");
    check(writer.commit(), "the file is written: " + writer.commitRefusal());
    const ExportExtFile ours(before.ext());
    const ExportExtFile theirs(after.ext());
    const auto type = ExportExtFile::TagTracks;
    check(pageOf(ours, ours.lastPage(type)) == pageOf(theirs, theirs.lastPage(type)), "the page of rows is rekordbox's");
    check(pageOf(ours, ours.firstPage(type)) == pageOf(theirs, theirs.firstPage(type)), "the page of the index is rekordbox's");
    check(ours.bytes.size() == was.bytes.size(), "no page is added");
    bool othersSame = true;
    for (std::size_t at = ours.pageLength(); at < ours.bytes.size(); at += ours.pageLength()) {
        if (at != ours.firstPage(type) && at != ours.lastPage(type)) {
            othersSame = othersSame && ours.bytes.compare(at, ours.pageLength(), was.bytes, at, ours.pageLength()) == 0;
        }
    }
    check(othersSame, "every other page is as it was");
}

void removedCase()
{
    // What rekordbox did between these two exports, to the byte.
    const Stick before = freshStick("removed_before", 1);
    const Stick after = freshStick("removed_after", 2);
    const ExportExtFile was(before.ext());
    PdbRowWriter writer(pathToUtf8(before.ext()), PdbRowWriter::Format::ExportExt);
    check(writer.moveTagLinks({{3, std::nullopt}}) == 1, "one row is taken out");
    check(writer.commit(), "the file is written: " + writer.commitRefusal());
    const ExportExtFile ours(before.ext());
    const ExportExtFile theirs(after.ext());
    const auto type = ExportExtFile::TagTracks;
    check(pageOf(ours, ours.lastPage(type)) == pageOf(theirs, theirs.lastPage(type)), "the page of rows is rekordbox's");
    check(pageOf(ours, ours.firstPage(type)) == pageOf(theirs, theirs.firstPage(type)), "the page of the index is rekordbox's");
    check(ours.bytes.size() == was.bytes.size(), "no page is added");
}

void orderCase()
{
    const Stick given = freshStick("order_given");
    PdbRowWriter first(pathToUtf8(given.ext()), PdbRowWriter::Format::ExportExt);
    check(first.moveTagLinks({{3, 2}, {2, std::nullopt}}) == 3, "one row moves, then two go");
    check(first.commit(), "the file is written: " + first.commitRefusal());
    check(tagsOf(deviceRows(given)) == ByTrack{{"1", {kEight, kNine}}, {"2", {}}, {"3", {}}}, "track 1 alone has tags");

    const Stick other = freshStick("order_other");
    PdbRowWriter second(pathToUtf8(other.ext()), PdbRowWriter::Format::ExportExt);
    check(second.moveTagLinks({{1, std::nullopt}, {3, 2}}) == 3, "two rows go, one moves");
    check(second.commit(), "the file is written: " + second.commitRefusal());
    check(tagsOf(deviceRows(other)) == ByTrack{{"1", {}}, {"2", {kEight, kFifteen}}, {"3", {}}}, "track 2 has both");
}

void chainCase()
{
    const Stick stick = freshStick("chain");
    PdbRowWriter writer(pathToUtf8(stick.ext()), PdbRowWriter::Format::ExportExt);
    check(writer.moveTagLinks({{3, 2}, {2, 1}}) == 3, "three rows are changed");
    check(writer.commit(), "the file is written: " + writer.commitRefusal());
    const ByTrack expected = {{"1", {kEight, kNine, kFifteen}}, {"2", {}}, {"3", {}}};
    check(tagsOf(deviceRows(stick)) == expected, "all tags are the last track's");
}

void refused(const std::string &name, const std::function<void(ExportExtFile &)> &damage)
{
    const Stick stick = freshStick("strict");
    ExportExtFile file(stick.ext());
    damage(file);
    file.save();
    PdbRowWriter writer(pathToUtf8(stick.ext()), PdbRowWriter::Format::ExportExt);
    bool threw = false;
    try {
        writer.moveTagLinks({{3, 2}});
    } catch (const TagLinksUnknown &e) {
        threw = true;
        std::cout << "refused: " << e.what() << "\n";
    }
    check(threw && !writer.hasEdits(), name + " is refused, nothing changed");
}

void strictCase()
{
    const auto type = ExportExtFile::TagTracks;
    refused("a row that ends otherwise", [](ExportExtFile &f) { f.put(f.tagged(1).row + 12, 7); });
    refused("a row past the page's rows", [](ExportExtFile &f) { f.put(f.tagged(1).offsetAt, 4000, 2); });
    refused("two rows in one place", [](ExportExtFile &f) { f.put(f.tagged(2).offsetAt, f.get(f.tagged(3).offsetAt, 2), 2); });
    refused("a page of another number", [](ExportExtFile &f) { f.put(f.lastPage(type) + 4, 99); });
    refused("a page that counts otherwise", [](ExportExtFile &f) { f.clearPresent(f.tagged(1)); });
    refused("a chain that goes round", [](ExportExtFile &f) { f.put(f.firstPage(type) + ExportExtFile::NextPage,
                                                                    f.get(f.firstPage(type) + 4)); });
}

void onlyCase()
{
    const Stick stick = freshStick("only");
    checkCleaned(save(stick, {cleanUp(stick, "2", {"3"})}), "a copy whose tag the kept one lacks");
    checkTags(stick, {{"1", {kEight, kNine}}, {"2", {kEight, kFifteen}}}, "the kept copy has both");
}

void bothCase()
{
    const Stick stick = freshStick("both");
    checkCleaned(save(stick, {cleanUp(stick, "1", {"2"})}), "a copy whose tag the kept one has");
    checkTags(stick, {{"1", {kEight, kNine}}, {"3", {kFifteen}}}, "the kept copy has it once");
    PdbRowWriter writer(pathToUtf8(stick.ext()), PdbRowWriter::Format::ExportExt);
    check(writer.taggedTracks() == Ids{1, 3}, "no row of the removed copy is left");
}

void twoCase()
{
    const Stick stick = freshStick("two");
    checkCleaned(save(stick, {cleanUp(stick, "3", {"1", "2"})}), "two copies with one tag in common");
    checkTags(stick, {{"3", {kEight, kNine, kFifteen}}}, "the kept copy has every tag");
}

void untaggedCase()
{
    const Stick stick = freshStick("untagged", 2);
    const std::string before = bytesOf(stick.ext());
    checkCleaned(save(stick, {cleanUp(stick, "2", {"3"})}), "a copy without a tag");
    check(bytesOf(stick.ext()) == before, "exportExt.pdb is not written");
}

void damagedCase()
{
    const Stick stick = freshStick("damaged");
    const auto change = cleanUp(stick, "2", {"3"});
    ExportExtFile file(stick.ext());
    file.put(file.tagged(1).row + 12, 7);
    file.save();
    const std::string before = bytesOf(stick.ext());
    const SaveLoopResult result = save(stick, {change});
    check(result.error.isEmpty() && result.appliedIds.size() == 1 && result.leftAloneIds.isEmpty(), "the copy is removed");
    check(bytesOf(stick.ext()) == before, "exportExt.pdb is byte for byte as it was");
    check(saysTagsStayed(result), "the save says so, once");
    check(deviceRows(stick).size() == 2 && plusRows(stick).size() == 2, "both libraries list two tracks");
    check(tagsOf(plusRows(stick)).at("2") == Ids{kEight, kFifteen}, "OneLibrary's tags moved");
}

void undoCase()
{
    const Stick stick = freshStick("undo");
    const std::string before = bytesOf(stick.ext());
    const SaveLoopResult result = save(stick, {cleanUp(stick, "2", {"3"})});
    checkCleaned(result, "the group");
    check(bytesOf(stick.ext()) != before, "exportExt.pdb was written");
    // With the save's fingerprints: a file it wrote and did not note is one
    // Undo refuses to go over.
    const SaveLoopResult undone =
        save(stick, {std::make_shared<RestoreBackupsChange>(result.backups, result.afterFingerprints)});
    check(undone.error.isEmpty(), "Undo Last Save goes through");
    check(bytesOf(stick.ext()) == before, "exportExt.pdb is byte for byte as before the save");
    checkTags(stick, {{"1", {kEight, kNine}}, {"2", {kEight}}, {"3", {kFifteen}}}, "every track has its tags back");
}

class CancelsOnceDone : public CleanupGroupChange
{
public:
    CancelsOnceDone(const Stick &stick, domain::DuplicateCleanupPlan plan, application::CancellationToken token)
        : CleanupGroupChange(QStringLiteral("rekordbox"), pathToQString(stick.pioneer()), std::move(plan), 1),
          m_token(std::move(token))
    {
    }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        const ChangeOutcome outcome = CleanupGroupChange::apply(ctx);
        m_token.cancel();
        return outcome;
    }

private:
    application::CancellationToken m_token;
};

class Fails : public CleanupGroupChange
{
public:
    using CleanupGroupChange::CleanupGroupChange;
    ChangeOutcome apply(SaveContext &) override { return ChangeOutcome::failure(QStringLiteral("made to fail")); }
};

void cancelledCase()
{
    const Stick stick = freshStick("cancelled");
    application::CancellationToken token;
    const auto first = std::make_shared<CancelsOnceDone>(stick, planOf(stick, "2", {"3"}), token);
    const SaveLoopResult result = save(stick, {first, cleanUp(stick, "1", {"2"})}, token);
    check(result.cancelled && result.error.isEmpty() && result.appliedIds.size() == 1, "the first group alone is in");
    checkTags(stick, {{"1", {kEight, kNine}}, {"2", {kEight, kFifteen}}}, "its tag has moved");
}

void repairCase()
{
    const Stick stick = freshStick("repair");
    const std::string before = bytesOf(stick.ext());
    domain::LibraryConsistencyIssue issue;
    issue.kind = domain::LibraryConsistencyIssue::Kind::Repairable;
    for (const domain::Track &row : deviceRows(stick)) {
        if (row.sourceId == "2") {
            issue.survivor = row;
        } else if (row.sourceId == "3") {
            issue.brokenGroup = {row};
        }
    }
    if (!issue.survivor || issue.brokenGroup.empty()) {
        check(false, "the stick lists rows 2 and 3");
        return;
    }
    fs::remove(pathFromUtf8(issue.brokenGroup.front().filePath));
    const SaveLoopResult result =
        save(stick, {std::make_shared<RepairIssueChange>(pathToQString(stick.pioneer()), issue, 1)});
    checkCleaned(result, "the broken row");
    checkTags(stick, {{"1", {kEight, kNine}}, {"2", {kEight, kFifteen}}}, "the kept row has both");
    const SaveLoopResult undone =
        save(stick, {std::make_shared<RestoreBackupsChange>(result.backups, result.afterFingerprints)});
    check(undone.error.isEmpty(), "Undo Last Save goes through");
    check(bytesOf(stick.ext()) == before, "exportExt.pdb is byte for byte as before the save");
}

void failedCase()
{
    const Stick stick = freshStick("failed");
    const std::string before = bytesOf(stick.ext());
    const auto second = std::make_shared<Fails>(QStringLiteral("rekordbox"), pathToQString(stick.pioneer()),
                                                planOf(stick, "1", {"2"}), 1);
    const SaveLoopResult result = save(stick, {cleanUp(stick, "2", {"3"}), second});
    check(!result.error.isEmpty() && result.rolledBack, "the save goes back");
    check(bytesOf(stick.ext()) == before, "exportExt.pdb is byte for byte as before the save");
    checkTags(stick, {{"1", {kEight, kNine}}, {"2", {kEight}}, {"3", {kFifteen}}}, "every track has its own tags");
}

// Moves the tag and writes a scratch copy of OneLibrary, which is gone when
// the save wants to put it on the stick. No save of today does both: only
// playlist edits get such a copy.
class LosesItsScratchCopy : public CleanupGroupChange
{
public:
    LosesItsScratchCopy(const Stick &stick, domain::DuplicateCleanupPlan plan)
        : CleanupGroupChange(QStringLiteral("rekordbox"), pathToQString(stick.pioneer()), std::move(plan), 1), m_stick(stick)
    {
    }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        moveTagLinksAtTheEnd(ctx, pathToUtf8(m_stick.pioneer()), {{"3", "2"}}, "test");
        auto &session = ctx.shared<FormatWriteSession>("test:onelibrary", [&] {
            return std::make_unique<FormatWriteSession>("onelibrary", pathToUtf8(m_stick.pioneer()), 1000, "test", ctx);
        });
        check(session.usesScratch(), "OneLibrary has a scratch copy");
        session.noteItemApplied();
        fs::remove(pathFromUtf8(session.writeRoot()) / "rekordbox" / "exportLibrary.db");
        // Runs after the tags' own hook, and before the save goes back.
        ctx.onLibrariesCommitted([this, &ctx](bool) {
            failedByThen = ctx.saveFailed();
            atTheEnd = bytesOf(m_stick.ext());
        });
        return ChangeOutcome::success();
    }
    bool failedByThen = false;
    std::string atTheEnd;

private:
    Stick m_stick;
};

void commitCase()
{
    const Stick stick = freshStick("commit");
    const std::string before = bytesOf(stick.ext());
    const auto change = std::make_shared<LosesItsScratchCopy>(stick, planOf(stick, "2", {"3"}));
    const SaveLoopResult result = save(stick, {change});
    check(!result.error.isEmpty() && result.rolledBack && result.appliedIds.isEmpty(), "the save goes back");
    check(change->failedByThen, "OneLibrary's commit has failed when the tags' turn comes");
    check(change->atTheEnd == before, "exportExt.pdb was not written then");
    check(bytesOf(stick.ext()) == before, "nor is it changed after the save");
}

// `file` is put in the place of exportExt.pdb once the group is done.
class AnotherExportComes : public CleanupGroupChange
{
public:
    AnotherExportComes(const Stick &stick, domain::DuplicateCleanupPlan plan, fs::path file)
        : CleanupGroupChange(QStringLiteral("rekordbox"), pathToQString(stick.pioneer()), std::move(plan), 1), m_stick(stick),
          m_file(std::move(file))
    {
    }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        const ChangeOutcome outcome = CleanupGroupChange::apply(ctx);
        fs::copy_file(m_file, m_stick.ext(), fs::copy_options::overwrite_existing);
        return outcome;
    }

private:
    Stick m_stick;
    fs::path m_file;
};

void changedCase()
{
    const Stick stick = freshStick("changed");
    const fs::path other =
        pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "mytags" / "export3" / "PIONEER" / "rekordbox" / "exportExt.pdb";
    const std::string theirs = bytesOf(other);
    const std::string before = bytesOf(stick.ext());
    const std::string pdbBefore = bytesOf(stick.pioneer() / "rekordbox" / "export.pdb");
    // So there would be something to move in it.
    check(PdbRowWriter(pathToUtf8(other), PdbRowWriter::Format::ExportExt).taggedTracks().contains(2),
          "the other export has a tag on the removed copy's number");
    check(theirs != before, "it is another file");
    const SaveLoopResult result = save(stick, {std::make_shared<AnotherExportComes>(stick, planOf(stick, "1", {"2"}), other)});
    check(result.error.isEmpty() && result.appliedIds.size() == 1, "the copy is removed");
    check(bytesOf(stick.ext()) == theirs, "exportExt.pdb is byte for byte the other export's");
    check(saysTagsStayed(result), "the save says so, once");

    const std::string key = application::normalizedPathKey(pathToUtf8(stick.ext()));
    check(result.changedDuringSave == std::set<std::string>{key}, "that file alone is not the save's to vouch for");
    // As LibraryEditSession keeps them for Undo Last Save.
    UndoFingerprints kept = result.afterFingerprints;
    for (const std::string &changed : result.changedDuringSave) {
        infrastructure::UndoFingerprint marked = infrastructure::undoFingerprintUnknown();
        marked.changedSince = true;
        marked.changedDuringSave = true;
        kept.insert_or_assign(changed, marked);
    }
    const auto pdb = stick.pioneer() / "rekordbox" / "export.pdb";
    const std::string pdbAfter = bytesOf(pdb);
    const SaveLoopResult asked = save(stick, {std::make_shared<RestoreBackupsChange>(result.backups, kept)});
    check(!asked.error.isEmpty() && asked.undoAsk.size() == 1 && asked.undoAsk.contains(key), "Undo Last Save asks about it");
    check(bytesOf(stick.ext()) == theirs && bytesOf(pdb) == pdbAfter, "nothing is put back before the yes");
    const auto yes = std::make_shared<RestoreBackupsChange>(result.backups, kept);
    yes->allowOver(asked.undoAsk);
    const SaveLoopResult undone = save(stick, {yes});
    check(undone.error.isEmpty() && undone.undoAsk.empty(), "after the yes it goes through");
    check(bytesOf(stick.ext()) == before && bytesOf(pdb) == pdbBefore, "both files are as before the save");
}

// Delete from Stick, of each of `ids`.
std::vector<std::shared_ptr<PendingChange>> deleted(const Stick &stick, const std::vector<std::string> &ids)
{
    auto rows = deviceRows(stick);
    const auto plus = plusRows(stick);
    rows.insert(rows.end(), plus.begin(), plus.end());
    std::vector<std::shared_ptr<PendingChange>> changes;
    for (const std::string &id : ids) {
        DeleteTracksChange::Entry entry;
        for (const domain::Track &row : rows) {
            if (row.format == "rekordbox" && row.sourceId == id) {
                entry.filePath = row.filePath;
                entry.title = row.title;
                entry.artist = row.artist;
            }
        }
        check(!entry.filePath.empty(), "the stick lists row " + id);
        std::set<std::string> playlists;
        for (const domain::Track &row : rows) {
            if (row.filePath == entry.filePath) {
                entry.rows.push_back(row);
                for (const auto &membership : row.playlists) {
                    playlists.insert(membership.name);
                }
            }
        }
        changes.push_back(DeleteTracksChange::forTrack(pathToQString(stick.pioneer()), QString(), entry, playlists));
    }
    return changes;
}

// exportExt.pdb has nothing on a track the library does not list.
bool nothingLeftBehind(const Stick &stick)
{
    std::set<std::uint32_t> listed;
    for (const domain::Track &row : deviceRows(stick)) {
        listed.insert(static_cast<std::uint32_t>(std::stoul(row.sourceId)));
    }
    const Ids tagged = PdbRowWriter(pathToUtf8(stick.ext()), PdbRowWriter::Format::ExportExt).taggedTracks();
    const auto read = infrastructure::rekordbox::readExportExtTags(pathToUtf8(stick.pioneer()),
                                                                   [&](std::uint32_t id) { return listed.contains(id); });
    for (const std::string &note : read.notes()) {
        std::cout << "exportExt.pdb: " << note << "\n";
    }
    return read.notes().empty() && std::includes(listed.begin(), listed.end(), tagged.begin(), tagged.end());
}

const ByTrack kAsExported = {{"1", {kEight, kNine}}, {"2", {kEight}}, {"3", {kFifteen}}};

void deleteCase()
{
    const Stick stick = freshStick("delete");
    const std::string before = bytesOf(stick.ext());
    const SaveLoopResult result = save(stick, deleted(stick, {"2"}));
    check(result.error.isEmpty() && result.appliedIds.size() == 1, "the track is deleted");
    check(!saysTagsStayed(result), "the save has nothing to say of the tags");
    // Track 1 has the tag of track 2 as well.
    checkTags(stick, {{"1", {kEight, kNine}}, {"3", {kFifteen}}}, "the others have their tags");
    check(nothingLeftBehind(stick), "exportExt.pdb has nothing left of the deleted track");
    const SaveLoopResult undone =
        save(stick, {std::make_shared<RestoreBackupsChange>(result.backups, result.afterFingerprints)});
    check(undone.error.isEmpty(), "Undo Last Save goes through");
    check(bytesOf(stick.ext()) == before, "exportExt.pdb is byte for byte as before the save");
    checkTags(stick, kAsExported, "every track has its tags back");
}

// A second row of export.pdb for the file of row `id`; returns its id.
std::uint32_t secondRowOf(const Stick &stick, const std::string &id)
{
    std::string stored;
    for (const domain::Track &row : deviceRows(stick)) {
        if (row.sourceId == id) {
            stored = "/" + pathToGenericUtf8(pathFromUtf8(row.filePath).lexically_relative(stick.root));
        }
    }
    const std::size_t name = stored.find_last_of('/') + 1;
    if (stored.size() < 2) {
        check(false, "the stick lists row " + id);
        return 0;
    }
    PdbRowWriter rows(pathToUtf8(stick.pioneer() / "rekordbox" / "export.pdb"));
    PdbRowWriter::NewTrack track;
    // addTrack() takes no second row of a file: made as another, then renamed.
    track.pathOnStick = stored;
    track.pathOnStick[name] = stored[name] == 'x' ? 'y' : 'x';
    track.title = "Second row";
    track.date = "2026-12-29";
    const std::uint32_t added = rows.addTrack(track);
    std::string refusal;
    check(rows.setTrackFilePath(added, stored.substr(name), stored, &refusal), "the second row names the file " + refusal);
    check(rows.commit(), "export.pdb is written");
    return added;
}

void severalCase()
{
    const Stick stick = freshStick("several");
    ExportExtFile file(stick.ext());
    file.tagTrack(secondRowOf(stick, "3"), kNine);
    file.save();
    const SaveLoopResult result = save(stick, deleted(stick, {"3", "2"}));
    check(result.error.isEmpty() && result.appliedIds.size() == 2, "both tracks are deleted");
    check(!saysTagsStayed(result), "the save has nothing to say of the tags");
    checkTags(stick, {{"1", {kEight, kNine}}}, "the other track has its tags");
    check(nothingLeftBehind(stick), "exportExt.pdb has nothing left of any of the three rows");
}

void firstGoneCase()
{
    // All are deleted by the first one's change, which has nothing to do for
    // its own track.
    const Stick stick = freshStick("first_gone");
    const auto changes = deleted(stick, {"3", "2"});
    PdbRowWriter rows(pathToUtf8(stick.pioneer() / "rekordbox" / "export.pdb"));
    check(rows.removeTracks({3}) == Ids{3} && rows.commit(), "track 3 goes from export.pdb before the save");
    {
        infrastructure::onelibrary::OneLibraryCueWriter plus(pathToUtf8(stick.pioneer()));
        plus.removeTracksByContentIds({3});
    }
    PdbRowWriter tags(pathToUtf8(stick.ext()), PdbRowWriter::Format::ExportExt);
    check(tags.moveTagLinks({{3, std::nullopt}}) == 1 && tags.commit(), "its tag goes too");
    checkTags(stick, {{"1", {kEight, kNine}}, {"2", {kEight}}}, "two tracks are left before the save");
    const SaveLoopResult result = save(stick, changes);
    check(result.error.isEmpty() && result.skippedIds == QStringList{changes.front()->id()}, "only the first is skipped");
    check(!saysTagsStayed(result), "the save has nothing to say of the tags");
    checkTags(stick, {{"1", {kEight, kNine}}}, "the other track has its tags");
    check(nothingLeftBehind(stick), "exportExt.pdb has nothing left of the deleted track");
}

void keptCase()
{
    const Stick stick = freshStick("kept");
    DeleteTracksChange::Entry entry;
    for (const auto &rows : {deviceRows(stick), plusRows(stick)}) {
        for (const domain::Track &row : rows) {
            if (row.sourceId == "3") {
                entry.filePath = row.filePath;
                entry.title = row.title;
                entry.rows.push_back(row);
            }
        }
    }
    PdbRowWriter rows(pathToUtf8(stick.pioneer() / "rekordbox" / "export.pdb"));
    rows.appendPlaylistEntries(rows.createPlaylist(0, "Got into this one", false), {3});
    check(rows.commit(), "export.pdb is written");
    const std::string before = bytesOf(stick.ext());
    // Library Health's delete of a track in no playlist.
    const SaveLoopResult result = save(stick,
                                       {std::make_shared<DeleteTracksChange>(pathToQString(stick.pioneer()), QString(),
                                                                             std::vector<DeleteTracksChange::Entry>{entry})});
    // Left alone counts as applied too, see SaveLoopResult.
    check(result.error.isEmpty() && result.skippedIds.size() == 1 && result.appliedIds == result.skippedIds,
          "the track is left alone");
    const auto left = deviceRows(stick);
    check(std::any_of(left.begin(), left.end(), [](const domain::Track &row) { return row.sourceId == "3"; }),
          "rekordbox's library still has it");
    check(bytesOf(stick.ext()) == before, "exportExt.pdb is not written");
    checkTags(stick, kAsExported, "every track has its tags");
}

void backCase()
{
    const Stick stick = freshStick("back");
    const std::string before = bytesOf(stick.ext());
    auto changes = deleted(stick, {"3"});
    changes.push_back(std::make_shared<Fails>(QStringLiteral("rekordbox"), pathToQString(stick.pioneer()),
                                              planOf(stick, "1", {"2"}), 1));
    const SaveLoopResult result = save(stick, changes);
    check(!result.error.isEmpty() && result.rolledBack, "the save goes back");
    check(bytesOf(stick.ext()) == before, "exportExt.pdb is byte for byte as before the save");
    checkTags(stick, kAsExported, "every track has its own tags");
}

void mixedCase()
{
    // One track's tag moves, another track goes.
    const Stick stick = freshStick("mixed");
    auto changes = deleted(stick, {"1"});
    changes.insert(changes.begin(), cleanUp(stick, "2", {"3"}));
    const SaveLoopResult result = save(stick, changes);
    check(result.error.isEmpty() && result.appliedIds.size() == 2, "both changes are in");
    check(!saysTagsStayed(result), "the save has nothing to say of the tags");
    checkTags(stick, {{"2", {kEight, kFifteen}}}, "the kept copy has both tags");
    check(nothingLeftBehind(stick), "exportExt.pdb has nothing left of the other two");

    // The kept copy is given a tag and then deleted itself.
    const Stick both = freshStick("mixed_both");
    changes = deleted(both, {"2"});
    changes.insert(changes.begin(), cleanUp(both, "2", {"3"}));
    const SaveLoopResult gone = save(both, changes);
    check(gone.error.isEmpty() && gone.appliedIds.size() == 2, "the kept copy is deleted too");
    checkTags(both, {{"1", {kEight, kNine}}}, "the third track has its own tags");
    check(nothingLeftBehind(both), "exportExt.pdb has nothing left of the two");
}

void unreadCase()
{
    const Stick stick = freshStick("unread");
    ExportExtFile file(stick.ext());
    file.put(file.tagged(1).row + 12, 7);
    file.save();
    const std::string before = bytesOf(stick.ext());
    const SaveLoopResult result = save(stick, deleted(stick, {"3"}));
    check(result.error.isEmpty() && result.appliedIds.size() == 1, "the track is deleted");
    check(bytesOf(stick.ext()) == before, "exportExt.pdb is byte for byte as it was");
    check(saysTagsStayed(result) && result.notes.join(QString()).contains(QLatin1String("what you deleted")),
          "the save says so, once");

    // Both kinds, and another export of the file comes.
    const Stick other = freshStick("unread_other");
    const fs::path export3 =
        pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "mytags" / "export3" / "PIONEER" / "rekordbox" / "exportExt.pdb";
    auto changes = deleted(other, {"3"});
    changes.push_back(std::make_shared<AnotherExportComes>(other, planOf(other, "1", {"2"}), export3));
    const SaveLoopResult found = save(other, changes);
    check(found.error.isEmpty() && found.appliedIds.size() == 2, "both changes are in");
    check(bytesOf(other.ext()) == bytesOf(export3), "exportExt.pdb is byte for byte the other export's");
    const QString notes = found.notes.join(QString());
    check(notes.contains(QLatin1String("what you deleted")) && notes.contains(QLatin1String("the ones that were kept")),
          "the save says it of the deleted track and of the removed copy");
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const std::string which = argc >= 2 ? argv[1] : "";
    const fs::path scratch = testing::scratchRoot() / ("moved_tag_links_home_" + which);
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);
    const std::map<std::string, void (*)()> cases = {
        {"bytes", bytesCase},       {"chain", chainCase},         {"strict", strictCase},
        {"only", onlyCase},         {"both", bothCase},           {"two", twoCase},
        {"untagged", untaggedCase}, {"damaged", damagedCase},     {"undo", undoCase},
        {"cancelled", cancelledCase}, {"failed", failedCase},     {"repair", repairCase},
        {"commit", commitCase},     {"changed", changedCase},
        {"removed", removedCase},   {"order", orderCase},         {"delete", deleteCase},
        {"several", severalCase},   {"kept", keptCase},           {"firstgone", firstGoneCase}, {"back", backCase},
        {"mixed", mixedCase},       {"unread", unreadCase},
    };
    const auto found = cases.find(which);
    if (found == cases.end()) {
        std::cerr << "usage: moved_tag_links_test <case>, see the top of the source\n";
        return 2;
    }
    found->second();
    return failures ? 1 : 0;
}
