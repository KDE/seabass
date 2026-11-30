// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// What the track's details say of damaged audio, read from the stick's
// analysis ledger (gui/damaged_audio_view.hpp), over a scratch folder
// standing in for a stick:
//
// 1. The ledger field from what was said and back: in whole ms, cut; "-"
//    for nothing; nothing read back from "-", "?" or other text.
// 2. A track damaged at 1:42, one unreadable from 4:13: their sentences;
//    an intact one ("-"), an unknown one ("?"), one the ledger has no
//    entry for, and a stick with no ledger: nothing.
// 3. The ledger written anew: the next look-up reads it, not what was
//    kept of the one before.
// 4. Through DamagedAudioView, off the GUI thread: the sentence arrives;
//    another track's look-up clears it at once.
// 5. Said only for a library that still holds Seabass's grid of that
//    decode (after a restore of rekordbox's alone, Engine's only).

#include <QCoreApplication>
#include <QSignalSpy>

#include <cmath>
#include <filesystem>
#include <iostream>
#include <string>

#include "application/path_key.hpp"
#include "gui/damaged_audio_view.hpp"
#include "gui/edit/damaged_audio.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using infrastructure::local::AnalysisLedger;
using infrastructure::local::AnalysisLedgerEntry;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok      " : "FAILED  ") << what << "\n";
    if (!ok) {
        ++failures;
    }
}

AnalysisLedgerEntry entry(const std::string &relative, const std::string &damagedAudio)
{
    AnalysisLedgerEntry e;
    e.pathKey = application::normalizedPathKey(relative);
    e.fileSize = 1000;
    e.fileMtimeUnix = 1764160000;
    e.libraryVersion = "0.4.0";
    e.tempoMin = "70.00";
    e.tempoMax = "180.00";
    e.analysedAtUnix = 1764163600;
    // Seabass's grid in both libraries, as an import leaves it.
    e.rekordboxGrid = std::string(64, 'a');
    e.engineGrid = std::string(64, 'e');
    e.damagedAudio = damagedAudio;
    return e;
}

void write(const fs::path &root, const AnalysisLedger &ledger)
{
    std::string error;
    check(infrastructure::local::writeAnalysisLedger(root, ledger, [](const std::string &) {}, &error),
          "the test wrote its ledger: " + error);
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);

    // 1.
    {
        gui::DamagedAudio damaged;
        damaged.damagedAtSeconds = 102.9999;
        check(gui::damagedAudioLedgerField(damaged) == "d102999", "field: whole ms, cut");
        damaged.unreadableFromSeconds = 253.0;
        check(gui::damagedAudioLedgerField(damaged) == "d102999,u253000", "field: both");
        check(gui::damagedAudioLedgerField(std::nullopt) == "-", "field: nothing said is \"-\"");
        const auto back = gui::damagedAudioFromLedgerField("d102999,u253000");
        check(back && back->damagedAtSeconds && std::abs(*back->damagedAtSeconds - 102.999) < 1e-9
                  && back->unreadableFromSeconds && std::abs(*back->unreadableFromSeconds - 253.0) < 1e-9,
              "field read back");
        check(!gui::damagedAudioFromLedgerField("-") && !gui::damagedAudioFromLedgerField("?")
                  && !gui::damagedAudioFromLedgerField("d01"),
              "nothing read back from \"-\", \"?\" or other text");
    }

    const fs::path root = testing::scratchRoot() / "damaged_audio_view" / "stick";
    fs::remove_all(root);
    fs::create_directories(root / "PIONEER");
    const std::string pioneer = pathToUtf8(root / "PIONEER");
    const auto file = [&](const std::string &name) { return pathToUtf8(root / "Contents" / name); };

    // 2.
    check(gui::damagedAudioRemarkOf("rekordbox", pioneer, file("a.flac")).empty(), "no ledger on the stick: nothing");
    AnalysisLedger ledger;
    for (const AnalysisLedgerEntry &e : {entry("Contents/a.flac", "d102000"), entry("Contents/b.flac", "u253000"),
                                         entry("Contents/c.flac", "-"), entry("Contents/d.flac", "?")}) {
        ledger[e.pathKey] = e;
    }
    write(root, ledger);
    check(gui::damagedAudioRemarkOf("rekordbox", pioneer, file("a.flac")) == "Audio damaged at 1:42: the beat grid after it may be off.",
          "damaged: \"" + gui::damagedAudioRemarkOf("rekordbox", pioneer, file("a.flac")) + "\"");
    check(gui::damagedAudioRemarkOf("rekordbox", pioneer, file("b.flac")) == "Audio unreadable from 4:13: analysed up to there.",
          "unreadable: \"" + gui::damagedAudioRemarkOf("rekordbox", pioneer, file("b.flac")) + "\"");
    check(gui::damagedAudioRemarkOf("rekordbox", pioneer, file("c.flac")).empty(), "intact: nothing");
    check(gui::damagedAudioRemarkOf("rekordbox", pioneer, file("d.flac")).empty(), "unknown: nothing");
    check(gui::damagedAudioRemarkOf("rekordbox", pioneer, file("e.flac")).empty(), "no entry: nothing");
    check(gui::damagedAudioRemarkOf("rekordbox", pioneer, pathToUtf8(root.parent_path() / "elsewhere.flac")).empty(),
          "a file off the stick: nothing");

    // 3. Another size, so no clock decides whether it is read again.
    ledger.at(application::normalizedPathKey("Contents/a.flac")).damagedAudio = "-";
    write(root, ledger);
    check(gui::damagedAudioRemarkOf("rekordbox", pioneer, file("a.flac")).empty(), "the ledger written anew is read anew");

    // 4.
    {
        ledger.at(application::normalizedPathKey("Contents/a.flac")).damagedAudio = "d61000";
        write(root, ledger);
        gui::DamagedAudioView view;
        QSignalSpy changed(&view, &gui::DamagedAudioView::changed);
        view.request(QStringLiteral("rekordbox"), QString::fromStdString(pioneer), QString::fromStdString(file("a.flac")));
        check(changed.wait(10000) || !view.remark().isEmpty(), "the view answers");
        check(view.remark() == QStringLiteral("Audio damaged at 1:01: the beat grid after it may be off."),
              "the view's sentence: \"" + view.remark().toStdString() + "\"");
        view.request(QStringLiteral("rekordbox"), QString::fromStdString(pioneer), QString::fromStdString(file("c.flac")));
        check(view.remark().isEmpty(), "another track: the sentence gone at once");
        view.release();
        check(view.remark().isEmpty(), "released: nothing");
    }

    // 5. After Restore original analysis gave rekordbox its own grid back
    //    and Engine kept Seabass's: said for Engine's row, not rekordbox's.
    {
        AnalysisLedgerEntry restored = entry("Contents/f.flac", "d102000");
        restored.rekordboxGrid.clear();
        ledger[restored.pathKey] = restored;
        write(root, ledger);
        check(gui::damagedAudioRemarkOf("rekordbox", pioneer, file("f.flac")).empty(),
              "rekordbox's own grid back: nothing said in rekordbox's details");
        check(gui::damagedAudioRemarkOf("onelibrary", pioneer, file("f.flac")).empty(),
              "nor in its other library's");
        check(gui::damagedAudioRemarkOf("", pioneer, file("a.flac")).empty()
                  && gui::damagedAudioRemarkOf("traktor", pioneer, file("a.flac")).empty(),
              "a library of no format, or one the ledger knows nothing of: nothing said");
        check(gui::damagedAudioRemarkOf("engine", pioneer, file("f.flac"))
                  == "Audio damaged at 1:42: the beat grid after it may be off.",
              "Engine still holds Seabass's grid of that decode: said there");
    }

    std::cout << (failures == 0 ? "damaged_audio_view_test: all checks passed\n" : "damaged_audio_view_test: FAILED\n");
    return failures == 0 ? 0 : 1;
}
