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
#include <QStringList>

#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "gui/edit/changes/cue_pad_change.hpp"
#include "gui/edit/changes/track_field_edit_change.hpp"
#include "gui/edit/changes/track_rows.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "engine_change_fixture.hpp"
#include "nothing_else_running.hpp"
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
                                 QStringLiteral("Rename or remove one of them")}) {
        check(text.contains(words), what + ": says \"" + words.toStdString() + "\": " + text.toStdString());
    }
    check(!text.contains(QStringLiteral("--")) && !text.contains(QChar(0x2014)) && !text.contains(QStringLiteral("..")),
          what + ": reads well: " + text.toStdString());
}

void leftAlone(const SaveLoopResult &result, const std::shared_ptr<PendingChange> &change, const QString &library,
               const std::string &what)
{
    check(result.error.isEmpty() && !result.appliedIds.contains(change->id()), what + ": left alone: " + result.error.toStdString());
    saysWhy(result.notes.join(QLatin1Char(' ')), library, what);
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
    check(result.error.isEmpty() && result.appliedIds.size() == 1, "beside: written: " + result.error.toStdString());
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
    check(result.error.isEmpty() && result.appliedIds.size() == 1 && result.notes.isEmpty(),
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
        check(result.error.isEmpty() && result.appliedIds.size() == 1 && result.notes.isEmpty(),
              library + " in capitals, one file: written: " + result.error.toStdString()
                  + result.notes.join(QLatin1Char(' ')).toStdString());
        const auto fields = fieldsOf(*twins);
        check(fields.size() == 3, library + " in capitals: three rows");
        for (const auto &[row, held] : fields) {
            check(held.starts_with("4"), library + " in capitals: " + row + " is " + held);
        }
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
         }) {
        const int before = failures;
        run();
        std::cout << name << (failures == before ? ": passed" : ": FAILED") << std::endl;
    }
    return failures == 0 ? 0 : 1;
}
