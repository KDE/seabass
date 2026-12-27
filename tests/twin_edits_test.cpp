// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #479: what Browse's edits do with a library row that may mean either of
// two files whose names differ only in capitals or accents. Two files are
// made whose names differ in how an accent is stored, and a row spelled a
// third way, in capitals: no edit writes that row, the ones that need it
// are refused or left alone whole, and say why. One file whose row is
// spelled in capitals is edited as ever. On copies of
// tests/fixtures/anonymized_library, through the real save loop.

#include "twin_files_fixture.hpp"

#include <QCoreApplication>
#include <QString>
#include <QSignalSpy>
#include <QStringList>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "gui/edit/changes/analysis_ledger_record.hpp"
#include "gui/edit/changes/cue_pad_change.hpp"
#include "gui/edit/changes/engine_membership_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/changes/reanalyse_track_change.hpp"
#include "gui/edit/changes/restore_analysis_change.hpp"
#include "gui/edit/changes/restore_backed_up_analysis_change.hpp"
#include "gui/edit/changes/track_field_edit_change.hpp"
#include "gui/edit/changes/track_rows.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/track_edit_controller.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "infrastructure/local/analysis_backup.hpp"
#include "infrastructure/local/engine_update_stick_facts.hpp"
#include "infrastructure/local/kept_rekordbox_analysis_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "engine_change_fixture.hpp"
#include "rekordbox_baseline_fixture.hpp"
#include "nothing_else_running.hpp"
#include "progress_wait.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAILED: " << what << "\n";
    }
}

fs::path fixture;

// The row of the file under test is "Chosen", the other file's "Other",
// and the one in capitals, which may mean either, "Third".
struct Twins
{
    testing::EngineChangeStick at;
    std::string composed;    // from the stick's root
    std::string decomposed;
    std::string capitals;    // no file is spelled so
    fs::path aside;

    std::string file() const { return pathToUtf8(at.root / pathFromUtf8(composed)); }
    QString pioneer() const { return at.pioneerPath(); }
    QString engine() const { return at.enginePath(); }
    // Off the stick as far as its folders tell, and back.
    void hideSecond() const { fs::rename(at.root / pathFromUtf8(decomposed), aside); }
    void showSecond() const { fs::rename(aside, at.root / pathFromUtf8(decomposed)); }

    void plant(const std::string &library, const std::string &path, const std::string &title) const
    {
        if (library == "rekordbox") {
            testing::plantRekordboxRow(at, path, title);
        } else if (library == "onelibrary") {
            testing::plantOneLibraryRow(at, path, title);
        } else {
            testing::plantEngineRowFor(at, path, title);
        }
    }
    // Engine's import counter level with export.pdb, as any earlier save
    // leaves it: else the save brings it up, and says so.
    void level() const
    {
        const auto state = infrastructure::engine::readRekordboxImportState(at.engineUtf8(), pathToUtf8(at.pioneer));
        std::string error;
        check(state.error.empty()
                  && infrastructure::engine::markRekordboxLibraryImported(at.engineUtf8(), state.librarySequence, &error),
              "the import counter is level: " + state.error + error);
    }
    // "Chosen" in every library, but for the row in capitals of `unsure`.
    void plantAllBut(const std::string &unsure) const
    {
        for (const char *library : {"rekordbox", "onelibrary", "engine"}) {
            const bool third = library == unsure;
            plant(library, third ? capitals : composed, third ? "Third" : "Chosen");
        }
        level();
    }
    // The second file goes, and only `library`'s row of the first is spelled
    // as the second. The other libraries list both.
    void loseSecond(const std::string &library)
    {
        hideSecond();
        capitals = decomposed;
        for (const char *other : {"rekordbox", "onelibrary", "engine"}) {
            if (other != library) {
                plant(other, decomposed, "Other");
            }
        }
    }
};

// Nothing on a disk that takes the two names for one.
std::optional<Twins> twinsOn(const std::string &name)
{
    Twins twins;
    twins.at = testing::makeEngineChangeStick(fixture, "twin_edits_" + name);
    const auto files = testing::makeTwinFiles(twins.at.root, "third");
    if (!files) {
        return std::nullopt;
    }
    twins.composed = files->composed;
    twins.decomposed = files->decomposed;
    twins.capitals = "Contents/Twins/THIRD\xC3\xA9.mp3";
    twins.aside = twins.at.root / "aside.mp3";
    return twins;
}

// "<library> <title>" to rating and comment, of the planted rows.
std::map<std::string, std::string> fieldsOf(const Twins &twins)
{
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(twins.at.root));
    const StickCatalogRead read = readAllStickCatalogTracks(pathToUtf8(twins.at.pioneer), application::CancellationToken::none());
    check(read.failed.empty(), "every library reads");
    std::map<std::string, std::string> out;
    for (const auto &[library, tracks] : {std::pair{"rekordbox", &read.catalogs.rekordbox},
                                          {"onelibrary", &read.catalogs.oneLibrary},
                                          {"engine", &read.catalogs.engine}}) {
        for (const domain::Track &row : tracks->value()) {
            if (row.title == "Chosen" || row.title == "Other" || row.title == "Third") {
                out[std::string(library) + " " + row.title] = std::to_string(row.rating.value_or(0)) + " " + row.comment;
            }
        }
    }
    return out;
}

std::shared_ptr<PendingChange> fieldEdit(const Twins &twins, TrackField field, const TrackRows &rows)
{
    return std::make_shared<TrackFieldEditChange>(twins.pioneer(), twins.engine(), twins.file(), "Chosen",
                                                  field == TrackField::Rating ? TrackFieldValue{field, 4, {}}
                                                                              : TrackFieldValue{field, std::nullopt, "said"},
                                                  rows);
}

SaveLoopResult save(const Twins &twins, const std::vector<std::shared_ptr<PendingChange>> &changes)
{
    return testing::saveChanges(changes, twins.pioneer(), twins.engine());
}

// What every such text says: which library, why, and what to do.
void saysWhy(const QString &text, const QString &library, const std::string &what)
{
    for (const QString &words : {library, QStringLiteral("cannot tell"), QStringLiteral("almost the same name"),
                                 QStringLiteral("rename or remove one of them")}) {
        check(text.contains(words), what + ": says \"" + words.toStdString() + "\": " + text.toStdString());
    }
    check(!text.contains(QStringLiteral("--")) && !text.contains(QChar(0x2014)) && !text.contains(QStringLiteral("..")),
          what + ": reads well: " + text.toStdString());
}

void leftAlone(const SaveLoopResult &result, const std::shared_ptr<PendingChange> &change, const QString &library,
               const std::string &what)
{
    check(result.error.isEmpty() && result.leftAloneIds == QStringList{change->id()}, what + ": left alone: " + result.error.toStdString());
    saysWhy(result.notes.join(QLatin1Char(' ')), library, what);
}

bool landed(const SaveLoopResult &result)
{
    return !result.appliedIds.isEmpty() && result.skippedIds.isEmpty();
}

const std::vector<std::pair<std::string, QString>> Libraries{{"rekordbox", QStringLiteral("rekordbox")},
                                                             {"onelibrary", QStringLiteral("OneLibrary")},
                                                             {"engine", QStringLiteral("Engine DJ")}};

// --- rating, comment and pads ----------------------------------------------

// One library has only the row in capitals. With both files there the edit
// is refused when it is staged. With the second one put there after that,
// it is left alone at Save, in every library.
void fieldsNotTold()
{
    for (const auto &[library, spoken] : Libraries) {
        const auto twins = twinsOn("fields_" + library);
        if (!twins) {
            return;
        }
        twins->plantAllBut(library);
        const TrackRows refused = findTrackRows(twins->pioneer(), twins->engine(), twins->file());
        saysWhy(QString::fromStdString(refused.refusal()) + QLatin1Char('.'), spoken, library + ": a rating or comment, staged");
        const PadEdit pad{PadEdit::Kind::Set, 1, 1000.0, std::string(), std::string()};
        saysWhy(padEditRefusal(pad, {}, refused), spoken, library + ": a pad, staged");

        twins->hideSecond();
        const TrackRows one = findTrackRows(twins->pioneer(), twins->engine(), twins->file());
        check(one.refusal().empty(), library + ": one file, its row in capitals: editable: " + one.refusal());
        twins->showSecond();
        const auto before = fieldsOf(*twins);
        for (const auto &change : {fieldEdit(*twins, TrackField::Rating, one), fieldEdit(*twins, TrackField::Comment, one),
                                   std::shared_ptr<PendingChange>(std::make_shared<CuePadChange>(
                                       twins->pioneer(), twins->engine(), twins->file(), "Chosen", pad, one, PadHeld{}))}) {
            leftAlone(save(*twins, {change}), change, spoken, library + ": " + change->description().toStdString());
        }
        check(fieldsOf(*twins) == before, library + ": no library changed");
    }
}

// Every library has the file's own row, and each one a row in capitals as
// well: the first is written, the second is not, and the summary says so.
void fieldsBeside()
{
    const auto twins = twinsOn("fields_beside");
    if (!twins) {
        return;
    }
    for (const auto &[library, spoken] : Libraries) {
        twins->plant(library, twins->composed, "Chosen");
        twins->plant(library, twins->capitals, "Third");
    }
    twins->level();
    auto expected = fieldsOf(*twins);
    const SaveLoopResult result = save(*twins, {fieldEdit(*twins, TrackField::Rating,
                                                          findTrackRows(twins->pioneer(), twins->engine(), twins->file()))});
    check(result.error.isEmpty() && landed(result), "beside: written: " + result.error.toStdString());
    for (const auto &[library, spoken] : Libraries) {
        expected[library + " Chosen"].replace(0, 1, "4");
        check(result.notes.join(QLatin1Char(' ')).contains(spoken), "beside: the summary names " + library + ": "
                                                                        + result.notes.join(QLatin1Char(' ')).toStdString());
    }
    check(result.notes.size() == 1, "beside: said once");
    check(fieldsOf(*twins) == expected, "beside: the file's own rows, and no other");
}

// Both files listed by their exact names: each edit reaches its own.
void fieldsOfTwo()
{
    const auto twins = twinsOn("fields_two");
    if (!twins) {
        return;
    }
    for (const auto &[library, spoken] : Libraries) {
        twins->plant(library, twins->decomposed, "Other");
        twins->plant(library, twins->composed, "Chosen");
    }
    twins->level();
    auto expected = fieldsOf(*twins);
    const SaveLoopResult result = save(*twins, {fieldEdit(*twins, TrackField::Rating,
                                                          findTrackRows(twins->pioneer(), twins->engine(), twins->file()))});
    check(result.error.isEmpty() && landed(result) && result.notes.isEmpty(),
          "two files: written: " + result.error.toStdString() + result.notes.join(QLatin1Char(' ')).toStdString());
    for (const auto &[library, spoken] : Libraries) {
        expected[library + " Chosen"].replace(0, 1, "4");
    }
    check(fieldsOf(*twins) == expected, "two files: the rows of the one, and no other");
}

// One file, whose row in one library is in capitals: as on any stick that
// takes both for one name.
void fieldsPlain()
{
    for (const auto &[library, spoken] : Libraries) {
        const auto twins = twinsOn("fields_plain_" + library);
        if (!twins) {
            return;
        }
        twins->hideSecond();
        twins->plantAllBut(library);
        const SaveLoopResult result = save(*twins, {fieldEdit(*twins, TrackField::Rating,
                                                              findTrackRows(twins->pioneer(), twins->engine(), twins->file()))});
        check(result.error.isEmpty() && landed(result) && result.notes.isEmpty(),
              library + " in capitals, one file: written: " + result.error.toStdString()
                  + result.notes.join(QLatin1Char(' ')).toStdString());
        const auto fields = fieldsOf(*twins);
        check(fields.size() == 3, library + " in capitals: three rows");
        for (const auto &[row, held] : fields) {
            check(held.starts_with("4"), library + " in capitals: " + row + " is " + held);
        }
    }
}

// Both files edited in Browse before one Save: two changes, each marked on
// its own track, and taking the one back leaves the other.
void twoStagedAtOnce()
{
    const auto twins = twinsOn("two_staged");
    if (!twins) {
        return;
    }
    for (const auto &[library, spoken] : Libraries) {
        twins->plant(library, twins->decomposed, "Other");
        twins->plant(library, twins->composed, "Chosen");
    }
    twins->level();
    const QString chosen = QString::fromStdString(twins->file());
    const QString other = QString::fromStdString(pathToUtf8(twins->at.root / pathFromUtf8(twins->decomposed)));
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(twins->pioneer()));
    check(session != nullptr, "two staged: a session");
    if (!session) {
        return;
    }
    TrackEditController page;
    page.lookUpTrack(twins->pioneer(), twins->engine(), chosen);
    check(seabass::tests::waitFor(&page, &TrackEditController::commentLimitChanged,
                                  [&] { return page.commentLimit().value(QStringLiteral("known")).toBool(); }),
          "two staged: the stick is read");
    const auto rate = [&](const QString &file, int stars) {
        return page.setRating(twins->pioneer(), twins->engine(), file, QStringLiteral("T"), -1, stars);
    };
    check(rate(chosen, 4) && !page.hasStagedRating(other), "two staged: the one is marked, not the other: "
              + page.errorMessage().toStdString());
    check(rate(other, 2) && session->pendingCount() == 2, "two staged: two changes, not one in the other's place: "
              + std::to_string(session->pendingCount()));
    check(page.stagedRating(chosen) == 4 && page.stagedRating(other) == 2, "two staged: each has its own stars");
    page.unstageRating(other);
    check(session->pendingCount() == 1 && page.stagedRating(chosen) == 4 && !page.hasStagedRating(other),
          "two staged: taking the one back leaves the other");
    check(rate(other, 2), "two staged: and again");

    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    session->save();
    check(seabass::tests::waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }),
          "two staged: saved");
    const auto fields = fieldsOf(*twins);
    for (const auto &[library, spoken] : Libraries) {
        check(fields.at(library + " Chosen").starts_with("4") && fields.at(library + " Other").starts_with("2"),
              "two staged: both on the stick in " + library + ": " + fields.at(library + " Chosen") + ", "
                  + fields.at(library + " Other"));
    }
}

// One track, which rekordbox's libraries and Engine spell in two ways,
// edited in both views before one Save: one change, marked in both, and the
// last choice is the one written.
void stagedInTwoSpellings(const Twins &twins, const std::string &second, const std::string &what)
{
    twins.plant("rekordbox", twins.composed, "Chosen");
    twins.plant("onelibrary", twins.composed, "Chosen");
    twins.plant("engine", second, "Chosen");
    twins.level();
    const QString chosen = QString::fromStdString(twins.file());
    const QString other = QString::fromStdString(pathToUtf8(twins.at.root / pathFromUtf8(second)));
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(twins.pioneer()));
    check(session != nullptr, what + ": a session");
    if (!session) {
        return;
    }
    TrackEditController page;
    page.lookUpTrack(twins.pioneer(), twins.engine(), chosen);
    check(seabass::tests::waitFor(&page, &TrackEditController::commentLimitChanged,
                                  [&] { return page.commentLimit().value(QStringLiteral("known")).toBool(); }),
          what + ": the stick is read");
    const auto rate = [&](const QString &file, int stars) {
        check(page.setRating(twins.pioneer(), twins.engine(), file, QStringLiteral("T"), -1, stars),
              what + ": rated: " + page.errorMessage().toStdString());
        check(session->pendingCount() == 1 && page.stagedRating(chosen) == stars && page.stagedRating(other) == stars,
              what + ": " + std::to_string(stars) + " stars, one change, marked in both spellings: "
                  + std::to_string(session->pendingCount()) + " changes, " + std::to_string(page.stagedRating(chosen)) + " and "
                  + std::to_string(page.stagedRating(other)));
    };
    rate(chosen, 4);
    rate(other, 2);
    page.unstageRating(chosen);
    check(session->pendingCount() == 0 && !page.hasStagedRating(other), what + ": taken back in the other spelling");
    rate(chosen, 4);
    rate(other, 2);
    rate(chosen, 5);

    // The pads and the analyses are found the same way.
    const std::string root = pathToUtf8(twins.at.root);
    const std::string one = "/" + twins.composed;
    const std::string two = "/" + second;
    check(padEditStagedOn({CuePadChange::idFor(3, other.toStdString())}, 3, chosen.toStdString())
              && !padEditStagedOn({CuePadChange::idFor(4, other.toStdString())}, 3, chosen.toStdString()),
          what + ": a pad staged in the other spelling is the track's");
    const QString waiting = ReanalyseTrackChange::idFor(two);
    check(analysisStagedAs({waiting}, ReanalyseTrackChange::idFor(one), one, root) == waiting
              && analysisStagedAs({waiting}, RestoreAnalysisChange::idFor(one), one, root).isEmpty(),
          what + ": an analysis waiting in the other spelling is the track's");

    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    session->save();
    check(seabass::tests::waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }),
          what + ": saved");
    const auto fields = fieldsOf(twins);
    for (const auto &[library, spoken] : Libraries) {
        check(fields.at(library + " Chosen").starts_with("5"),
              what + ": the last choice is on the stick in " + library + ": " + fields.at(library + " Chosen"));
    }
}

// As a Mac, FAT or exFAT has it: both spellings open the one file, which its
// folder lists once. Two links to one file here, and the listing cut to one.
void oneStagedInTwoSpellings()
{
    const auto twins = twinsOn("one_two_spellings");
    if (!twins) {
        return;
    }
    fs::remove(twins->at.root / pathFromUtf8(twins->decomposed));
    const fs::path link = twins->at.root / pathFromUtf8(twins->capitals);
    fs::create_hard_link(pathFromUtf8(twins->file()), link);
    infrastructure::paths::setFolderListingRuleForTesting([&](const fs::path &, std::set<std::string> &names) {
        names.erase(pathToUtf8(link.filename()));
    });
    stagedInTwoSpellings(*twins, twins->capitals, "one file");
    infrastructure::paths::setFolderListingRuleForTesting({});
}

void missingStagedInTwoSpellings()
{
    const auto twins = twinsOn("missing_two_spellings");
    if (!twins) {
        return;
    }
    fs::remove(pathFromUtf8(twins->file()));
    fs::remove(twins->at.root / pathFromUtf8(twins->decomposed));
    stagedInTwoSpellings(*twins, twins->decomposed, "file missing");
}

// The ids of an analysis: its own for each of the two files.
void analysisIds()
{
    const auto twins = twinsOn("ids");
    if (!twins) {
        return;
    }
    const std::string root = pathToUtf8(twins->at.root);
    const std::string one = "/" + twins->composed;
    const std::string two = "/" + twins->decomposed;
    const QString idOne = ReanalyseTrackChange::idFor(one);
    const QString idTwo = ReanalyseTrackChange::idFor(two);
    check(idOne != idTwo && RestoreAnalysisChange::idFor(one) != RestoreAnalysisChange::idFor(two)
              && RestoreBackedUpAnalysisChange::idFor(one) != RestoreBackedUpAnalysisChange::idFor(two)
              && ReanalyseTrackChange::unitKeyFor(one) != ReanalyseTrackChange::unitKeyFor(two)
              && CuePadChange::idFor(1, one) != CuePadChange::idFor(1, two),
          "ids: two files, two changes");
    check(analysisStagedAs({idOne}, idOne, one, root) == idOne, "ids: a waiting change is found");
    check(analysisStagedAs({idOne}, idTwo, two, root).isEmpty(), "ids: the other file's is not this one's");
}

// --- playlists -------------------------------------------------------------

const std::string Filler = "Contents/Twins/filler\xC3\xA9.mp3";

// The rows of `paths`, in that order, in the new top-level playlist `name`
// of every library. By their exact spelling, which the libraries have.
void list(const Twins &twins, const std::string &name, const std::vector<std::map<std::string, std::string>> &paths)
{
    const std::string pioneer = pathToUtf8(twins.at.pioneer);
    {
        infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(twins.at.pioneer / "rekordbox" / "export.pdb"));
        const std::uint32_t id = rows.createPlaylist(0, name, false);
        std::vector<std::uint32_t> ids;
        for (const auto &path : paths) {
            ids.push_back(rows.trackIdsForFile(pioneer, pathToUtf8(twins.at.root / pathFromUtf8(path.at("rekordbox")))).at(0));
        }
        rows.appendPlaylistEntries(id, ids);
        check(rows.commit(), "export.pdb is written");
    }
    infrastructure::onelibrary::OneLibraryCueWriter writer(pioneer);
    const std::int64_t id = writer.createPlaylist("", name, false);
    auto db = djinterop::engine::load_database(twins.at.engineUtf8());
    auto playlist = db.create_root_playlist(name);
    for (const auto &path : paths) {
        check(writer.addToPlaylistById(id, pathToUtf8(twins.at.root / pathFromUtf8(path.at("onelibrary")))), "in OneLibrary's list");
        playlist.add_track_back(*db.track_by_id(
            testing::sqlScalar(twins.at.db, "SELECT id FROM Track WHERE path = '../" + path.at("engine") + "'")));
    }
}

// The rows of the playlist `name`, by library.
std::map<std::string, std::vector<std::int64_t>> listed(const Twins &twins, const std::string &name)
{
    std::map<std::string, std::vector<std::int64_t>> out;
    const infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(twins.at.pioneer / "rekordbox" / "export.pdb"));
    for (const auto &node : rows.playlistTree()) {
        if (node.name == name) {
            const auto ids = rows.playlistTrackIds(node.id);
            out["rekordbox"].assign(ids.begin(), ids.end());
        }
    }
    infrastructure::onelibrary::OneLibraryCueWriter writer(pathToUtf8(twins.at.pioneer));
    for (const auto &[id, sequence] : writer.playlistContent(name)) {
        out["onelibrary"].push_back(id);
    }
    out["engine"] = testing::rootPlaylistTracks(twins.at.db, name);
    return out;
}

const QStringList All{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")};

// The four edits of a playlist's tracks: an add to "Empty", and a take
// out, a move and a move of several in "List".
std::vector<std::shared_ptr<PendingChange>> playlistEdits(const Twins &twins)
{
    const QString title = QStringLiteral("Chosen");
    return {std::make_shared<AddToPlaylistChange>(twins.pioneer(), twins.engine(), "Empty", twins.file(), title, All),
            std::make_shared<MoveInPlaylistChange>(twins.pioneer(), twins.engine(), "List", twins.file(), title, 0, All),
            std::make_shared<PlaceInPlaylistChange>(twins.pioneer(), twins.engine(), "List",
                                                    std::vector<std::string>{twins.file()}, 0, All),
            std::make_shared<RemoveFromPlaylistChange>(twins.pioneer(), twins.engine(), "List", twins.file(), title, All)};
}

// "List" with a filler and then the file's row, in every library; "Empty"
// with nothing. The row of `unsure` is the one in capitals.
void plantLists(const Twins &twins, const std::string &unsure)
{
    std::ofstream(twins.at.root / pathFromUtf8(Filler), std::ios::binary) << "filler";
    twins.plantAllBut(unsure);
    std::map<std::string, std::string> filler;
    std::map<std::string, std::string> chosen;
    for (const auto &[library, spoken] : Libraries) {
        twins.plant(library, Filler, "Filler");
        filler[library] = Filler;
        chosen[library] = library == unsure ? twins.capitals : twins.composed;
    }
    list(twins, "List", {filler, chosen});
    list(twins, "Empty", {});
    twins.level();
}

void playlistsNotTold()
{
    for (const auto &[library, spoken] : Libraries) {
        const auto twins = twinsOn("lists_" + library);
        if (!twins) {
            return;
        }
        twins->hideSecond();
        plantLists(*twins, library);
        twins->showSecond();
        const PlaylistWhereabouts where = playlistWhereabouts(twins->pioneer(), twins->engine(), "Empty", twins->file());
        check(where.fileNotTold == QStringList{QString::fromStdString(library)} && where.withFile.size() == 2,
              library + ": Browse is told, before an add is staged: " + where.fileNotTold.join(QLatin1Char(' ')).toStdString());
        const auto before = std::pair(listed(*twins, "List"), listed(*twins, "Empty"));
        for (const auto &change : playlistEdits(*twins)) {
            const std::string what = library + ": " + change->description().toStdString();
            leftAlone(save(*twins, {change}), change, spoken, what);
            check(std::pair(listed(*twins, "List"), listed(*twins, "Empty")) == before, what + ": no list changed");
        }
    }
}

// Two tracks, the other of which has lost its file. One library lists only
// that one, and alone could be taken to mean the file that is there; the
// others show it is another track. No edit writes its row.
void playlistsOfTheOtherAlone()
{
    for (const auto &[library, spoken] : Libraries) {
        auto twins = twinsOn("lists_other_" + library);
        if (!twins) {
            return;
        }
        twins->loseSecond(library);
        plantLists(*twins, library);
        const PlaylistWhereabouts where = playlistWhereabouts(twins->pioneer(), twins->engine(), "Empty", twins->file());
        check(where.fileNotTold == QStringList{QString::fromStdString(library)} && where.withFile.size() == 2,
              library + ", the other alone: Browse is told: " + where.fileNotTold.join(QLatin1Char(' ')).toStdString());
        const auto before = std::pair(listed(*twins, "List"), listed(*twins, "Empty"));
        for (const auto &change : playlistEdits(*twins)) {
            const std::string what = library + ", the other alone: " + change->description().toStdString();
            leftAlone(save(*twins, {change}), change, spoken, what);
            check(std::pair(listed(*twins, "List"), listed(*twins, "Empty")) == before, what + ": no list changed");
        }
    }
}

// The same, where Engine alone lists both tracks and the edit leaves Engine
// out. Whether Engine reads or not, OneLibrary's row is not taken for the
// file's; rekordbox, which has the file's own row, is edited as ever.
void playlistsLibraryNotRead()
{
    auto twins = twinsOn("lists_not_read");
    if (!twins) {
        return;
    }
    twins->hideSecond();
    twins->capitals = twins->decomposed;
    twins->plant("engine", twins->decomposed, "Other");
    plantLists(*twins, "onelibrary");
    const auto add = [&](const QStringList &libraries) {
        return std::make_shared<AddToPlaylistChange>(twins->pioneer(), twins->engine(), "Empty", twins->file(),
                                                     QStringLiteral("Chosen"), libraries);
    };
    const QStringList withoutEngine{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")};
    for (const bool reads : {true, false}) {
        const std::string what = reads ? "Engine left out: " : "Engine not read: ";
        if (!reads) {
            std::ofstream(twins->at.db, std::ios::binary | std::ios::trunc) << std::string(8192, 'x');
        }
        const PlaylistWhereabouts where = playlistWhereabouts(twins->pioneer(), twins->engine(), "Empty", twins->file());
        check(where.fileNotTold == QStringList{QStringLiteral("onelibrary")}
                  && where.withFile.contains(QStringLiteral("rekordbox")),
              what + "Browse is told: " + where.fileNotTold.join(QLatin1Char(' ')).toStdString());
        const auto change = add(withoutEngine);
        leftAlone(save(*twins, {change}), change, QStringLiteral("OneLibrary"), what + "add");
    }
    const SaveLoopResult result = save(*twins, {add({QStringLiteral("rekordbox")})});
    check(result.error.isEmpty() && landed(result), "Engine not read: rekordbox's own row is added: " + result.error.toStdString()
                                                        + result.notes.join(QLatin1Char(' ')).toStdString());
}

// The same edits where the second file is not there, a row in capitals or
// not: made in every library.
void playlistsPlain()
{
    for (const auto &[library, spoken] : Libraries) {
        const auto twins = twinsOn("lists_plain_" + library);
        if (!twins) {
            return;
        }
        twins->hideSecond();
        plantLists(*twins, library);
        const auto before = listed(*twins, "List");
        const auto changes = playlistEdits(*twins);
        for (const std::size_t i : {0, 1, 3}) {  // the third would find it moved already
            const SaveLoopResult result = save(*twins, {changes[i]});
            check(result.error.isEmpty() && landed(result) && result.notes.isEmpty(),
                  library + " in capitals: " + changes[i]->description().toStdString() + ": " + result.error.toStdString()
                      + result.notes.join(QLatin1Char(' ')).toStdString());
            const auto list = listed(*twins, i == 0 ? "Empty" : "List");
            for (const auto &[in, spokenIn] : Libraries) {
                const std::vector<std::int64_t> was = before.at(in);
                const std::vector<std::int64_t> expected = i == 0   ? std::vector<std::int64_t>{was.at(1)}
                                                           : i == 1 ? std::vector<std::int64_t>{was.at(1), was.at(0)}
                                                                    : std::vector<std::int64_t>{was.at(0)};
                check(list.contains(in) && list.at(in) == expected,
                      library + " in capitals: " + changes[i]->description().toStdString() + ": in " + in);
            }
        }
    }
}

// A list holding the row in capitals and the file's own: a take out takes
// the file's own, and the summary names the other.
void playlistsBeside()
{
    const auto twins = twinsOn("lists_beside");
    if (!twins) {
        return;
    }
    twins->hideSecond();
    plantLists(*twins, {});
    std::map<std::string, std::string> third;
    std::map<std::string, std::string> chosen;
    for (const auto &[library, spoken] : Libraries) {
        twins->plant(library, twins->capitals, "Third");
        third[library] = twins->capitals;
        chosen[library] = twins->composed;
    }
    list(*twins, "Both", {third, chosen});
    twins->level();
    twins->showSecond();
    const auto before = listed(*twins, "Both");
    const SaveLoopResult result = save(*twins, {std::make_shared<RemoveFromPlaylistChange>(
                                                   twins->pioneer(), twins->engine(), "Both", twins->file(),
                                                   QStringLiteral("Chosen"), All)});
    check(result.error.isEmpty() && landed(result) && result.notes.size() == 1, "beside, taken out: " + result.error.toStdString()
              + result.notes.join(QLatin1Char('|')).toStdString());
    const auto after = listed(*twins, "Both");
    for (const auto &[library, spoken] : Libraries) {
        check(after.contains(library) && after.at(library) == std::vector<std::int64_t>{before.at(library).at(0)},
              "beside: the row in capitals stays in " + library);
    }
}

// Two tracks of a list, by their own names, of which the other has lost its
// file: a take out or a move of the one leaves the other where it is.
void playlistsOfOneMissing()
{
    const auto twins = twinsOn("lists_missing");
    if (!twins) {
        return;
    }
    twins->hideSecond();
    plantLists(*twins, {});
    std::map<std::string, std::string> other;
    std::map<std::string, std::string> chosen;
    for (const auto &[library, spoken] : Libraries) {
        twins->plant(library, twins->decomposed, "Other");
        other[library] = twins->decomposed;
        chosen[library] = twins->composed;
    }
    list(*twins, "Both", {other, chosen});
    twins->level();
    const auto before = listed(*twins, "Both");
    const SaveLoopResult result = save(*twins, {std::make_shared<RemoveFromPlaylistChange>(
                                                   twins->pioneer(), twins->engine(), "Both", twins->file(),
                                                   QStringLiteral("Chosen"), All)});
    check(result.error.isEmpty() && landed(result), "one missing, taken out: " + result.error.toStdString()
              + result.notes.join(QLatin1Char('|')).toStdString());
    const auto after = listed(*twins, "Both");
    for (const auto &[library, spoken] : Libraries) {
        check(before.at(library).size() == 2 && after.contains(library)
                  && after.at(library) == std::vector<std::int64_t>{before.at(library).at(0)},
              "one missing: the other track stays in " + library);
    }
}

// --- Sync after rekordbox Export: Engine's playlist entries (#488) ---------

// Sync puts the file's track into Engine's "Empty", whose only row of almost
// that name the stick does not tell to be the file's: the track is left out
// of it, with the reason, and nothing else is written.
void syncAddNotTold(const Twins &twins, const std::string &what)
{
    const auto change = std::make_shared<EngineMembershipChange>(
        twins.engine(), "Empty", std::vector<EngineMembershipChange::Add>{{twins.file(), std::nullopt, "Chosen"}},
        std::vector<EngineMembershipChange::Remove>{}, 1);
    const auto before = listed(twins, "Empty");
    leftAlone(save(twins, {change}), change, QStringLiteral("Engine DJ"), what);
    check(listed(twins, "Empty") == before, what + ": Engine's playlist stays as it was");
}

// The other track lost its file; rekordbox and OneLibrary list both, Engine
// only the other one.
void syncOfTheOtherAlone()
{
    auto twins = twinsOn("sync_other");
    if (!twins) {
        return;
    }
    twins->loseSecond("engine");
    plantLists(*twins, "engine");
    syncAddNotTold(*twins, "sync, Engine has only the other track's row");
}

// Both files are there, and Engine lists only the other one. A Mac lists
// "é" decomposed however it is stored and opens both as one file (played by
// one file under both names, the composed one off the listing, as in
// keyed_row_lookup_test case 14): which file the row means cannot be told.
void syncAsAMac()
{
    auto twins = twinsOn("sync_mac");
    if (!twins) {
        return;
    }
    const fs::path ours = pathFromUtf8(twins->file());
    const fs::path theirs = twins->at.root / pathFromUtf8(twins->decomposed);
    fs::remove(theirs);
    std::error_code ec;
    fs::create_hard_link(ours, theirs, ec);
    if (ec) {
        std::cout << "SKIPPED the Mac's two names on a disk without hard links" << std::endl;
        return;
    }
    twins->plant("rekordbox", twins->composed, "Chosen");
    twins->plant("onelibrary", twins->composed, "Chosen");
    twins->plant("engine", twins->decomposed, "Other");
    list(*twins, "Empty", {});
    twins->level();
    const std::string listedName = pathToUtf8(ours.filename());
    infrastructure::paths::setFolderListingRuleForTesting([&](const fs::path &folder, std::set<std::string> &names) {
        if (folder == ours.parent_path()) {
            names.erase(listedName);
        }
    });
    syncAddNotTold(*twins, "sync, as a Mac");
    infrastructure::paths::setFolderListingRuleForTesting({});
}

// The change as the page stages it, telling what the record is told after
// the commit: the items left alone (#488 S1).
class TellsLeftAlone final : public PendingChange
{
public:
    explicit TellsLeftAlone(std::shared_ptr<PendingChange> inner) : m_inner(std::move(inner)) {}
    QString id() const override { return m_inner->id(); }
    QString description() const override { return m_inner->description(); }
    QString subject() const override { return m_inner->subject(); }
    QString unit() const override { return m_inner->unit(); }
    QString verb() const override { return m_inner->verb(); }
    QStringList formatsTouched() const override { return m_inner->formatsTouched(); }
    QStringList targetPaths() const override { return m_inner->targetPaths(); }
    QString owner() const override { return m_inner->owner(); }
    bool notesWhyLeftAlone() const override { return m_inner->notesWhyLeftAlone(); }
    std::vector<std::string> itemKeysLeftAlone() const override { return m_inner->itemKeysLeftAlone(); }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override { return m_inner->filesToBackup(ctx); }
    void beforeSave(SaveContext &ctx) override
    {
        m_inner->beforeSave(ctx);
        ctx.onAfterCommit([this](const SaveContext::AfterCommit &after) { told = after.itemKeysLeftAlone; });
    }
    ChangeOutcome apply(SaveContext &ctx) override { return m_inner->apply(ctx); }

    std::set<std::string> told;

private:
    std::shared_ptr<PendingChange> m_inner;
};

// Two adds into "Empty": the filler goes in, the track whose only Engine row
// may be the other's is left out. The change landed, and the record is told
// that one item as not done, so it is offered again (#488 S1).
void syncPartly()
{
    auto twins = twinsOn("sync_partly");
    if (!twins) {
        return;
    }
    twins->loseSecond("engine");
    plantLists(*twins, "engine");
    EngineMembershipChange::Add filler{pathToUtf8(twins->at.root / pathFromUtf8(Filler)), std::nullopt, "Filler"};
    filler.itemKey = "member:9:filler";
    EngineMembershipChange::Add chosen{twins->file(), std::nullopt, "Chosen"};
    chosen.itemKey = "member:9:chosen";
    const auto inner = std::make_shared<EngineMembershipChange>(twins->engine(), "Empty",
                                                                std::vector<EngineMembershipChange::Add>{filler, chosen},
                                                                std::vector<EngineMembershipChange::Remove>{}, 1);
    const auto change = std::make_shared<TellsLeftAlone>(inner);
    const SaveLoopResult result = save(*twins, {change});
    check(result.error.isEmpty() && landed(result) && result.leftAloneIds.isEmpty(),
          "sync, one of two left out: the change lands: " + result.error.toStdString());
    saysWhy(result.notes.join(QLatin1Char(' ')), QStringLiteral("Engine DJ"), "sync, one of two left out");
    const auto fillerRow = testing::sqlScalar(twins->at.db, "SELECT id FROM Track WHERE path = '../" + Filler + "'");
    check(listed(*twins, "Empty").at("engine") == std::vector<std::int64_t>{fillerRow},
          "sync, one of two left out: only the filler is in Engine's playlist");
    check(change->told == std::set<std::string>{"member:9:chosen"},
          "sync, one of two left out: the record is told it is not done");
}

// rekordbox took the track out of "List", Engine's "List" holds the only row
// of almost its name, which may be the other track's: it stays, and the
// summary says so; never "nothing to take out" (#488 S3).
void syncRemoveNotTold()
{
    auto twins = twinsOn("sync_remove");
    if (!twins) {
        return;
    }
    twins->loseSecond("engine");
    plantLists(*twins, "engine");
    const auto row = testing::sqlScalar(twins->at.db, "SELECT id FROM Track WHERE path = '../" + twins->capitals + "'");
    EngineMembershipChange::Remove remove{std::to_string(row), twins->file(), "Chosen"};
    remove.itemKey = "member:9:chosen";
    const auto change = std::make_shared<EngineMembershipChange>(twins->engine(), "List",
                                                                 std::vector<EngineMembershipChange::Add>{},
                                                                 std::vector<EngineMembershipChange::Remove>{remove}, 1);
    const auto before = listed(*twins, "List");
    leftAlone(save(*twins, {change}), change, QStringLiteral("Engine DJ"), "sync, a remove not told");
    check(listed(*twins, "List") == before, "sync, a remove not told: Engine's playlist stays as it was");
}

// A move of the entry Engine's "List" holds by its only row of almost the
// track's name: a remove by Engine's own file, which finds the row, and an
// add by rekordbox's, which the stick cannot tell. The entry stays where it
// is; it is never taken out and left out (#488 S1).
void syncMoveNotTold()
{
    auto twins = twinsOn("sync_move");
    if (!twins) {
        return;
    }
    twins->loseSecond("engine");
    plantLists(*twins, "engine");
    const std::string engineFile = pathToUtf8(twins->at.root / pathFromUtf8(twins->capitals));
    const auto row = testing::sqlScalar(twins->at.db, "SELECT id FROM Track WHERE path = '../" + twins->capitals + "'");
    EngineMembershipChange::Remove remove{std::to_string(row), engineFile, "Chosen"};
    remove.itemKey = "member:9:chosen";
    EngineMembershipChange::Add add{engineFile, std::nullopt, "Chosen"};
    add.rekordboxFilePath = twins->file();
    add.itemKey = "member:9:chosen";
    const auto change = std::make_shared<EngineMembershipChange>(twins->engine(), "List",
                                                                 std::vector<EngineMembershipChange::Add>{add},
                                                                 std::vector<EngineMembershipChange::Remove>{remove}, 1);
    const auto before = listed(*twins, "List");
    const SaveLoopResult result = save(*twins, {change});
    check(result.error.isEmpty(), "sync, a move not told: no failure: " + result.error.toStdString());
    check(listed(*twins, "List") == before, "sync, a move not told: the entry is still in Engine's playlist");
    saysWhy(result.notes.join(QLatin1Char(' ')), QStringLiteral("Engine DJ"), "sync, a move not told");
    // Still in the playlist: not moved, never "not put into" (#488 N3).
    check(result.notes.join(QLatin1Char(' ')).contains(QStringLiteral("\"Chosen\" was not moved in"))
              && !result.notes.join(QLatin1Char(' ')).contains(QStringLiteral("was not put into")),
          "sync, a move not told: the summary says it was not moved");
}

// The record of the stick as rekordbox has it now, as a save makes it, but
// that `list` there lacks the track at `path`, and that it has no row of
// `unrecorded`: rekordbox listed only the one track then, so the two count
// as one track of one key, not as two the record told apart. Returns the
// key of that member, empty where it went wrong.
std::string plantRecordWithout(const Twins &twins, const std::string &list, const std::string &path,
                               const std::string &unrecorded)
{
    const std::string pioneer = pathToUtf8(twins.at.pioneer);
    application::EngineUpdateStickFacts facts = infrastructure::local::readEngineUpdateStickFacts(pioneer, twins.at.engineUtf8());
    std::vector<domain::Track> tracks = infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readTracks();
    application::foldEngineUpdateTracksChildren(tracks, facts);
    application::settleEngineUpdateTrackKeys(tracks, {}, facts);
    domain::RekordboxBaseline record = domain::baselineFrom(
        tracks, facts.rekordboxPlaylists, facts.currentSequence,
        [&](const std::string &file) { return baselineStickRelativePath(facts.stickRoot, file); },
        application::trackKeyFunction(facts.trackKeys));
    std::erase_if(record.tracks, [&](const domain::BaselineTrack &track) { return track.stickRelativePath == unrecorded; });
    std::string key;
    for (const auto &track : record.tracks) {
        if (track.stickRelativePath == path) {
            key = track.pathKey;
        }
    }
    bool cut = false;
    for (auto &playlist : record.playlists) {
        if (playlist.path == list) {
            cut = std::erase(playlist.members, key) == 1;
        }
    }
    check(!key.empty() && cut, "the record is planted without the member");
    std::string error;
    check(infrastructure::local::writeRekordboxBaseline(twins.at.root, record, [](const std::string &) {}, &error),
          "the record is written: " + error);
    return cut ? key : std::string();
}

// Whether the record's `list` holds `key`.
bool recordHolds(const Twins &twins, const std::string &list, const std::string &key)
{
    std::string error;
    const auto record = infrastructure::local::readRekordboxBaseline(twins.at.root, &error);
    check(record.has_value() && error.empty(), "the record reads: " + error);
    if (!record) {
        return false;
    }
    for (const auto &playlist : record->playlists) {
        if (playlist.path == list) {
            return std::find(playlist.members.begin(), playlist.members.end(), key) != playlist.members.end();
        }
    }
    return false;
}

// An ordinary save beside a pair the planner holds back: rekordbox's "List"
// holds the track whose file is there, Engine's its only row of almost that
// name. The save takes nothing of it into the record, which goes by what
// both libraries have, so the next sync still asks (#488 round 4, S2). Once
// where rekordbox lists both tracks and Engine's row is the other's, by its
// spelling; once where only OneLibrary lists the other, and Engine's row is
// spelled as that (notToldKeys). The pair counts as two tracks only once the
// ledger has asked the stick (settleEngineUpdateTwinRows). Skipped, as the
// cases above, on a disk that takes both forms of an accent for one name
// (APFS): there the gone track's spelling opens the other's file, so no
// track has lost its file and the pair is one track.
void syncLedgerHolds()
{
    for (const bool rekordboxListsBoth : {true, false}) {
        const std::string what = rekordboxListsBoth ? "the ledger, rekordbox lists both tracks"
                                                    : "the ledger, only OneLibrary lists the other track";
        auto twins = twinsOn(rekordboxListsBoth ? "ledger_both" : "ledger_onelibrary");
        if (!twins) {
            continue;  // makeTwinFiles said SKIPPED
        }
        twins->hideSecond();
        std::ofstream(twins->at.root / pathFromUtf8(Filler), std::ios::binary) << "filler";
        std::map<std::string, std::string> filler;
        std::map<std::string, std::string> chosen;
        for (const auto &[library, spoken] : Libraries) {
            twins->plant(library, Filler, "Filler");
            filler[library] = Filler;
            chosen[library] = library == "engine" ? twins->decomposed : twins->composed;
        }
        // The one with its file first.
        twins->plant("rekordbox", twins->composed, "Chosen");
        twins->plant("onelibrary", twins->composed, "Chosen");
        if (rekordboxListsBoth) {
            twins->plant("rekordbox", twins->decomposed, "Other");
        }
        twins->plant("onelibrary", twins->decomposed, "Other");
        twins->plant("engine", twins->decomposed, "Other");
        list(*twins, "List", {filler, chosen});
        twins->level();
        const std::string key = plantRecordWithout(*twins, "List", twins->composed, twins->decomposed);
        if (key.empty()) {
            continue;
        }
        const SaveLoopResult result = testing::saveChanges({std::shared_ptr<PendingChange>(testing::syncOntoEngine(twins->at))},
                                                           twins->pioneer(), twins->engine());
        check(result.error.isEmpty() && landed(result), what + ": the save lands: " + result.error.toStdString());
        check(!recordHolds(*twins, "List", key), what + ": the record does not take the member in");
    }
}

// --- Analyse again, and the two that put an analysis back ------------------

// The stick path of some track's .DAT in the fixture.
std::string someDat(const Twins &twins)
{
    for (const auto &entry : fs::recursive_directory_iterator(twins.at.pioneer / "USBANLZ")) {
        if (entry.path().filename() == "ANLZ0000.DAT") {
            return "/" + pathToGenericUtf8(fs::relative(entry.path(), twins.at.root));
        }
    }
    check(false, "the fixture has an analysis file");
    return "/PIONEER/USBANLZ/P000/00000000/ANLZ0000.DAT";
}

// One library has only the row in capitals, or, with `missing`, only the row
// of the other track, which has lost its file and which the others list as a
// track of its own: each is left alone in all of them at Save, before
// anything is written.
void analysesNotTold(bool missing)
{
    const std::string made = "/PIONEER/USBANLZ/P7FE/0000A001/ANLZ0000.DAT";
    for (const auto &[library, spoken] : Libraries) {
        auto twins = twinsOn((missing ? "analyses_missing_" : "analyses_") + library);
        if (!twins) {
            return;
        }
        if (missing) {
            twins->loseSecond(library);
        }
        // Read for its lead-in, so an MP3.
        fs::copy_file(fixture.parent_path() / "mp3-lead-in" / "lame-cbr-44100.mp3", pathFromUtf8(twins->file()),
                      fs::copy_options::overwrite_existing);
        twins->plantAllBut(library);
        const std::string root = pathToUtf8(twins->at.root);
        const std::string key = analysisLedgerKeyOf(twins->file(), root);
        const std::string onStick = "/" + twins->composed;
        const std::uint64_t bytes = fs::file_size(pathFromUtf8(twins->file()));
        const std::string dat = someDat(*twins);
        std::string error;
        const auto kept = infrastructure::local::readAnlzAnalysisForBackup(twins->at.pioneer, "rekordbox", dat, bytes, &error);
        check(kept.has_value(), "an analysis to put back: " + error);
        if (!kept) {
            return;
        }

        auto analysis = std::make_shared<ImportAnalysis>();
        analysis->waveform.sampleRateHz = 44100;
        analysis->waveform.sampleCount = 10 * 44100;
        analysis->waveform.entries.assign(1500, domain::WaveformEntry{0.5f, 0.5f, 0.5f, 0.5f});
        for (int i = 0; i < 20; ++i) {
            analysis->beats.push_back({i * 500.0, i % 4 + 1});
        }
        analysis->bpm = 120.0;
        const auto again = std::make_shared<ReanalyseTrackChange>(
            twins->file(), onStick, pathToQString(twins->at.root), twins->pioneer(), twins->engine(),
            std::vector<ReanalyseTrackChange::AnalysisFileOf>{{QStringLiteral("rekordbox"), made},
                                                              {QStringLiteral("onelibrary"), made}},
            analysis, std::string(), QStringLiteral("Chosen"), QString(), 1);

        // A set of the track's own, still as it was kept.
        const std::string own = "/PIONEER/USBANLZ/P7FD/0000A002/ANLZ0000.DAT";
        const fs::path ownFile = twins->at.root / pathFromUtf8(own.substr(1));
        fs::create_directories(ownFile.parent_path());
        fs::copy_file(twins->at.root / pathFromUtf8(dat.substr(1)), ownFile);
        testing::execOnOneLibrary(root, "UPDATE content SET analysisDataFilePath = '" + own + "' WHERE title = 'Chosen'");
        infrastructure::local::KeptRekordboxAnalysis original;
        original.pathKey = key;
        original.stickPath = onStick;
        original.audioFileSize = bytes;
        original.files.push_back({own, kept->anlzFiles.at("DAT"), std::nullopt, std::nullopt});
        infrastructure::local::KeptRekordboxRecord record;
        record.pathKey = key;
        infrastructure::local::StickKeptRekordboxAnalysisStore(twins->at.root).keep(original, record);
        const auto back = std::make_shared<RestoreAnalysisChange>(
            twins->file(), onStick, pathToQString(twins->at.root), twins->pioneer(), twins->engine(),
            std::vector<std::string>{own}, false, QStringLiteral("Chosen"), QString(), 1);

        RestoreBackedUpAnalysisChange::Analysis fromBackup{*kept, dat};
        fromBackup.analysis.library = library;
        if (library == "engine") {
            fromBackup.analysis.engineColumns.emplace();
            fromBackup.analyzePath.clear();
        }
        const auto backedUp = std::make_shared<RestoreBackedUpAnalysisChange>(
            twins->file(), onStick, pathToQString(twins->at.root), twins->pioneer(), twins->engine(),
            std::vector<RestoreBackedUpAnalysisChange::Analysis>{fromBackup}, std::vector<std::int64_t>{},
            QStringLiteral("Chosen"));

        const auto before = fieldsOf(*twins);
        for (const std::shared_ptr<PendingChange> &change : {std::shared_ptr<PendingChange>(again),
                                                             std::shared_ptr<PendingChange>(back),
                                                             std::shared_ptr<PendingChange>(backedUp)}) {
            const std::string what = library + ": " + change->description().toStdString();
            const SaveLoopResult result = save(*twins, {change});
            check(result.error.isEmpty() && result.skippedIds == QStringList{change->id()},
                  what + ": left alone: " + result.error.toStdString());
            saysWhy(result.notes.join(QLatin1Char(' ')), spoken, what);
        }
        check(!fs::exists(twins->at.root / pathFromUtf8(made.substr(1))) && fieldsOf(*twins) == before,
              library + ": no analysis file made, no row changed");
    }
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: twin_edits_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    testing::everyScratchFolderIsAStick();
    tests::assumeNothingElseRunning();
    fixture = pathFromUtf8(argv[1]);
    testing::sandboxSeabassHome(testing::scratchRoot() / "twin_edits_home");
    testing::sandboxSettings(testing::scratchRoot() / "twin_edits_config");
    QCoreApplication app(argc, argv);
    // Room to save, whatever the machine's scratch disk has left.
    infrastructure::backup::StickSpace roomy;
    roomy.capacityBytes = std::uint64_t{32} << 30;
    roomy.freeBytes = std::uint64_t{30} << 30;
    roomy.worstCaseBackupBytes = std::uint64_t{64} << 20;
    SaveContext::setDefaultMeasuredSpaceForTesting(roomy);

    for (const auto &[name, run] : std::vector<std::pair<std::string, std::function<void()>>>{
             {"rating, comment and pads, the row not told", fieldsNotTold},
             {"a rating beside a row not told", fieldsBeside},
             {"a rating of one of two files", fieldsOfTwo},
             {"a rating, one file in another spelling", fieldsPlain},
             {"two of almost one name edited before one Save", twoStagedAtOnce},
             {"ids of two of almost one name", analysisIds},
             {"one file edited in two spellings", oneStagedInTwoSpellings},
             {"a missing file edited in two spellings", missingStagedInTwoSpellings},
             {"playlists, the row not told", playlistsNotTold},
             {"playlists, only the other track's row, its file gone", playlistsOfTheOtherAlone},
             {"playlists, only the other track's row, a library not read", playlistsLibraryNotRead},
             {"playlists, one file in another spelling", playlistsPlain},
             {"a playlist holding a row not told beside the file's", playlistsBeside},
             {"a playlist holding a track without its file", playlistsOfOneMissing},
             {"sync, only the other track's row in Engine, its file gone", syncOfTheOtherAlone},
             {"sync, both files there as a Mac sees them", syncAsAMac},
             {"sync, one of two adds left out", syncPartly},
             {"sync, a remove not told", syncRemoveNotTold},
             {"sync, a move not told", syncMoveNotTold},
             {"sync, the ledger beside a pair held back", syncLedgerHolds},
             {"analyses, the row not told", [] { analysesNotTold(false); }},
             {"analyses, only the other track's row, its file gone", [] { analysesNotTold(true); }},
         }) {
        const int before = failures;
        run();
        std::cout << name << (failures == before ? ": passed" : ": FAILED") << std::endl;
    }
    return failures == 0 ? 0 : 1;
}
