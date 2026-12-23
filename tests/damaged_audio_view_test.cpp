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
// 6. The ledger is read once per stick: a second look-up reads nothing,
//    a rewritten ledger is read again (counted by the reads seam).
// 7. DamagedAudioMarks, for the track rows: nothing at first and one read
//    off the GUI thread, then the revision moves and the sentences are
//    looked up from memory, by format as the details say them; more
//    look-ups read nothing; after a save rewrote the ledger, refresh()
//    has the rows ask again and the new ledger answers. The details and
//    the rows share one read of the ledger.
// 8. A stick pulled while its ledger is being read: the read's late
//    answer is dropped, another stick at the same mount is read while the
//    first read still hangs, and its answer is the one shown.
// 9. A save finished while the stick's first read was under way: the
//    rewritten ledger is read once that read is in.
// 10. A save rewrote the ledger at the same size within FAT32's two
//    seconds of mtime: refresh() reads it all the same.
// 12. A stick pulled while its ledger was read, another at the same
//    mount whose ledger has the same size and time and says something
//    else (a clone of the stick, edited since): the pulled stick's read,
//    let go after the pull, is not kept for the next stick.
// 11. A read that failed (fewer bytes than the file's size, as a stick
//    pulled mid-read gives) is not kept: the next look-up of the same
//    file, its size and time unchanged, reads it again.

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QSignalSpy>

#include <cmath>
#include <filesystem>
#include <iostream>
#include <string>

#include "application/path_key.hpp"
#include "gui/damaged_audio_view.hpp"
#include "gui/edit/damaged_audio.hpp"
#include "gui/stick_events.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "hang_limit.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using infrastructure::local::AnalysisLedger;
using infrastructure::local::AnalysisLedgerEntry;

namespace
{

int failures = 0;

// Until `done`; the events delivered meanwhile. The limit only ends a hang.
template <typename Done>
bool waitUntil(Done done)
{
    QElapsedTimer waited;
    waited.start();
    while (!done() && waited.elapsed() < seabass::tests::HangLimitMs) {
        QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents, 20);
    }
    return done();
}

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
        check(changed.wait(seabass::tests::HangLimitMs) || !view.remark().isEmpty(), "the view answers");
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

    // 6.
    {
        const int before = gui::damagedAudioLedgerReadsForTesting();
        (void)gui::damagedAudioRemarkOf("rekordbox", pioneer, file("a.flac"));
        (void)gui::damagedAudioRemarkOf("engine", pioneer, file("b.flac"));
        check(gui::damagedAudioLedgerReadsForTesting() == before, "a known ledger is not read again");
        ledger.at(application::normalizedPathKey("Contents/c.flac")).damagedAudio = "d5000";
        write(root, ledger);
        check(gui::damagedAudioRemarkOf("rekordbox", pioneer, file("c.flac"))
                  == "Audio damaged at 0:05: the beat grid after it may be off.",
              "the rewritten ledger answers");
        check(gui::damagedAudioLedgerReadsForTesting() == before + 1, "the rewritten ledger read once");
    }

    // 7. A stick of its own, so its first read is the marks'.
    {
        const fs::path other = testing::scratchRoot() / "damaged_audio_view" / "marked";
        fs::remove_all(other);
        fs::create_directories(other / "PIONEER");
        fs::create_directories(other / "Engine Library");
        const QString otherPioneer = QString::fromStdString(pathToUtf8(other / "PIONEER"));
        const QString otherEngine = QString::fromStdString(pathToUtf8(other / "Engine Library"));
        const auto onOther = [&](const std::string &name) {
            return QString::fromStdString(pathToUtf8(other / "Contents" / name));
        };
        AnalysisLedger marked;
        AnalysisLedgerEntry engineOnly = entry("Contents/engine-only.flac", "d30000");
        engineOnly.rekordboxGrid.clear();
        for (const AnalysisLedgerEntry &e : {entry("Contents/damaged.flac", "d102000"), entry("Contents/clean.flac", "-"),
                                             entry("Contents/unknown.flac", "?"), engineOnly}) {
            marked[e.pathKey] = e;
        }
        write(other, marked);

        gui::DamagedAudioMarks marks;
        QSignalSpy revised(&marks, &gui::DamagedAudioMarks::revisionChanged);
        const int reads = gui::damagedAudioLedgerReadsForTesting();
        const int revision = marks.revision();
        check(marks.remarkFor(QStringLiteral("rekordbox"), otherPioneer, onOther("damaged.flac")).isEmpty(),
              "marks: nothing before the stick's ledger is in");
        (void)marks.remarkFor(QStringLiteral("rekordbox"), otherPioneer, onOther("clean.flac"));
        (void)marks.remarkFor(QStringLiteral("engine"), otherEngine, onOther("damaged.flac"));
        check(revised.wait(seabass::tests::HangLimitMs) || marks.revision() != revision, "marks: the revision moves when the ledger is in");
        check(gui::damagedAudioLedgerReadsForTesting() == reads + 1, "marks: one read for the stick, not one per row");
        check(marks.remarkFor(QStringLiteral("rekordbox"), otherPioneer, onOther("damaged.flac"))
                  == QStringLiteral("Audio damaged at 1:42: the beat grid after it may be off."),
              "marks: the damaged track's sentence, as the details say it");
        check(marks.remarkFor(QStringLiteral("onelibrary"), otherPioneer, onOther("damaged.flac"))
                  == QStringLiteral("Audio damaged at 1:42: the beat grid after it may be off."),
              "marks: OneLibrary's row too");
        check(marks.remarkFor(QStringLiteral("rekordbox"), otherPioneer, onOther("clean.flac")).isEmpty(),
              "marks: a clean track: nothing");
        check(marks.remarkFor(QStringLiteral("rekordbox"), otherPioneer, onOther("unknown.flac")).isEmpty(),
              "marks: an unknown one: nothing");
        check(marks.remarkFor(QStringLiteral("rekordbox"), otherPioneer, onOther("engine-only.flac")).isEmpty(),
              "marks: rekordbox has its own grid back: nothing on its row");
        check(marks.remarkFor(QStringLiteral("engine"), otherEngine, onOther("engine-only.flac"))
                  == QStringLiteral("Audio damaged at 0:30: the beat grid after it may be off."),
              "marks: Engine still holds Seabass's grid: said on Engine's row");
        check(marks.remarkFor(QString(), otherPioneer, onOther("damaged.flac")).isEmpty(),
              "marks: a row of no format: nothing");
        const int settled = marks.revision();
        for (int i = 0; i < 100; ++i) {
            (void)marks.remarkFor(QStringLiteral("rekordbox"), otherPioneer, onOther("damaged.flac"));
        }
        QCoreApplication::processEvents();
        check(gui::damagedAudioLedgerReadsForTesting() == reads + 1 && marks.revision() == settled,
              "marks: a hundred look-ups more read nothing");
        check(gui::damagedAudioRemarkOf("rekordbox", pathToUtf8(other / "PIONEER"), pathToUtf8(other / "Contents" / "damaged.flac"))
                      == "Audio damaged at 1:42: the beat grid after it may be off."
                  && gui::damagedAudioLedgerReadsForTesting() == reads + 1,
              "the details use the read the marks made");

        // The marks as the waveform asks for them (marksFor): the same
        // sentence, and where, in ms; -1 where nothing.
        {
            const QVariantMap map = marks.marksFor(QStringLiteral("rekordbox"), otherPioneer, onOther("damaged.flac"));
            check(map.value(QStringLiteral("remark")).toString()
                      == QStringLiteral("Audio damaged at 1:42: the beat grid after it may be off."),
                  "marksFor: the sentence");
            check(map.value(QStringLiteral("damagedAtMs")).toDouble() == 102000.0, "marksFor: damaged at 102000 ms");
            check(map.value(QStringLiteral("unreadableFromMs")).toDouble() == -1.0, "marksFor: nothing unreadable");
            const QVariantMap clean = marks.marksFor(QStringLiteral("rekordbox"), otherPioneer, onOther("clean.flac"));
            check(clean.value(QStringLiteral("remark")).toString().isEmpty()
                      && clean.value(QStringLiteral("damagedAtMs")).toDouble() == -1.0
                      && clean.value(QStringLiteral("unreadableFromMs")).toDouble() == -1.0,
                  "marksFor: a clean track: nothing, nowhere");
            const QVariantMap own = marks.marksFor(QStringLiteral("rekordbox"), otherPioneer, onOther("engine-only.flac"));
            check(own.value(QStringLiteral("remark")).toString().isEmpty()
                      && own.value(QStringLiteral("damagedAtMs")).toDouble() == -1.0,
                  "marksFor: the library rule: nothing where the library has its own grid back");
            const QVariantMap eng = marks.marksFor(QStringLiteral("engine"), otherEngine, onOther("engine-only.flac"));
            check(eng.value(QStringLiteral("damagedAtMs")).toDouble() == 30000.0
                      && eng.value(QStringLiteral("remark")).toString()
                             == QStringLiteral("Audio damaged at 0:30: the beat grid after it may be off."),
                  "marksFor: Engine's row: the point and the sentence");
        }

        // A save rewrote the ledger: the clean track is damaged now.
        marked.at(application::normalizedPathKey("Contents/clean.flac")).damagedAudio = "u200000";
        write(other, marked);
        marks.refresh();
        check(marks.revision() != settled, "refresh: the rows are told to ask again");
        const int refreshed = marks.revision();
        check(marks.remarkFor(QStringLiteral("rekordbox"), otherPioneer, onOther("damaged.flac"))
                  == QStringLiteral("Audio damaged at 1:42: the beat grid after it may be off."),
              "refresh: what was known stays shown while the ledger is checked");
        check(revised.wait(seabass::tests::HangLimitMs) || marks.revision() != refreshed, "refresh: the new ledger comes in");
        check(marks.remarkFor(QStringLiteral("rekordbox"), otherPioneer, onOther("clean.flac"))
                  == QStringLiteral("Audio unreadable from 3:20: analysed up to there."),
              "refresh: the rewritten ledger answers: \""
                  + marks.remarkFor(QStringLiteral("rekordbox"), otherPioneer, onOther("clean.flac")).toStdString() + "\"");
        check(gui::damagedAudioLedgerReadsForTesting() == reads + 2, "refresh: the rewritten ledger read once");

        // Nothing changed: a refresh checks and reads nothing, and the rows
        // are not asked again a second time.
        marks.refresh();
        const int unchanged = marks.revision();
        (void)marks.remarkFor(QStringLiteral("rekordbox"), otherPioneer, onOther("damaged.flac"));
        check(marks.checksUnderwayForTesting() == 1, "refresh of an unchanged ledger: one check of it");
        QElapsedTimer waited;
        waited.start();
        while (marks.checksUnderwayForTesting() > 0 && waited.elapsed() < seabass::tests::HangLimitMs) {
            QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents, 100);
        }
        check(marks.checksUnderwayForTesting() == 0 && marks.revision() == unchanged,
              "refresh of an unchanged ledger: nothing redrawn");
        check(gui::damagedAudioLedgerReadsForTesting() == reads + 3,
              "refresh of an unchanged ledger: read again all the same (a save may rewrite it within the time step)");
    }

    const auto stickWith = [&](const std::string &name, const AnalysisLedger &ledger) {
        const fs::path stick = testing::scratchRoot() / "damaged_audio_view" / name;
        fs::remove_all(stick);
        fs::create_directories(stick / "PIONEER");
        write(stick, ledger);
        return stick;
    };
    const auto ledgerOf = [](std::initializer_list<std::pair<std::string, std::string>> said) {
        AnalysisLedger made;
        for (const auto &[name, field] : said) {
            const AnalysisLedgerEntry e = entry("Contents/" + name, field);
            made[e.pathKey] = e;
        }
        return made;
    };
    const auto q = [](const fs::path &p) { return QString::fromStdString(pathToUtf8(p)); };

    // 8.
    {
        const fs::path stick = stickWith("pulled", ledgerOf({{"damaged.flac", "d102000"}}));
        gui::DamagedAudioMarks marks;
        gui::holdDamagedAudioLedgerReadsForTesting(true);
        (void)marks.remarkFor(QStringLiteral("rekordbox"), q(stick / "PIONEER"), q(stick / "Contents" / "damaged.flac"));
        check(waitUntil([] { return gui::damagedAudioLedgerReadsHeldForTesting() == 1; }),
              "pulled: the first stick's ledger read, its answer held back");
        gui::StickEvents::instance().announceStickGone(q(stick));
        // Another stick of the same name at the same mount.
        write(stick, ledgerOf({{"damaged.flac", "-"}, {"fresh.flac", "d61000"}}));
        (void)marks.remarkFor(QStringLiteral("rekordbox"), q(stick / "PIONEER"), q(stick / "Contents" / "fresh.flac"));
        check(waitUntil([] { return gui::damagedAudioLedgerReadsHeldForTesting() == 2; }),
              "pulled: the new stick is read while the pulled one's read still hangs");
        gui::holdDamagedAudioLedgerReadsForTesting(false);
        check(waitUntil([&] { return marks.checksUnderwayForTesting() == 0; }), "pulled: both reads in");
        QCoreApplication::processEvents();
        check(marks.remarkFor(QStringLiteral("rekordbox"), q(stick / "PIONEER"), q(stick / "Contents" / "damaged.flac"))
                  .isEmpty(),
              "pulled: the pulled stick's patch is not put on the new stick's track");
        check(marks.remarkFor(QStringLiteral("rekordbox"), q(stick / "PIONEER"), q(stick / "Contents" / "fresh.flac"))
                  == QStringLiteral("Audio damaged at 1:01: the beat grid after it may be off."),
              "pulled: the new stick's own answer");
    }

    // 9.
    {
        const fs::path stick = stickWith("inflight", ledgerOf({{"damaged.flac", "d102000"}}));
        gui::DamagedAudioMarks marks;
        gui::holdDamagedAudioLedgerReadsForTesting(true);
        (void)marks.remarkFor(QStringLiteral("rekordbox"), q(stick / "PIONEER"), q(stick / "Contents" / "damaged.flac"));
        check(waitUntil([] { return gui::damagedAudioLedgerReadsHeldForTesting() == 1; }),
              "in flight: the ledger read, its answer held back");
        write(stick, ledgerOf({{"damaged.flac", "-"}, {"other.flac", "u200000"}}));
        marks.refresh();
        gui::holdDamagedAudioLedgerReadsForTesting(false);
        check(waitUntil([&] { return marks.checksUnderwayForTesting() == 0; }), "in flight: the reads are in");
        check(marks.remarkFor(QStringLiteral("rekordbox"), q(stick / "PIONEER"), q(stick / "Contents" / "damaged.flac"))
                  .isEmpty(),
              "in flight: the refresh is not lost: the old answer is gone");
        check(marks.remarkFor(QStringLiteral("rekordbox"), q(stick / "PIONEER"), q(stick / "Contents" / "other.flac"))
                  == QStringLiteral("Audio unreadable from 3:20: analysed up to there."),
              "in flight: the rewritten ledger answers");
    }

    // 10.
    {
        const fs::path stick = stickWith("samesize", ledgerOf({{"damaged.flac", "d102000"}, {"clean.flac", "-"}}));
        const fs::path file = infrastructure::paths::stickAnalysisLedger(stick);
        gui::DamagedAudioMarks marks;
        (void)marks.remarkFor(QStringLiteral("rekordbox"), q(stick / "PIONEER"), q(stick / "Contents" / "damaged.flac"));
        check(waitUntil([&] { return marks.checksUnderwayForTesting() == 0; }), "same size: the ledger is in");
        check(marks.remarkFor(QStringLiteral("rekordbox"), q(stick / "PIONEER"), q(stick / "Contents" / "damaged.flac"))
                  == QStringLiteral("Audio damaged at 1:42: the beat grid after it may be off."),
              "same size: the first ledger's answer");
        std::error_code ec;
        const std::uintmax_t size = fs::file_size(file, ec);
        const fs::file_time_type written = seabass::infrastructure::lastWriteTime(file, ec);
        check(!ec, "same size: the ledger's size and time");
        // A rewrite of the same size, with the same time.
        std::string field;
        for (int ms = 100000; ms < 200000 && field.empty(); ms += 1000) {
            const std::string candidate = "d" + std::to_string(ms);
            if (ms / 1000 == 102) {
                continue;
            }
            write(stick, ledgerOf({{"damaged.flac", candidate}, {"clean.flac", "-"}}));
            if (fs::file_size(file, ec) == size) {
                field = candidate;
            }
        }
        check(!field.empty(), "same size: a rewrite of the same size found");
        seabass::infrastructure::setLastWriteTime(file, written, ec);
        check(!ec && seabass::infrastructure::lastWriteTime(file, ec) == written, "same size: and the same time");
        const std::string expected = gui::damagedAudioSentence(*gui::damagedAudioFromLedgerField(field));
        marks.refresh();
        (void)marks.remarkFor(QStringLiteral("rekordbox"), q(stick / "PIONEER"), q(stick / "Contents" / "damaged.flac"));
        check(waitUntil([&] { return marks.checksUnderwayForTesting() == 0; }), "same size: the check is in");
        check(marks.remarkFor(QStringLiteral("rekordbox"), q(stick / "PIONEER"), q(stick / "Contents" / "damaged.flac"))
                  == QString::fromStdString(expected),
              "same size: refresh() reads the rewritten ledger: \""
                  + marks.remarkFor(QStringLiteral("rekordbox"), q(stick / "PIONEER"), q(stick / "Contents" / "damaged.flac"))
                        .toStdString()
                  + "\"");
    }

    // 11.
    {
        const fs::path stick = stickWith("failed", ledgerOf({{"damaged.flac", "d102000"}}));
        const std::string pioneer = pathToUtf8(stick / "PIONEER");
        const std::string damaged = pathToUtf8(stick / "Contents" / "damaged.flac");
        infrastructure::local::setAfterAnalysisLedgerReadForTesting(
            [](std::string &bytes) { bytes.resize(bytes.size() / 2); });
        check(gui::damagedAudioRemarkOf("rekordbox", pioneer, damaged).empty(), "failed read: nothing said");
        infrastructure::local::setAfterAnalysisLedgerReadForTesting({});
        check(gui::damagedAudioRemarkOf("rekordbox", pioneer, damaged)
                  == "Audio damaged at 1:42: the beat grid after it may be off.",
              "failed read: not kept, the same file read again answers: \""
                  + gui::damagedAudioRemarkOf("rekordbox", pioneer, damaged) + "\"");
    }

    // 12.
    {
        const fs::path stick = stickWith("twins", ledgerOf({{"damaged.flac", "d102000"}, {"other.flac", "-"}}));
        const fs::path file = infrastructure::paths::stickAnalysisLedger(stick);
        std::error_code ec;
        const std::uintmax_t size = fs::file_size(file, ec);
        const fs::file_time_type written = seabass::infrastructure::lastWriteTime(file, ec);
        const QString pioneer = q(stick / "PIONEER");
        const QString damaged = q(stick / "Contents" / "damaged.flac");
        gui::DamagedAudioMarks marks;
        gui::holdDamagedAudioLedgerReadsForTesting(true);
        (void)marks.remarkFor(QStringLiteral("rekordbox"), pioneer, damaged);
        check(waitUntil([] { return gui::damagedAudioLedgerReadsHeldForTesting() == 1; }),
              "twins: the first stick's ledger read, not yet kept");
        gui::StickEvents::instance().announceStickGone(q(stick));
        // The second stick: damaged.flac intact, the same size and time.
        bool twin = false;
        for (int ms = 100000; ms < 200000 && !twin; ms += 1000) {
            write(stick, ledgerOf({{"damaged.flac", "-"}, {"other.flac", "d" + std::to_string(ms)}}));
            twin = fs::file_size(file, ec) == size;
        }
        seabass::infrastructure::setLastWriteTime(file, written, ec);
        check(twin && !ec && seabass::infrastructure::lastWriteTime(file, ec) == written,
              "twins: the second stick's ledger has the first's size and time");
        gui::holdDamagedAudioLedgerReadsForTesting(false);
        check(waitUntil([&] { return marks.checksUnderwayForTesting() == 0
                                     && gui::damagedAudioLedgerReadsHeldForTesting() == 0; }),
              "twins: the pulled stick's read let go");
        check(gui::damagedAudioRemarkOf("rekordbox", pathToUtf8(stick / "PIONEER"),
                                        pathToUtf8(stick / "Contents" / "damaged.flac")).empty(),
              "twins: the details of the second stick say its own (nothing), not the pulled stick's");
        (void)marks.remarkFor(QStringLiteral("rekordbox"), pioneer, damaged);
        check(waitUntil([&] { return marks.checksUnderwayForTesting() == 0; }), "twins: the second stick read");
        check(marks.remarkFor(QStringLiteral("rekordbox"), pioneer, damaged).isEmpty(),
              "twins: its row says its own too");
    }

    std::cout << (failures == 0 ? "damaged_audio_view_test: all checks passed\n" : "damaged_audio_view_test: FAILED\n");
    return failures == 0 ? 0 : 1;
}
