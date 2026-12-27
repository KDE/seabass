// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The two pages that list duplicate groups, on a group the last save left
// alone because its tracks had changed on the stick since it was chosen
// (#425). The stick is read again, so the group is a new row with what the
// stick holds now, perhaps with a copy fewer: it is marked, whatever its
// place in the list, and no button for all takes it.
//
// - Clean Up Duplicates' list: not ticked, left out by Select All.
// - Match Duplicate Cues, through a real save on a copy of the fixture:
//   Stage All Fixable leaves the group out and says so.
// - Clean Up's list, too: a group whose kept copy's key could not be read
//   from export.pdb, while a removed copy has one, starts unticked and
//   says why (#506).
//
// usage: changed_groups_test tests/fixtures/anonymized_library

#include <QCoreApplication>
#include <QSignalSpy>
#include <QTest>

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "domain/duplicate_cleanup.hpp"
#include "domain/duplicate_cue_consolidation.hpp"
#include "domain/track.hpp"
#include "engine_change_fixture.hpp"
#include "gui/cleanup_controller.hpp"
#include "gui/duplicates_controller.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "hang_limit.hpp"
#include "leaves_alone_change.hpp"
#include "nothing_else_running.hpp"
#include "progress_wait.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using domain::ConsolidationPlan;
using domain::DuplicateCleanupPlan;
using domain::Track;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << std::endl;
        ++failures;
    }
}

void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << std::endl;
        std::exit(1);
    }
}

Track track(const std::string &id, const std::string &title)
{
    Track t;
    t.format = "engine";
    t.sourceId = id;
    t.title = title;
    t.artist = "Somebody";
    t.filename = title + " " + id + ".mp3";
    t.filePath = "/stick/Contents/" + t.filename;
    t.durationSeconds = 300;
    return t;
}

DuplicateCleanupPlan cleanup(const Track &survivor, std::vector<Track> toRemove)
{
    DuplicateCleanupPlan plan;
    plan.survivor = survivor;
    plan.toRemove = std::move(toRemove);
    plan.group.tracks = plan.toRemove;
    plan.group.tracks.push_back(survivor);
    return plan;
}

void cleanUpList()
{
    using Model = gui::CleanupPlanListModel;
    const Track a = track("1", "Alpha"), a2 = track("2", "Alpha"), a3 = track("3", "Alpha");
    const Track b = track("4", "Beta"), b2 = track("5", "Beta");
    const Track c = track("6", "Gamma"), c2 = track("7", "Gamma");

    Model model;
    model.setPlans({cleanup(a, {a2, a3}), cleanup(b, {b2}), cleanup(c, {c2})});
    check(model.includedCount() == 3 && model.changedSinceChosenVisibleCount() == 0, "Clean Up: three groups, all ticked");
    model.markChangedSinceChosen(model.markKeysAt(0));
    check(model.changedSinceChosen(0) && !model.included(0) && model.includedCount() == 2, "Clean Up: marking unticks");

    // Read again: elsewhere in the list, the other copy kept, one gone.
    model.setPlans({cleanup(b, {b2}), cleanup(a3, {a2}), cleanup(c, {c2})});
    check(model.changedSinceChosen(1) && !model.included(1), "Clean Up: known again with a copy fewer");
    check(model.included(0) && model.included(2) && !model.changedSinceChosen(0) && !model.changedSinceChosen(2),
          "Clean Up: the others are ticked as ever");
    check(model.data(model.index(1), Model::ChangedSinceChosenRole).toBool()
              && !model.data(model.index(0), Model::ChangedSinceChosenRole).toBool(),
          "Clean Up: the page is told");

    model.setAllIncluded(false);
    model.setAllIncluded(true);
    check(model.includedCount() == 2 && !model.included(1), "Clean Up: Select All leaves it out");
    check(model.changedSinceChosenVisibleCount() == 1, "Clean Up: and it is counted");
    model.setFilter(QStringLiteral("beta"));
    check(model.changedSinceChosenVisibleCount() == 0, "Clean Up: not while a search hides it");
    model.setFilter(QString());

    model.setData(model.index(1), true, Model::IncludedRole);
    check(model.included(1) && !model.changedSinceChosen(1), "Clean Up: ticked on its own, it is chosen again");
    model.setPlans({cleanup(a3, {a2}), cleanup(b, {b2})});
    check(model.included(0), "Clean Up: and stays so when read again");

    model.markChangedSinceChosen(model.markKeysAt(1));
    model.clearChangedSinceChosen();
    check(!model.changedSinceChosen(1), "Clean Up: cleared");
}

// #506: the only key that reads would go with the removed copy.
void keyUnreadOnTheKeptCopy()
{
    using Model = gui::CleanupPlanListModel;
    Track kept = track("1", "Alpha"), removed = track("2", "Alpha");
    kept.format = removed.format = "rekordbox";
    kept.namesUnread = kept.keyUnread = true;
    removed.key = "Fm";
    DuplicateCleanupPlan held = cleanup(kept, {removed});
    held.keyUnreadOnSurvivor = true;
    const Track b = track("4", "Beta"), b2 = track("5", "Beta");
    Model model;
    model.setPlans({held, cleanup(b, {b2})});
    check(!model.included(0) && model.included(1), "Clean Up: an unread key on the kept copy starts unticked");
    check(model.data(model.index(0), Model::AlignmentNoteRole)
              .toString()
              .contains(QStringLiteral("The key of the copy kept could not be read from export.pdb")),
          "Clean Up: and the row says why");
    check(!model.data(model.index(1), Model::AlignmentNoteRole).toString().contains(QStringLiteral("export.pdb")),
          "Clean Up: the other row says nothing of it");
}

ConsolidationPlan fixable(const Track &from, const std::vector<Track> &onto)
{
    ConsolidationPlan plan;
    plan.kind = ConsolidationPlan::Kind::Unambiguous;
    plan.source = from;
    domain::CuePoint cue;
    cue.kind = domain::CuePoint::Kind::Hot;
    cue.hotCueNumber = 1;
    cue.positionMs = 60'000;
    plan.source->cues = {cue};
    plan.targets = onto;
    plan.targetShiftMs.assign(onto.size(), 0.0);
    plan.group.tracks = onto;
    plan.group.tracks.push_back(*plan.source);
    return plan;
}

void matchDuplicateCues(const fs::path &fixture)
{
    const auto stick = testing::makeEngineChangeStick(fixture, "changed_groups_match");
    gui::DuplicatesController controller;
    const auto idle = [&] {
        require(QTest::qWaitFor([&] { return !controller.busy(); }, tests::HangLimitMs), "the page's scan ends");
    };
    controller.scan(QStringLiteral("engine"), stick.enginePath());
    idle();
    // The groups are this test's own: only the staging and the save are the
    // stick's, and the stand-in writes nothing.
    const Track a = track("9001", "Alpha"), a2 = track("9002", "Alpha"), a3 = track("9003", "Alpha");
    const Track b = track("9004", "Beta"), b2 = track("9005", "Beta");
    auto *model = controller.plansModel();
    model->setPlans({fixable(a, {a2, a3}), fixable(b, {b2})});
    controller.applyOne(0);
    require(controller.stagedCount() == 1, "Match: one group staged: " + controller.errorMessage().toStdString());

    auto *registry = gui::EditSessionRegistry::instance();
    auto *session = registry->sessionFor(registry->libraryIdForPath(stick.enginePath()));
    require(session != nullptr, "Match: the stick has an edit session");
    require(tests::leaveAllStagedAlone(*session), "Match: the stand-in takes its place");
    QSignalSpy finished(session, &gui::LibraryEditSession::saveFinished);
    session->save();
    require(tests::waitFor(session, &gui::LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }),
            "Match: the save ends");
    idle();

    // Read again: elsewhere in the list and with a copy fewer.
    model->setPlans({fixable(b, {b2}), fixable(a, {a3})});
    check(model->changedSinceChosen(1) && !model->changedSinceChosen(0), "Match: the group left alone is marked");
    check(model->data(model->index(1), gui::ConsolidationPlanListModel::ChangedSinceChosenRole).toBool(),
          "Match: and the page is told");
    controller.applyAllUnambiguous();
    check(controller.stagedCount() == 1 && !model->data(model->index(1), gui::ConsolidationPlanListModel::StagedRole).toBool(),
          "Match: Stage All Fixable leaves it out");
    const QString one =
        QStringLiteral("1 group changed on the stick since you chose it. Look at it, then stage it on its own.");
    check(controller.statusMessage().endsWith(QLatin1Char(' ') + one),
          "Match: and says so: " + controller.statusMessage().toStdString());

    controller.applyOne(1);
    check(controller.stagedCount() == 2 && !model->changedSinceChosen(1), "Match: staged on its own, it is chosen again");
    session->discard();
    check(controller.stagedCount() == 0 && !model->changedSinceChosen(1), "Match: and stays so when that is discarded");
    controller.applyOne(1);

    // A mark stays through a discard: the stick is as it was.
    model->markChangedSinceChosen(model->markKeysAt(1));
    session->discard();
    check(controller.stagedCount() == 0 && model->changedSinceChosen(1) && !model->changedSinceChosen(0),
          "Match: a discard leaves the mark");

    // Nothing but marked groups: still said, not silently nothing.
    model->markChangedSinceChosen(model->markKeysAt(0) + model->markKeysAt(1));
    controller.applyAllUnambiguous();
    check(controller.stagedCount() == 0
              && controller.statusMessage()
                  == QStringLiteral("2 groups changed on the stick since you chose them. Look at them, then stage each "
                                    "on its own."),
          "Match: both are named: " + controller.statusMessage().toStdString());
    registry->discardAll();
}

}  // namespace

int main(int argc, char **argv)
{
    tests::assumeNothingElseRunning();
    const fs::path ownHome = testing::scratchRoot() / "changed_groups_home";
    fs::remove_all(ownHome);
    testing::sandboxSeabassHome(ownHome / "home");
    testing::sandboxSettings(ownHome / "config");
    QCoreApplication app(argc, argv);
    require(argc == 2, "the fixture library is named");

    cleanUpList();
    keyUnreadOnTheKeptCopy();
    matchDuplicateCues(pathFromUtf8(argv[1]));
    if (failures) {
        std::cerr << failures << " check(s) failed" << std::endl;
        return 1;
    }
    std::cout << "changed_groups_test: all cases passed" << std::endl;
    return 0;
}
