// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// What a sync's summary says of the analysis it copied
// (gui/edit/changes/copy_analysis_change.hpp: analysisTallyRowOf(),
// AnalysisNoteCounts, analysisSummaryNote()):
//
// 1. One track, one bucket: a row the player has not analysed whose grid is
//    locked is counted as locked on the player, not also as left for the
//    player to analyse.
// 2. A row whose own analysis could not be kept first (no key: the file is
//    not under the stick root) is a bucket of its own, said as such.
// 3. A row whose flags cannot be read is said in words, not as "unknown".
// 4. (#633) Let the Player Analyse Again: one note a kind, however many
//    tracks, with the first three titles and how many more
//    (playerAnalysisNotes()).

#include <iostream>
#include <string>
#include <vector>

#include "gui/edit/changes/copy_analysis_change.hpp"

using namespace seabass;
using Outcome = application::BeatGridWriteResult::Outcome;
using Waveform = application::AnalysisImportResult::Waveform;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << "\n";
        ++failures;
    }
}

application::AnalysisImportResult resultOf(Outcome grid, Waveform waveform)
{
    application::AnalysisImportResult r;
    r.grid.outcome = grid;
    r.waveform = waveform;
    return r;
}

QString noteFor(const application::AnalysisImportResult &r)
{
    gui::AnalysisNoteCounts counts;
    counts.add(gui::analysisTallyRowOf(r));
    return gui::analysisSummaryNote(counts);
}

}  // namespace

int main()
{
    // 1. Unanalysed and locked: one bucket.
    {
        const auto row = gui::analysisTallyRowOf(resultOf(Outcome::RowLocked, Waveform::RowNotAnalysed));
        check(row.gridSetOnPlayer && !row.leftForPlayer, "a locked unanalysed row is counted for its lock alone");
        gui::AnalysisNoteCounts counts;
        counts.add(row);
        check(counts.setOnPlayer == 1 && counts.forPlayer == 0, "counted once");
        const QString note = gui::analysisSummaryNote(counts);
        check(note == QStringLiteral("Analysis left alone: one beat grid locked or moved on the player."),
              "the note says it once: " + note.toStdString());
    }
    // An unlocked one is still left for the player.
    {
        const auto row = gui::analysisTallyRowOf(resultOf(Outcome::RowNotAnalysed, Waveform::NoSampleCount));
        check(row.leftForPlayer && !row.gridSetOnPlayer, "an unlocked unanalysed row is left for the player");
    }

    // 2. Cannot be kept: its own bucket.
    {
        const auto r = resultOf(Outcome::CannotKeepEngines, Waveform::CannotKeepEngines);
        const auto row = gui::analysisTallyRowOf(r);
        check(row.cannotKeep && !row.grid && !row.waveform && row.otherReason.isEmpty(), "a bucket of its own");
        const QString note = noteFor(r);
        check(note.contains(QStringLiteral("one track whose own Engine analysis could not be kept first")),
              "the note says why: " + note.toStdString());
        gui::AnalysisNoteCounts two;
        two.add(row);
        two.add(row);
        check(two.cannotKeep == 2
                  && gui::analysisSummaryNote(two).contains(
                      QStringLiteral("2 tracks whose own Engine analysis could not be kept first")),
              "counted exactly");
    }

    // 3. Flags that cannot be read.
    {
        const QString note = noteFor(resultOf(Outcome::RowUnreadable, Waveform::RowUnreadable));
        check(note.contains(QStringLiteral("whether the player analysed it cannot be read")) && !note.contains("unknown"),
              "said in words: " + note.toStdString());
    }

    // 4. Many tracks, few notes.
    {
        using Result = application::LetPlayerAnalyseResult;
        std::vector<gui::PlayerAnalysisNote> tracks;
        const auto add = [&](int count, const QString &name, const Result &result) {
            for (int i = 1; i <= count; ++i) {
                tracks.push_back({QStringLiteral("\"%1 %2\"").arg(name).arg(i), result});
            }
        };
        Result locked;
        locked.outcome = Result::Outcome::GridSetOnPlayer;
        locked.reason = "its beat grid is locked on the player";
        Result elsewhere;
        elsewhere.outcome = Result::Outcome::CannotKeep;
        elsewhere.obstacle = Result::Obstacle::FileElsewhere;
        elsewhere.reason = "rekordbox's file of it is not on this stick but at /music/100%1.mp3";
        Result noFit = elsewhere;
        noFit.obstacle = Result::Obstacle::GridDoesNotFit;
        noFit.reason = "it does not fit";
        Result ours;
        ours.outcome = Result::Outcome::Marked;
        ours.notKept = Result::NotKept::SeabassGrid;
        Result unreadable = ours;
        unreadable.notKept = Result::NotKept::UnreadableData;
        add(200, "Locked", locked);
        add(4, "Elsewhere", elsewhere);
        add(1, "No Fit", noFit);
        add(50, "Ours", ours);
        add(3, "Unreadable", unreadable);
        const QStringList notes = gui::playerAnalysisNotes(tracks);
        const std::string all = notes.join(QLatin1Char('\n')).toStdString();
        check(notes.size() == 5, "a note a kind: " + all);
        if (notes.size() == 5) {
            check(notes[0].startsWith("200 tracks were left alone")
                      && notes[0].contains("\"Locked 1\", \"Locked 2\", \"Locked 3\" and 197 more.")
                      && !notes[0].contains("Locked 4"),
                  "the first three by name, and how many more: " + all);
            check(notes[1].startsWith("4 tracks were left alone") && notes[1].contains("and 1 more. The first: ")
                      && notes[1].contains("/music/100%1.mp3. To have it on this stick, export it there from rekordbox, "
                                           "then use Sync after rekordbox Export."),
                  "why, where the file is, and what to do: " + all);
            check(notes[2].startsWith("\"No Fit 1\" was left alone") && notes[2].endsWith("is lost then."),
                  "one track, and that the moved grid is lost: " + all);
            check(notes[3].startsWith("50 tracks are left for the player to analyse") && notes[3].contains("and 47 more"),
                  "Seabass's grids: " + all);
            check(notes[4].contains("\"Unreadable 3\". The analyses kept before stay"), "no more than three: " + all);
        }
        check(gui::playerAnalysisNotes({tracks.front()}).join(QString()).contains(
                  "\"Locked 1\" was left alone: its beat grid is locked on the player, which was not so"),
              "one track says its own reason");
        check(gui::playerAnalysisNotes({}).isEmpty(), "nothing to say");
    }

    if (failures > 0) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "analysis_summary_note_test: all checks passed\n";
    return 0;
}
