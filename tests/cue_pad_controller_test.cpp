// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The hot cue pads of one track (CuePadController, #102), against real
// libraries on copies of tests/fixtures/cue-offsets, whose MP3s have a
// lead-in that puts Engine's timeline elsewhere than rekordbox's, through the
// real edit session and the real player.
//
//   staged-then-saved  two edits of a pad are one change and one save, at the
//              sound pressed in all three libraries; then undone
//   merged     each kind of edit, taken back, and gone when it changes nothing
//   left-alone the stick changed since: said at the pad, not staged again
//   failed-save  a save that fails keeps the edits and what is shown of them
//   between-edits  the pad changed on the stick between two edits of it
//   refusals   each reason, said before anything is staged
//   apart      what a pad says where the libraries have another name or colour
//   damaged    a cue list or a library that does not read shows no free pad
//   late       an answer for the track shown before is dropped
//   mp3-setting  MP3 cue timing switched between the edit and the save
//   add-cue    Add Cue and a pad edit on one pad, either first
//   player     what the player shows, through a save and without a flicker
//   stick-gone the stick pulled and put back
//   details    the edits of a track the pads are not shown of, as the track
//              details ask for them; and when a list of tracks is out of date
//   rows-again the saved tracks' rows read by themselves, as a page that lists
//              them does, are what a whole read gives, in every library
//   rows-refused  and when that cannot be done for certain, it is not
//
// usage: cue_pad_controller_test FIXTURE_DIR CASE

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <QCoreApplication>
#include <QSignalSpy>
#include <QVariantList>
#include <QVariantMap>

#include <djinterop/djinterop.hpp>

#include "domain/matching_policy.hpp"
#include "gui/add_cue_controller.hpp"
#include "gui/async_request.hpp"
#include "gui/cue_pad_controller.hpp"
#include "gui/cue_variants.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/playback_controller.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/local/browsed_backup_root.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "nothing_else_running.hpp"
#include "onelibrary_rows_fixture.hpp"
#include "player_heard.hpp"
#include "scratch_path.hpp"
#include "wait_until.hpp"

namespace fs = std::filesystem;
namespace testing = seabass::testing;
using seabass::pathFromUtf8;
using seabass::pathToUtf8;
using seabass::domain::CuePoint;
using seabass::domain::MatchingPolicy;
using seabass::domain::Track;
using seabass::gui::AddCueController;
using seabass::gui::ChangeOutcome;
using seabass::gui::CuePadController;
using seabass::gui::EditSessionRegistry;
using seabass::gui::LibraryCatalogCache;
using seabass::gui::LibraryEditSession;
using seabass::gui::PendingChange;
using seabass::gui::PlaybackController;
using seabass::gui::SaveContext;
using seabass::infrastructure::engine::LibdjinteropEngineCueWriter;
using seabass::infrastructure::rekordbox::RekordboxCueWriter;
using seabass::tests::waitUntil;

namespace
{

fs::path g_fixture;

const QString Rekordbox = QStringLiteral("rekordbox");
const QString OneLibrary = QStringLiteral("onelibrary");
const QString Engine = QStringLiteral("engine");

const std::string Lavc = "beats-B-lavc-44100.mp3";
const std::string Lame = "beats-D-lame-44100.mp3";

// Where the player is when a pad is pressed, and where that is on rekordbox's
// timeline: 2257 samples later for the LAME file, 1105 for FFmpeg's.
constexpr double PressedMs = 5000.6;
constexpr double LameMs = 5052.0;
constexpr double LavcMs = 5026.0;
constexpr double LameLeadInSamples = 2257;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        std::exit(1);
    }
    std::cout << "  ok: " << what << "\n";
}

void checkIs(const QString &is, const QString &wanted, const std::string &what)
{
    check(is == wanted, what + ": \"" + is.toStdString() + "\"" + (is == wanted ? "" : ", not \"" + wanted.toStdString() + "\""));
}

void checkAt(double is, double expected, double within, const std::string &what)
{
    check(std::abs(is - expected) <= within, what + ": at " + std::to_string(is) + ", expected " + std::to_string(expected));
}

void checkComes(const std::function<bool()> &done, const std::string &what)
{
    const bool came = waitUntil(done, testing::AnswerLimitMs);
    check(came, came ? what : what + " (not within " + std::to_string(testing::AnswerLimit.count()) + " s)");
}

void settle()
{
    check(seabass::gui::AsyncWorkers::instance().waitForAll(testing::AnswerLimit), "the reads are over");
    waitUntil([] { return false; }, 200);
}

struct Stick
{
    fs::path root;
    QString pioneer() const { return seabass::gui::pathToQString(root / "PIONEER"); }
    QString engine() const { return seabass::gui::pathToQString(root / "Engine Library"); }
    QString library(const QString &format) const { return format == Engine ? engine() : pioneer(); }
};

struct Row
{
    QString format;
    QString id;
    QString file;
    std::string analysis;
    QVariantList cues;
};

Row rowOf(const Stick &stick, const QString &format, const std::string &fileName)
{
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
    for (const Track &track : LibraryCatalogCache::instance().tracksFor(
             format.toStdString(), stick.library(format).toStdString(), LibraryCatalogCache::Detail::Cues)) {
        if (pathToUtf8(pathFromUtf8(track.filePath).filename()) == fileName) {
            return {format, QString::fromStdString(track.sourceId), QString::fromStdString(track.filePath),
                    track.analysisFile, seabass::gui::cuesToVariant(track.cues)};
        }
    }
    check(false, format.toStdString() + " lists " + fileName);
    return {};
}

CuePoint hot(int pad, double ms, const char *name = "", const char *color = "")
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Hot;
    cue.hotCueNumber = pad;
    cue.positionMs = ms;
    cue.comment = name;
    cue.color = color;
    return cue;
}

// All the cues of a file, straight to the libraries of the stick. The
// DeviceLibrary's file is OneLibrary's too.
void writeCues(const Stick &stick, const std::string &file, const std::vector<CuePoint> &rekordbox,
               const std::optional<std::vector<CuePoint>> &engine)
{
    RekordboxCueWriter writer(stick.pioneer().toStdString());
    writer.setWritesCueNames(true);
    writer.writeHotCues(rowOf(stick, Rekordbox, file).id.toStdString(), rekordbox);
    if (engine) {
        LibdjinteropEngineCueWriter(stick.engine().toStdString())
            .writeHotCues(rowOf(stick, Engine, file).id.toStdString(), *engine);
    }
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
}

// Pad 1 taken in all three, 2 a loop and 3 a cue in the rekordbox libraries
// only, the rest free.
void dress(const Stick &stick, const std::string &file, double atMs)
{
    CuePoint loop = hot(2, atMs + 4000, "Round");
    loop.isLoop = true;
    loop.loopEndMs = atMs + 6000;
    writeCues(stick, file, {hot(1, atMs, "Drop", "#E62828"), loop, hot(3, atMs + 1000, "Bass")},
              std::vector<CuePoint>{hot(1, atMs, "Drop", "#E62828")});
}

Stick copyStick(const std::string &name)
{
    Stick stick;
    stick.root = testing::scratchRoot() / name;
    fs::remove_all(stick.root);
    fs::create_directories(stick.root.parent_path());
    fs::copy(g_fixture / "stick", stick.root, fs::copy_options::recursive);
    dress(stick, Lavc, 1000);
    dress(stick, Lame, 7000);
    return stick;
}

LibraryEditSession *sessionOf(const Stick &stick)
{
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(stick.pioneer()));
    check(session != nullptr, "a session");
    return session;
}

QVariantMap run(LibraryEditSession *session, const std::function<void()> &start)
{
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    start();
    checkComes([&] { return !finished.isEmpty(); }, "it finished");
    return finished.takeFirst().at(0).toMap();
}

QVariantMap save(LibraryEditSession *session, int written, const std::string &what)
{
    const QVariantMap summary = run(session, [&] { session->save(); });
    check(summary.value("error").toString().isEmpty() && summary.value("written").toInt() == written,
          what + ": saved, written " + std::to_string(summary.value("written").toInt()) + ": "
              + summary.value("error").toString().toStdString());
    return summary;
}

// A track open in Browse Library and loaded in the player, as the pages bind
// them.
struct Page
{
    Page(const Stick &on, const std::string &file, const QString &format = Rekordbox) : stick(on)
    {
        auto *registry = EditSessionRegistry::instance();
        QObject::connect(registry, &EditSessionRegistry::stateChanged, &player,
                         [this, registry] { player.setWritePlaces(registry->writePlaces()); });
        pads.setPlayer(&player);
        pads.openStick(stick.pioneer(), stick.engine());
        session = sessionOf(stick);
        play(file, format);
        show(file, format);
        ready();
    }
    void play(const std::string &file, const QString &format = Rekordbox)
    {
        const Row row = rowOf(stick, format, file);
        player.load(format, stick.library(format), row.id, row.file, QStringLiteral("title"), QStringLiteral("artist"), QString(),
                    row.cues, QString(), false);
    }
    void show(const std::string &file, const QString &format = Rekordbox)
    {
        const Row row = rowOf(stick, format, file);
        pads.showTrack(format, stick.library(format), row.id, row.file, QStringLiteral("title"));
    }
    void ready()
    {
        checkComes([this] { return pads.state() != QLatin1String("reading"); }, "the pads are read");
        checkIs(pads.state(), QStringLiteral("ready"), "read (" + pads.statusText().toStdString() + ")");
    }
    QVariantMap pad(int number) const { return pads.pads().at(number - 1).toMap(); }
    QString state(int number) const { return pad(number).value("state").toString(); }
    bool unsaved(int number) const { return pad(number).value("unsaved").toBool(); }

    const Stick &stick;
    PlaybackController player;
    CuePadController pads;
    LibraryEditSession *session = nullptr;
};

QVariantMap onPad(const QVariantList &cues, int pad)
{
    for (const QVariant &value : cues) {
        const QVariantMap cue = value.toMap();
        if (cue.value("kind").toString() == QLatin1String("hot") && cue.value("hotCueNumber").toInt() == pad
            && !cue.value("isLoop").toBool()) {
            return cue;
        }
    }
    return {};
}

// The pad as each library stores it: rekordbox's lists in whole milliseconds,
// Engine's in samples. No place for a free one.
void checkStored(const Stick &stick, const std::string &file, int pad, std::optional<double> ms, double leadInSamples,
                 const std::string &name, const std::string &what)
{
    for (const QString &format : {Rekordbox, OneLibrary}) {
        const std::string where = what + ", in " + format.toStdString();
        const auto lists = seabass::infrastructure::rekordbox::hotCuePadOf(stick.pioneer().toStdString(),
                                                                           rowOf(stick, format, file).analysis, pad);
        check(lists.has_value(), where + ": it reads");
        check(lists->newer.has_value() == ms.has_value() && lists->older.has_value() == ms.has_value(),
              where + (ms ? ": the pad has a cue" : ": the pad is free"));
        if (ms) {
            checkAt(lists->newer->positionMs, *ms, 0.0, where);
            checkAt(lists->older->positionMs, *ms, 0.0, where + ", for older players");
            check(lists->newer->comment == name, where + ": its name is \"" + lists->newer->comment + "\"");
        }
    }
    const auto track = djinterop::engine::load_database(stick.engine().toStdString())
                           .track_by_id(rowOf(stick, Engine, file).id.toLongLong());
    const auto cues = track->hot_cues();
    const bool has = cues.size() >= static_cast<std::size_t>(pad) && cues[static_cast<std::size_t>(pad) - 1].has_value();
    check(has == ms.has_value(), what + (ms ? ", in engine: the pad has a cue" : ", in engine: the pad is free"));
    if (ms) {
        checkAt(cues[static_cast<std::size_t>(pad) - 1]->sample_offset, *ms * 44.1 - leadInSamples, 0.01, what + ", in engine");
    }
}

void testStagedThenSaved()
{
    const Stick stick = copyStick("pads_staged_then_saved");
    Page page(stick, Lame);
    checkIs(page.state(6), QStringLiteral("free"), "pad 6");
    check(page.pads.unsavedText().isEmpty() && !page.pads.hasUnsaved(rowOf(stick, Rekordbox, Lame).file), "nothing unsaved");

    check(page.pads.setAt(6, PressedMs), "set: " + page.pads.message().toStdString());
    check(page.session->pendingCount() == 1 && page.pads.unsavedCount() == 1, "one change");
    checkIs(page.state(6), QStringLiteral("taken"), "pad 6 is shown with it");
    check(page.unsaved(6) && !page.unsaved(1), "that pad alone is not saved");
    checkAt(page.pad(6).value("positionMs").toDouble(), LameMs, 0.0, "at the sound pressed");
    check(page.pads.label(6, QStringLiteral("Voice"), QStringLiteral("#28E214")), "named");
    check(page.session->pendingCount() == 1 && page.pads.unsavedCount() == 1, "still one change");
    checkIs(page.pads.unsavedText(), QStringLiteral("1 unsaved hot cue change."), "one");
    check(page.pads.clear(1), "another pad cleared");
    checkIs(page.pads.unsavedText(), QStringLiteral("2 unsaved hot cue changes."), "two");
    checkIs(page.state(1), QStringLiteral("cleared"), "pad 1");
    check(page.pad(6).value("isNew").toBool() && !page.pad(1).value("isNew").toBool(), "pad 6 alone is a new cue");
    check(page.pads.hasUnsaved(rowOf(stick, Engine, Lame).file), "the track has unsaved pads, whichever library lists it");
    checkStored(stick, Lame, 6, {}, 0, {}, "nothing written yet");

    save(page.session, 2, "two pads");
    page.ready();
    checkStored(stick, Lame, 6, LameMs, LameLeadInSamples, "Voice", "pad 6 saved");
    checkStored(stick, Lame, 1, {}, 0, {}, "pad 1 saved");
    check(page.pads.unsavedCount() == 0 && page.pads.unsavedText().isEmpty() && !page.unsaved(6), "nothing unsaved any more");
    check(!page.pad(6).value("isNew").toBool(), "saved, it is new no more");
    checkIs(page.pad(6).value("name").toString(), QStringLiteral("Voice"), "read back");
    checkIs(page.state(1), QStringLiteral("free"), "pad 1 read back");
    const QStringList libraries = page.pad(6).value("libraries").toStringList();
    checkIs(libraries.join(QLatin1Char('|')), QStringLiteral("DeviceLibrary: 0:05.052|OneLibrary: 0:05.052|Engine DJ: 0:05.052"),
            "what each library has, on one timeline");
    check(!page.pad(6).value("differs").toBool(), "the same in all three");

    QVariantMap undone = run(page.session, [&] { page.session->undoLastSave(); });
    if (!undone.value("undoQuestion").toString().isEmpty()) {
        undone = run(page.session, [&] { page.session->undoLastSaveOverAsked(); });
    }
    check(undone.value("error").toString().isEmpty(), "undone: " + undone.value("error").toString().toStdString());
    page.ready();
    checkStored(stick, Lame, 6, {}, 0, {}, "undone");
    checkIs(page.state(6), QStringLiteral("free"), "pad 6 after Undo Last Save");
    checkIs(page.state(1), QStringLiteral("taken"), "pad 1 after Undo Last Save");
}

void testMerged()
{
    const Stick stick = copyStick("pads_merged");
    Page page(stick, Lavc);
    // As the stick has them.
    checkIs(page.state(1), QStringLiteral("taken"), "pad 1");
    checkIs(page.state(2), QStringLiteral("loop"), "pad 2, a loop");
    checkIs(page.state(3), QStringLiteral("taken"), "pad 3, shown from DeviceLibrary");
    check(page.pad(3).value("differs").toBool() && !page.pad(1).value("differs").toBool() && !page.pad(4).value("differs").toBool(),
          "pad 3 alone is not in every library");
    checkIs(page.pad(3).value("libraries").toStringList().last(), QStringLiteral("Engine DJ: no cue"), "and it says where not");
    page.show(Lavc, Engine);
    page.ready();
    checkIs(page.state(3), QStringLiteral("elsewhere"), "pad 3, shown from Engine");
    page.show(Lavc);
    page.ready();

    check(page.pads.moveTo(3, PressedMs), "moved: " + page.pads.message().toStdString());
    checkAt(page.pad(3).value("positionMs").toDouble(), LavcMs, 0.0, "pad 3");
    check(!page.pad(3).value("isNew").toBool(), "moved, not new: the stick has it");
    checkIs(page.pad(3).value("name").toString(), QStringLiteral("Bass"), "its name kept");
    check(page.pads.setInEveryLibrary(3), "in every library: " + page.pads.message().toStdString());
    check(page.session->pendingCount() == 1 && !page.pad(3).value("differs").toBool(), "one change");
    check(page.pads.takeBack(3), "taken back");
    check(page.session->pendingCount() == 0 && !page.unsaved(3), "nothing staged");
    checkAt(page.pad(3).value("positionMs").toDouble(), 2000.0, 0.0, "pad 3 is where the stick has it");
    check(!page.pads.takeBack(3) && !page.pads.message().isEmpty(), "nothing to take back: said");

    // An edit undone by the next is none.
    check(page.pads.rename(1, QStringLiteral("Other")) && page.session->pendingCount() == 1, "renamed");
    check(page.pads.rename(1, QStringLiteral("Drop")) && page.session->pendingCount() == 0, "and named as it was: no change");
    check(page.pads.setAt(5, PressedMs) && page.session->pendingCount() == 1, "a new cue");
    check(page.pads.clear(5) && page.session->pendingCount() == 0, "cleared again: no change");

    // In every library, saved.
    check(page.pads.setInEveryLibrary(3) && page.pads.recolor(1, QStringLiteral("#28E214")), "pad 3 and a colour");
    save(page.session, 2, "both");
    page.ready();
    checkStored(stick, Lavc, 3, 2000.0, 1105, "Bass", "pad 3");
    checkIs(page.pad(1).value("name").toString(), QStringLiteral("Drop"), "pad 1 keeps its name");

    // Staged and discarded.
    check(page.pads.clear(1) && page.unsaved(1), "cleared");
    page.session->discard();
    check(page.pads.unsavedCount() == 0 && !page.unsaved(1), "Discard Changes takes it");
    checkIs(page.state(1), QStringLiteral("taken"), "pad 1 after Discard Changes");

    // Engine's own colour for a pad, and the same one chosen, which the other
    // libraries get too.
    page.show(Lavc, Engine);
    page.ready();
    check(page.pads.setAt(6, PressedMs) && page.pad(6).value("ownColor").toBool(), "nobody chose a colour");
    check(page.pads.setInEveryLibrary(6) && page.pad(6).value("ownColor").toBool(), "nor by setting it in every library");
    const QString own = page.pad(6).value("defaultColor").toString();
    check(page.pads.recolor(6, own) && !page.pad(6).value("ownColor").toBool(), "chosen");
    check(page.pads.setInEveryLibrary(6), "in every library: " + page.pads.message().toStdString());
    page.show(Lavc);
    page.ready();
    checkIs(page.pad(6).value("color").toString(), own, "pad 6 in DeviceLibrary keeps the colour chosen");
}

// Set in Every Library writes one name and colour over all: the lines of a pad
// say where a library has another.
void testLibrariesApart()
{
    const Stick stick = copyStick("pads_apart");
    const std::string longName(70, 'x');
    writeCues(stick, Lavc,
              {hot(1, 1000, "Drop", "#E62828"), hot(3, 2000, "Bass"), hot(4, 3000, "Same"), hot(5, 4000), hot(6, 5000),
               hot(7, 6000, "Same", "#305AFF")},
              std::vector<CuePoint>{hot(1, 1000, "Drop", "#28E214"), hot(3, 2000, "Basslinie"), hot(4, 3000, "Same"),
                                    hot(5, 4000, "", "#E62828"), hot(6, 5000, longName.c_str()), hot(7, 6000, "Same", "#305AFF")});
    Page page(stick, Lavc);
    const auto lines = [&](int pad) { return page.pad(pad).value("libraries").toStringList().join(QLatin1Char('|')); };
    const QString colour = QStringLiteral("|The colour is not the same in every library.");
    checkIs(lines(1), QStringLiteral("DeviceLibrary: 0:01.000, \"Drop\"|OneLibrary: 0:01.000, \"Drop\"|Engine DJ: 0:01.000, \"Drop\"") + colour,
            "another colour");
    checkIs(lines(3), QStringLiteral("DeviceLibrary: 0:02.000, \"Bass\"|OneLibrary: 0:02.000, \"Bass\"|Engine DJ: 0:02.000, \"Basslinie\""),
            "another name, and Engine's own colour for a cue without one");
    checkIs(lines(4), QStringLiteral("DeviceLibrary: 0:03.000|OneLibrary: 0:03.000|Engine DJ: 0:03.000"), "the same: nothing more to say");
    checkIs(lines(5), QStringLiteral("DeviceLibrary: 0:04.000|OneLibrary: 0:04.000|Engine DJ: 0:04.000") + colour,
            "another colour, and no name anywhere");
    checkIs(lines(6), QStringLiteral("DeviceLibrary: 0:05.000, no name|OneLibrary: 0:05.000, no name|Engine DJ: 0:05.000, \"%1%2\"")
                          .arg(QString(39, QLatin1Char('x')), QChar(0x2026)),
            "a name in one library only, a long one cut");
    checkIs(lines(7), QStringLiteral("DeviceLibrary: 0:06.000|OneLibrary: 0:06.000|Engine DJ: 0:06.000"), "one colour chosen in all");
    for (const int pad : {1, 3, 5, 6}) {
        check(!page.pad(pad).value("differs").toBool(), "one place: Set in Every Library is not offered for a name or colour");
    }
}

void testLeftAlone()
{
    const Stick stick = copyStick("pads_left_alone");
    Page page(stick, Lavc);
    check(page.pads.setAt(6, PressedMs) && page.pads.setAt(5, PressedMs), "two pads set");
    // Another program puts a cue on pad 6.
    writeCues(stick, Lavc, {hot(1, 1000, "Drop", "#E62828"), hot(3, 2000, "Bass"), hot(6, 9000, "Theirs")}, std::nullopt);
    const QVariantMap summary = run(page.session, [&] { page.session->save(); });
    check(summary.value("error").toString().isEmpty() && summary.value("written").toInt() == 1, "the other pad is saved");
    page.ready();
    checkIs(page.pad(6).value("name").toString(), QStringLiteral("Theirs"), "pad 6 is as the stick has it");
    check(!page.unsaved(6) && page.pads.unsavedCount() == 0 && page.session->pendingCount() == 0, "and is not staged again");
    const QString why = page.pad(6).value("leftAlone").toString();
    check(why.startsWith(QLatin1String("Hot cue 6 was left alone: ")) && why.size() > 40, "said: " + why.toStdString());
    check(!why.contains(QLatin1String("left alone in every library")), "once");
    check(page.pad(5).value("leftAlone").toString().isEmpty(), "pad 5 was not");
    page.pads.readAgain();
    page.ready();
    checkIs(page.pad(6).value("leftAlone").toString(), why, "it stays while the pad is read again");
    check(page.pads.clear(6) && page.pad(6).value("leftAlone").toString().isEmpty(), "until the next edit of the pad");

    // And until another track.
    writeCues(stick, Lavc, {hot(1, 1000, "Drop", "#E62828"), hot(3, 2000, "Bass"), hot(6, 9900, "Theirs")}, std::nullopt);
    run(page.session, [&] { page.session->save(); });
    page.ready();
    check(!page.pad(6).value("leftAlone").toString().isEmpty(), "left alone once more");
    page.show(Lame);
    page.ready();
    page.show(Lavc);
    page.ready();
    check(page.pad(6).value("leftAlone").toString().isEmpty(), "gone after another track");
}

void testFailedSave()
{
    const Stick stick = copyStick("pads_failed_save");
    Page page(stick, Lame);
    check(page.pads.setAt(6, PressedMs) && page.pads.rename(6, QStringLiteral("Voice")), "a pad set and named");
    // What was written does not read back: put back.
    int damaged = 0;
    RekordboxCueWriter::setAfterWriteForTesting([&damaged](const std::string &path) {
        if (damaged++ == 0) {
            std::ofstream(pathFromUtf8(path), std::ios::binary | std::ios::app) << "damage";
        }
    });
    const QVariantMap summary = run(page.session, [&] { page.session->save(); });
    RekordboxCueWriter::setAfterWriteForTesting({});
    check(damaged > 0 && summary.value("written").toInt() == 0 && !summary.value("error").toString().isEmpty(),
          "the save failed: " + summary.value("error").toString().toStdString());
    settle();
    page.ready();
    checkStored(stick, Lame, 6, {}, 0, {}, "the stick as it was");
    check(page.pads.unsavedCount() == 1 && page.unsaved(6), "the edit is still there");
    checkIs(page.pad(6).value("name").toString(), QStringLiteral("Voice"), "with its name");
    check(page.pad(6).value("leftAlone").toString().isEmpty(), "nothing was left alone");
    check(onPad(page.player.cues(), 6).value("unsaved").toBool(), "and the player shows it");
    save(page.session, 1, "saved again");
    checkStored(stick, Lame, 6, LameMs, LameLeadInSamples, "Voice", "the second save");
}

void testBetweenEdits()
{
    const Stick stick = copyStick("pads_between_edits");
    Page page(stick, Lavc);
    check(page.pads.setAt(6, PressedMs), "pad 6 set, free on the stick");
    writeCues(stick, Lavc, {hot(1, 1000, "Drop", "#E62828"), hot(3, 2000, "Bass"), hot(6, 9000, "Theirs")}, std::nullopt);
    page.pads.readAgain();
    page.ready();
    checkIs(page.pad(6).value("libraries").toStringList().first(), QStringLiteral("DeviceLibrary: 0:09.000"),
            "the stick's own cue is known now");
    check(page.pads.rename(6, QStringLiteral("Mine")) && page.session->pendingCount() == 1, "the pad edited again");
    // The first edit was of a free pad: what stands there now was never seen.
    const QVariantMap summary = run(page.session, [&] { page.session->save(); });
    check(summary.value("written").toInt() == 0, "nothing written over it");
    page.ready();
    check(page.pad(6).value("leftAlone").toString().startsWith(QLatin1String("Hot cue 6 was left alone: ")), "said");
    checkIs(page.pad(6).value("name").toString(), QStringLiteral("Theirs"), "their cue stands");
}

class OtherPagesChange : public PendingChange
{
public:
    QString id() const override { return QStringLiteral("sync:one"); }
    QString description() const override { return QStringLiteral("one"); }
    QString unit() const override { return QStringLiteral("track"); }
    QStringList formatsTouched() const override { return {Rekordbox}; }
    ChangeOutcome apply(SaveContext &) override { return {}; }
};

std::string bytesOf(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

void testRefusals()
{
    const Stick stick = copyStick("pads_refusals");
    Page page(stick, Lavc);
    const Row row = rowOf(stick, Rekordbox, Lavc);
    // Every way to edit a pad is refused, with one text and nothing staged.
    const auto refused = [&page](int pad, const std::string &what) {
        const int staged = page.session->pendingCount();
        const std::vector<std::function<bool()>> edits{
            [&] { return page.pads.setAt(pad, PressedMs); },      [&] { return page.pads.moveTo(pad, PressedMs); },
            [&] { return page.pads.clear(pad); },                 [&] { return page.pads.rename(pad, QStringLiteral("x")); },
            [&] { return page.pads.recolor(pad, QString()); },    [&] { return page.pads.setInEveryLibrary(pad); }};
        QString text;
        for (std::size_t i = 0; i < edits.size(); ++i) {
            page.pads.clearMessage();
            check(!edits[i]() && page.session->pendingCount() == staged, what + ": edit " + std::to_string(i) + " is refused");
            check(!page.pads.message().isEmpty() && (i == 0 || page.pads.message() == text), what + ": and says why");
            text = page.pads.message();
        }
        return text;
    };
    const auto refusedWith = [&](const QString &wanted, const std::string &what) {
        checkIs(refused(1, what), wanted, what);
        checkIs(page.pads.statusText(), wanted, what + ", before a click too");
        check(!page.pads.canEdit() && !page.pad(1).value("canEdit").toBool(), what + ": no pad can be edited");
    };
    const auto showAs = [&](const QString &library, const QString &id, const QString &file, const QString &streaming = QString()) {
        page.pads.showTrack(Rekordbox, library, id, file, QStringLiteral("title"), streaming);
        checkComes([&] { return page.pads.state() != QLatin1String("reading"); }, "shown");
    };
    check(page.pads.canEdit() && page.pads.statusText().isEmpty(), "this track's pads can be edited");

    const QString backup = QStringLiteral("This is a backup, so it cannot be changed. Open the stick itself to set hot cues.");
    showAs(QString(), row.id, row.file);
    refusedWith(backup, "a row of the Metadata Backup");
    checkIs(page.state(1), QStringLiteral("unknown"), "its pads");
    showAs(stick.pioneer(), row.id, QStringLiteral("tidal:1"), QStringLiteral("TIDAL"));
    refusedWith(QStringLiteral("This track is streamed and has no file on the stick, so it cannot have hot cues set here."),
                "a stream");
    showAs(stick.pioneer(), QStringLiteral("recording:1"), row.file);
    check(refused(1, "a recording").contains(QLatin1String("recording made on a player")), "a recording: said");
    const Stick other = copyStick("pads_refusals_other");
    const Row there = rowOf(other, Rekordbox, Lavc);
    showAs(other.pioneer(), there.id, there.file);
    refusedWith(QStringLiteral("This track is on %1. Open that stick in Browse Library to set hot cues.")
                    .arg(EditSessionRegistry::instance()->jobStickName(seabass::gui::pathToQString(other.root))),
                "another stick's track");
    check(seabass::infrastructure::local::writeBrowsedBackupMarker(other.root, other.root / "backup.zip", other.root),
          "marked as a browsed backup");
    showAs(other.pioneer(), QStringLiteral("1"), there.file);
    refusedWith(backup, "a browsed backup");

    page.pads.openStick(QString(), QString());
    showAs(stick.pioneer(), row.id, row.file);
    refusedWith(QStringLiteral("Open this track in Browse Library to set hot cues."), "no stick open in Browse Library");
    page.pads.openStick(stick.pioneer(), stick.engine());
    page.ready();

    CuePadController::setReadOnlyProbeForTesting([](const std::string &) { return std::optional(true); });
    page.pads.readAgain();
    page.ready();
    refusedWith(QStringLiteral("This stick is read-only, so nothing can be saved to it. Make it writable, then open it again."),
                "a read-only stick");
    checkIs(page.state(1), QStringLiteral("taken"), "its pads are shown");
    CuePadController::setReadOnlyProbeForTesting({});

    page.pads.readAgain();
    refusedWith(QStringLiteral("Reading the cue points on the stick..."), "while it is read");
    page.ready();

    check(page.session->stage(std::make_unique<OtherPagesChange>()), "another page has a change");
    check(refused(1, "another page's changes").contains(QLatin1String("Save or discard them there")), "another page: said");
    page.session->discard();
    check(page.pads.canEdit(), "and no more");

    // The pad's own reasons, from the write side.
    const QString loop = refused(2, "a loop");
    check(loop.startsWith(QLatin1String("Hot cue 2 was not changed: ")) && loop.contains(QLatin1String("loop")),
          "a loop: " + loop.toStdString());
    check(!page.pad(2).value("canEdit").toBool() && page.pad(2).value("refusal").toString().contains(QLatin1String("loop")),
          "said at the pad too");
    check(!page.pads.clear(4) && page.pads.message().startsWith(QLatin1String("Hot cue 4 was not changed: ")),
          "nothing to clear: " + page.pads.message().toStdString());
    check(!page.pads.setAt(9, PressedMs) && !page.pads.setAt(0, PressedMs) && !page.pads.takeBack(0), "no such pad");
    check(page.pads.clear(1) && !page.pads.rename(1, QStringLiteral("x")) && !page.pads.message().isEmpty()
              && page.pad(1).value("state").toString() == QLatin1String("cleared"),
          "a cleared pad has no cue to name");

    // While a save writes.
    page.session->save();
    check(page.session->writing(), "a save is running");
    const QString saving = QStringLiteral("Seabass is saving to the stick. Hot cues can be changed again when it is done.");
    checkIs(page.pads.statusText(), saving, "a running save");
    check(!page.pads.setAt(5, PressedMs) && page.pads.message() == saving, "refused, with that");
    checkComes([&] { return !page.session->writing(); }, "it is over");
    page.ready();
    check(page.session->pendingCount() == 0, "nothing was staged under it");

    // The place.
    page.play(Lame);
    check(!page.pads.setAt(5, PressedMs) && page.pads.message().contains(QLatin1String("does not have this track loaded")),
          "another track is loaded: " + page.pads.message().toStdString());
    check(page.pads.rename(3, QStringLiteral("Kick")), "a name needs no place");
    page.session->discard();
    const fs::path audio = pathFromUtf8(row.file.toStdString());
    const std::string good = bytesOf(audio);
    std::ofstream(audio, std::ios::binary | std::ios::trunc) << std::string(20000, 'x');
    page.play(Lavc);
    check(!page.pads.setAt(5, PressedMs) && page.session->pendingCount() == 0, "an MP3 whose start is not known: refused");
    checkIs(page.pads.message(),
            QStringLiteral("Seabass could not read where this MP3 starts, so it does not know the exact place for a cue. The "
                           "file may be damaged. Replace it with a good copy, then play another track and this one again."),
            "with the reason");
    // And that does help: the start is read when a track is loaded.
    std::ofstream(audio, std::ios::binary | std::ios::trunc) << good;
    check(!page.pads.setAt(5, PressedMs), "not while the track stays loaded");
    page.play(Lame);
    page.play(Lavc);
    check(page.pads.setAt(5, PressedMs), "a good copy, loaded again: " + page.pads.message().toStdString());
}

void putBytes(const fs::path &file, const std::string &bytes)
{
    std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
    seabass::infrastructure::noteAnalysisFileWritten(pathToUtf8(file));
}

void testDamaged()
{
    const Stick stick = copyStick("pads_damaged");
    Page page(stick, Lavc);
    const auto failed = [&page](const std::string &what) {
        page.pads.readAgain();
        checkComes([&] { return page.pads.state() != QLatin1String("reading"); }, what + ": read");
        checkIs(page.pads.state(), QStringLiteral("failed"), what);
        for (int pad = 1; pad <= 8; ++pad) {
            check(page.state(pad) == QLatin1String("unknown") && !page.pad(pad).value("canEdit").toBool(),
                  what + ": pad " + std::to_string(pad) + " is not known, and never free");
        }
        check(page.pads.canReadAgain() && !page.pads.setAt(6, PressedMs) && page.session->pendingCount() == 0,
              what + ": nothing can be set");
        checkIs(page.pads.message(), page.pads.statusText(), what + ": why");
        return page.pads.statusText();
    };
    const std::string analysis = rowOf(stick, Rekordbox, Lavc).analysis;
    const fs::path dat = stick.root / pathFromUtf8(analysis.substr(1, analysis.size() - 4) + "DAT");
    const std::string whole = bytesOf(dat);
    check(!whole.empty(), "the analysis file");
    putBytes(dat, whole.substr(0, whole.size() / 2));
    check(failed("a damaged cue list").contains(QLatin1String("Analyse again")), "it says what to do");
    putBytes(dat, whole);
    page.pads.readAgain();
    page.ready();
    checkIs(page.state(1), QStringLiteral("taken"), "whole again, read again");

    const fs::path mdb = stick.root / "Engine Library" / "Database2" / "m.db";
    const std::string database = bytesOf(mdb);
    putBytes(mdb, std::string(database.size(), 'x'));
    const QString why = failed("a library that does not open");
    check(why.startsWith(QLatin1String("The cue points on the stick could not be read: "))
              && why.endsWith(QLatin1String("Check that the stick is plugged in, then choose Read Again.")),
          why.toStdString());
    putBytes(mdb, database);
    page.pads.readAgain();
    page.ready();
}

void testLate()
{
    const Stick stick = copyStick("pads_late");
    Page page(stick, Lame);
    const QString lavc = rowOf(stick, Rekordbox, Lavc).file;
    std::atomic_bool held{false};
    std::atomic_bool go{false};
    CuePadController::setReadGateForTesting([&](const QString &file) {
        if (file == lavc) {
            held = true;
            while (!go) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
    });
    page.show(Lavc);
    checkIs(page.state(1), QStringLiteral("unknown"), "the last track's pads are not this one's");
    checkComes([&held] { return held.load(); }, "the first track is being read");
    page.show(Lame);
    page.ready();
    checkAt(page.pad(1).value("positionMs").toDouble(), 7000.0, 0.0, "the second track's pad");
    go = true;
    settle();
    CuePadController::setReadGateForTesting({});
    checkIs(page.pads.state(), QStringLiteral("ready"), "the first answer is in");
    checkAt(page.pad(1).value("positionMs").toDouble(), 7000.0, 0.0, "and changed nothing");
}

void testMp3Setting()
{
    const Stick stick = copyStick("pads_mp3_setting");
    Page page(stick, Lame);
    check(page.pads.setAt(6, PressedMs), "set with the correction on");
    MatchingPolicy::setCorrectMp3CueTiming(false);
    check(!page.pads.rename(6, QStringLiteral("Voice")) && page.pads.message().contains(QLatin1String("switched in Preferences")),
          "not edited further: " + page.pads.message().toStdString());
    page.ready();
    check(!page.pads.rename(6, QStringLiteral("Voice")) && page.pads.message().contains(QLatin1String("Take that change back")),
          "nor once the pads are read again: " + page.pads.message().toStdString());
    const QVariantMap summary = run(page.session, [&] { page.session->save(); });
    check(summary.value("written").toInt() == 0 && summary.value("error").toString().isEmpty(), "and not written");
    page.ready();
    checkStored(stick, Lame, 6, {}, 0, {}, "in no library");
    const QString why = page.pad(6).value("leftAlone").toString();
    check(why.contains(QLatin1String("Correct MP3 cue timing")), "said: " + why.toStdString());

    // Read with the correction off by now: the player's own place, in all.
    check(page.pads.setAt(6, PressedMs), "set again: " + page.pads.message().toStdString());
    save(page.session, 1, "with the correction off");
    page.ready();
    checkStored(stick, Lame, 6, 5001.0, 0, "", "as chosen");

    // Switched before the first edit: read again first.
    MatchingPolicy::setCorrectMp3CueTiming(true);
    check(!page.pads.setAt(5, PressedMs) && page.session->pendingCount() == 0, "the pads were read under the other setting");
    page.ready();
    check(page.pads.setAt(5, PressedMs), "read again, and set");
    save(page.session, 1, "with the correction on");
    checkStored(stick, Lame, 5, LameMs, LameLeadInSamples, "", "pad 5");
}

void testAddCue()
{
    const Stick stick = copyStick("pads_add_cue");
    Page page(stick, Lavc);
    AddCueController add;
    const auto addTo = [&](const QString &format, int pad) {
        const int staged = page.session->pendingCount();
        add.addCue(format, stick.library(format), rowOf(stick, format, Lavc).id, 3000, QStringLiteral("hot"), pad, QString(),
                   QString(), false, 0, QStringLiteral("title"));
        return page.session->pendingCount() == staged + 1;
    };
    // The pad edit first.
    check(page.pads.setAt(6, PressedMs), "a pad edit");
    for (const QString &format : {Rekordbox, OneLibrary, Engine}) {
        check(!addTo(format, 6) && add.errorMessage().startsWith(QLatin1String("Hot cue 6 has a change")),
              "no Add Cue on it in " + format.toStdString() + ": " + add.errorMessage().toStdString());
    }
    check(addTo(Engine, 7) && add.errorMessage().isEmpty(), "Add Cue on another pad");
    // The Add Cue first.
    check(!page.pads.setAt(7, PressedMs) && page.pads.message().contains(QLatin1String("Add Cue")),
          "no pad edit on that one: " + page.pads.message().toStdString());
    check(page.session->pendingCount() == 2 && page.pads.unsavedCount() == 1, "one of each is staged");
    page.session->discard();
    check(page.pads.setAt(7, PressedMs), "free for an edit again");
}

void testPlayer()
{
    const Stick stick = copyStick("pads_player");
    Page page(stick, Lame);
    check(page.pads.setAt(6, PressedMs) && page.pads.clear(1), "a pad set, one cleared");
    check(onPad(page.player.cues(), 6).value("unsaved").toBool() && onPad(page.player.cues(), 1).isEmpty(),
          "the player shows both");
    checkAt(onPad(page.player.cues(), 6).value("positionMs").toDouble(), PressedMs, 0.501, "where it was pressed");
    // Edits of a track that is not loaded are kept, and shown when it is.
    page.play(Lavc);
    check(onPad(page.player.cues(), 6).isEmpty() && !onPad(page.player.cues(), 1).isEmpty(), "another track loaded: not on it");
    page.play(Lame);
    check(onPad(page.player.cues(), 6).value("unsaved").toBool() && onPad(page.player.cues(), 1).isEmpty(), "loaded again: there");

    // Through the save, each time either tells of a change.
    int flickers = 0;
    int told = 0;
    QObject context;
    QObject::connect(&page.player, &PlaybackController::cuesChanged, &context, [&] {
        ++told;
        flickers += onPad(page.player.cues(), 6).isEmpty() || !onPad(page.player.cues(), 1).isEmpty() ? 1 : 0;
    });
    QObject::connect(&page.pads, &CuePadController::padsChanged, &context, [&] {
        ++told;
        const QString one = page.state(1);
        flickers += page.state(6) != QLatin1String("taken") || (one != QLatin1String("cleared") && one != QLatin1String("free")) ? 1 : 0;
    });
    save(page.session, 2, "both");
    settle();
    page.ready();
    check(told > 0 && flickers == 0, "neither was ever seen as before the edit (" + std::to_string(told) + " times told)");
    const QVariantMap saved = onPad(page.player.cues(), 6);
    check(!saved.isEmpty() && !saved.value("unsaved").toBool() && page.player.cues() == page.player.stickCues(),
          "and now it is the stick's own");
    QObject::disconnect(&page.player, nullptr, &context, nullptr);
    QObject::disconnect(&page.pads, nullptr, &context, nullptr);

    check(page.pads.setAt(5, PressedMs) && !onPad(page.player.cues(), 5).isEmpty(), "another");
    page.session->discard();
    check(onPad(page.player.cues(), 5).isEmpty(), "Discard Changes takes it off the player");

    // Without a track loaded the pads still work, but for a place.
    page.player.stop();
    check(page.pads.clear(6) && page.unsaved(6), "nothing loaded: a pad can be cleared");
    check(!page.pads.setAt(5, PressedMs), "but none be set");
}

void testStickGone()
{
    const Stick stick = copyStick("pads_stick_gone");
    Page page(stick, Lavc);
    check(page.pads.clear(1), "a pad cleared");
    page.session->setStickPresent(false, QStringLiteral("hardware"));
    checkIs(page.state(4), QStringLiteral("unknown"), "no pad is free on a stick that is gone");
    check(!page.pads.canEdit() && page.pads.statusText().contains(QLatin1String("not plugged in")), "said");
    check(!page.pads.setAt(5, PressedMs) && page.pads.unsavedCount() == 1, "nothing is set, and the edit is kept");
    page.session->setStickPresent(true, QStringLiteral("hardware"));
    page.ready();
    check(page.unsaved(1) && page.state(1) == QLatin1String("cleared") && page.state(4) == QLatin1String("free"),
          "back: read again, the edit still there");
}

void testDetails()
{
    const Stick stick = copyStick("pads_details");
    Page page(stick, Lame);
    const Row lame = rowOf(stick, Rekordbox, Lame);
    const Row inEngine = rowOf(stick, Engine, Lame);
    check(page.pads.setAt(6, PressedMs) && page.pads.clear(1), "a pad set, one cleared");
    // The pads go on to another track, which has an edit of its own.
    page.play(Lavc);
    page.show(Lavc);
    page.ready();
    check(page.pads.clear(1), "one cleared on another track");

    const QVariantList edits = page.pads.unsavedOn(lame.file);
    check(edits.size() == 2 && edits.at(0).toMap().value("pad").toInt() == 1 && edits.at(1).toMap().value("pad").toInt() == 6,
          "the two edits of the first track, in the order of the pads");
    check(!edits.at(0).toMap().value("change").toString().isEmpty() && !edits.at(1).toMap().value("change").toString().isEmpty(),
          "in words: " + edits.at(1).toMap().value("change").toString().toStdString());
    check(page.pads.unsavedOn(QStringLiteral("/nowhere.mp3")).isEmpty(), "none of a track without any");
    const QVariantList shown = page.pads.withUnsaved(Rekordbox, lame.file, lame.cues);
    checkAt(onPad(shown, 6).value("positionMs").toDouble(), LameMs, 0.0, "its cues with them, on the timeline cues are held on");
    check(onPad(shown, 1).isEmpty() && !onPad(shown, 3).isEmpty() && !onPad(lame.cues, 1).isEmpty(),
          "pad 1 is off, the others stay");
    const QVariantMap engines = onPad(page.pads.withUnsaved(Engine, inEngine.file, inEngine.cues), 6);
    check(!engines.value("color").toString().isEmpty() && onPad(shown, 6).value("color").toString().isEmpty(),
          "in Engine's colour for the pad there, in none here");

    check(page.pads.takeBackOn(lame.file, 1), "taken back: " + page.pads.message().toStdString());
    check(page.pads.unsavedOn(lame.file).size() == 1 && page.unsaved(1) && page.session->pendingCount() == 2,
          "on that track, not on the one shown");
    check(!page.pads.takeBackOn(lame.file, 1) && !page.pads.message().isEmpty(), "none left: said");

    // Another program puts a cue on pad 6 of the first track.
    writeCues(stick, Lame, {hot(1, 7000, "Drop", "#E62828"), hot(6, 9000, "Theirs")}, std::nullopt);
    QSignalSpy outOfDate(&page.pads, &CuePadController::padsSaved);
    const auto filesTold = [&outOfDate] {
        QStringList files = outOfDate.takeFirst().at(0).toStringList();
        files.sort();
        return files;
    };
    run(page.session, [&] { page.session->save(); });
    page.ready();
    check(outOfDate.count() == 1, "the list of tracks is told once");
    QStringList both{lame.file, rowOf(stick, Rekordbox, Lavc).file};
    both.sort();
    check(filesTold() == both, "of the track saved and of the one left alone");
    check(page.pads.leftAloneOn(lame.file).size() == 1 && page.pads.leftAloneOn(rowOf(stick, Rekordbox, Lavc).file).isEmpty(),
          "left alone is said of the track it was");
    QVariantMap undone = run(page.session, [&] { page.session->undoLastSave(); });
    if (!undone.value("undoQuestion").toString().isEmpty()) {
        undone = run(page.session, [&] { page.session->undoLastSaveOverAsked(); });
    }
    check(undone.value("error").toString().isEmpty(), "undone: " + undone.value("error").toString().toStdString());
    check(!outOfDate.isEmpty() && filesTold().isEmpty(), "and told of Undo Last Save, which is about any track");

    // Carry On puts an interrupted save back and then saves, so any track
    // may have changed. What the session says then is what counts here; that
    // it says so is carry_on_interrupted_save_test's.
    page.ready();
    outOfDate.clear();
    const auto savesPad = [&page](int pad, const QVariantMap &summary) {
        check(page.pads.setAt(pad, PressedMs), "a pad set: " + page.pads.message().toStdString());
        emit page.session->changeApplied(page.session->pendingIds().last());
        emit page.session->saveFinished(summary);
        page.ready();
    };
    savesPad(4, {});
    check(outOfDate.count() == 1 && filesTold().size() == 1, "a save alone is about the track it changed");
    savesPad(5, {{QStringLiteral("putBackFirst"), true}});
    check(outOfDate.count() == 1 && filesTold().isEmpty(), "a save after a put back is about any track");
}

// The rows of a library, read whole and past every cache.
std::vector<Track> listed(const Stick &stick, const QString &format)
{
    LibraryCatalogCache fresh;
    return fresh.tracksFor(format.toStdString(), stick.library(format).toStdString(), LibraryCatalogCache::Detail::Cues);
}

const Track &rowIn(const std::vector<Track> &rows, const std::string &file)
{
    const auto at = std::find_if(rows.begin(), rows.end(), [&file](const Track &row) {
        return pathToUtf8(pathFromUtf8(row.filePath).filename()) == file;
    });
    check(at != rows.end(), "listed: " + file);
    return *at;
}

// What differs between two cue lists, field by field; empty for nothing.
// Engine's places are worked out from samples, so not to the last digit.
std::string cuesDiffer(const std::vector<CuePoint> &is, const std::vector<CuePoint> &wanted)
{
    if (is.size() != wanted.size()) {
        return std::to_string(is.size()) + " cues, not " + std::to_string(wanted.size());
    }
    for (std::size_t i = 0; i < is.size(); ++i) {
        const CuePoint &a = is[i];
        const CuePoint &b = wanted[i];
        const std::string cue = "cue " + std::to_string(i) + ": ";
        if (a.kind != b.kind || a.hotCueNumber != b.hotCueNumber || a.isLoop != b.isLoop) {
            return cue + "another one";
        }
        if (std::abs(a.positionMs - b.positionMs) > 0.001 || std::abs(a.loopEndMs - b.loopEndMs) > 0.001) {
            return cue + "at " + std::to_string(a.positionMs) + ", not " + std::to_string(b.positionMs);
        }
        if (a.color != b.color || a.comment != b.comment || a.paletteCode != b.paletteCode) {
            return cue + "its name or colour";
        }
        if (a.bareSeabassEntry != b.bareSeabassEntry || a.guessedRateOf != b.guessedRateOf) {
            return cue + "what is known of it";
        }
    }
    return {};
}

std::string rowsDiffer(const Track &is, const Track &wanted)
{
    if (const std::string cues = cuesDiffer(is.cues, wanted.cues); !cues.empty()) {
        return cues;
    }
    if (is.datCues.has_value() != wanted.datCues.has_value()) {
        return "the older list, there or not";
    }
    if (is.datCues) {
        if (const std::string cues = cuesDiffer(*is.datCues, *wanted.datCues); !cues.empty()) {
            return "the older list: " + cues;
        }
    }
    const auto differs = [](double a, double b) { return std::abs(a - b) > 0.001; };
    if (is.sourceId != wanted.sourceId || is.format != wanted.format || is.filePath != wanted.filePath
        || is.title != wanted.title || is.artist != wanted.artist || is.analysisFile != wanted.analysisFile
        || is.playlists.size() != wanted.playlists.size()) {
        return "the track itself";
    }
    if (is.datCuesFile != wanted.datCuesFile || is.cueLists != wanted.cueLists || is.cuesDamaged != wanted.cuesDamaged
        || is.cueFileMissing != wanted.cueFileMissing) {
        return "what is known of its analysis file";
    }
    if (is.cueRateUnverified != wanted.cueRateUnverified
        || is.engineCuesOnRekordboxTimeline != wanted.engineCuesOnRekordboxTimeline
        || differs(is.engineCueWriteShiftMs, wanted.engineCueWriteShiftMs)
        || differs(is.cueTimelineShiftMs, wanted.cueTimelineShiftMs)) {
        return "its timeline";
    }
    // An Engine row's edit time is not read again, and is not the old one.
    if (is.metadataModifiedAt != (wanted.format == "engine" ? 0 : wanted.metadataModifiedAt)) {
        return "when it was edited";
    }
    return {};
}

void testRowsAgain()
{
    const Stick stick = copyStick("pads_rows_again");
    Page page(stick, Lame);
    const std::vector<QString> formats{Rekordbox, OneLibrary, Engine};
    std::vector<std::vector<Track>> before;
    for (const QString &format : formats) {
        before.push_back(listed(stick, format));
        // The app's cache holds the library too, as Browse left it.
        LibraryCatalogCache::instance().tracksFor(format.toStdString(), stick.library(format).toStdString(),
                                                  LibraryCatalogCache::Detail::Cues);
    }
    check(page.pads.setAt(6, PressedMs) && page.pads.clear(1), "a pad set, one cleared");
    page.show(Lavc);
    page.ready();
    check(page.pads.clear(1), "one cleared on another track");
    save(page.session, 3, "all three");
    settle();

    for (std::size_t i = 0; i < formats.size(); ++i) {
        const std::string format = formats[i].toStdString();
        const std::string path = stick.library(formats[i]).toStdString();
        const std::vector<Track> after = listed(stick, formats[i]);
        const auto readAgain = [&](std::vector<Track> rows, const std::string &what) {
            try {
                LibraryCatalogCache::readCuesAgain(format, path, rows, seabass::application::CancellationToken());
            } catch (const std::exception &e) {
                check(false, format + ", " + what + ": " + e.what());
            }
            return rows;
        };
        // The two saved, as Browse asks for them.
        for (const std::string &file : {Lame, Lavc}) {
            const Track &old = rowIn(before[i], file);
            const Track &now = rowIn(after, file);
            check(!cuesDiffer(old.cues, now.cues).empty(), format + ": the save changed the cues of " + file);
            const std::string differs = rowsDiffer(readAgain({old}, file).front(), now);
            check(differs.empty(), format + ": " + file + " as a whole read has it" + (differs.empty() ? "" : ": " + differs));
        }
        // And every other row: with other cues, with none, never analysed.
        std::vector<Track> rows;
        std::vector<const Track *> wanted;
        std::size_t without = 0;
        check(before[i].size() == after.size(), format + ": the same rows");
        for (std::size_t row = 0; row < after.size(); ++row) {
            if (!after[row].cuesDamaged && !after[row].filePath.empty()) {
                rows.push_back(before[i][row]);
                wanted.push_back(&after[row]);
                without += after[row].cues.empty() ? 1 : 0;
            }
        }
        check(without > 0 && without < rows.size(), format + ": " + std::to_string(rows.size()) + " rows, "
                                                        + std::to_string(without) + " of them without cues");
        rows = readAgain(std::move(rows), "all of them");
        for (std::size_t row = 0; row < rows.size(); ++row) {
            const std::string differs = rowsDiffer(rows[row], *wanted[row]);
            if (!differs.empty()) {
                check(false, format + ": " + wanted[row]->title + " as a whole read has it: " + differs);
            }
        }
        // The next visit reads the stick, not what was held before the save.
        const auto held = LibraryCatalogCache::instance().tracksFor(format, path, LibraryCatalogCache::Detail::Cues);
        check(cuesDiffer(rowIn(held, Lame).cues, rowIn(after, Lame).cues).empty(), format + ": the next scan has them as well");
    }
}

void testRowsRefused()
{
    const Stick stick = copyStick("pads_rows_refused");
    const auto refused = [&stick](const QString &format, Track row, const std::string &what,
                                  seabass::application::CancellationToken cancel = {}) {
        std::vector<Track> rows{std::move(row)};
        std::string why;
        try {
            LibraryCatalogCache::readCuesAgain(format.toStdString(), stick.library(format).toStdString(), rows, cancel);
        } catch (const std::exception &e) {
            why = e.what();
        }
        check(!why.empty(), format.toStdString() + ", " + what + ": refused: " + why);
    };
    const Track device = rowIn(listed(stick, Rekordbox), Lame);
    const Track one = rowIn(listed(stick, OneLibrary), Lame);
    const Track engine = rowIn(listed(stick, Engine), Lame);

    for (const auto &[format, row] : {std::pair{Rekordbox, device}, std::pair{Engine, engine}}) {
        Track gone = row;
        gone.sourceId = "987654";
        refused(format, gone, "a row that is not there");
    }
    Track other = engine;
    other.filePath = engine.filePath + ".other";
    refused(Engine, other, "a row that is another file's now");
    for (const auto &[format, row] : {std::pair{Rekordbox, device}, std::pair{OneLibrary, one}, std::pair{Engine, engine}}) {
        seabass::application::CancellationToken cancel;
        cancel.cancel();
        refused(format, row, "a cancelled read", cancel);
    }

    // Its analysis path in export.pdb does not read (#569): no file to read
    // the cues from, which is not a track without cues.
    {
        const fs::path pdb = pathFromUtf8(stick.pioneer().toStdString()) / "rekordbox" / "export.pdb";
        const std::string whole = bytesOf(pdb);
        std::string damaged = whole;
        const auto at = damaged.find(device.analysisFile);
        check(at != std::string::npos && at > 0 && damaged.find(device.analysisFile, at + 1) == std::string::npos,
              "one row names the analysis file");
        // A long text, shorter than its own header.
        damaged.replace(at - 1, 3, std::string("\x40\x01\0", 3));
        putBytes(pdb, damaged);
        const Track unread = rowIn(listed(stick, Rekordbox), Lame);
        check(unread.cuesDamaged && unread.analysisFile.empty(), "a whole read calls its cues damaged");
        refused(Rekordbox, unread, "an analysis path that does not read");
        putBytes(pdb, whole);
    }

    // The analysis files of the track, first cut short and then gone.
    const fs::path dat = stick.root / pathFromUtf8(device.analysisFile.substr(1));
    std::size_t files = 0;
    for (const char *suffix : {".DAT", ".EXT"}) {
        const fs::path file = fs::path(dat).replace_extension(suffix);
        if (fs::exists(file)) {
            const std::string whole = bytesOf(file);
            putBytes(file, whole.substr(0, whole.size() / 2));
            ++files;
        }
    }
    check(files == 2, "both analysis files");
    check(rowIn(listed(stick, Rekordbox), Lame).cuesDamaged, "a whole read calls them damaged");
    refused(Rekordbox, device, "damaged cues");
    refused(OneLibrary, one, "damaged cues");
    for (const char *suffix : {".DAT", ".EXT"}) {
        fs::remove(fs::path(dat).replace_extension(suffix));
    }
    refused(Rekordbox, device, "its analysis files gone");
    refused(OneLibrary, one, "its analysis files gone");
}

// Two files whose names differ only in capitals (#479): the pads of the one
// are not shown for the other, and each keeps its own unsaved change.
void testTwins()
{
    const Stick stick = copyStick("cue_pads_twins");
    Page page(stick, Lame);
    const QString file = rowOf(stick, Rekordbox, Lame).file;
    const fs::path twin = pathFromUtf8(file.toStdString()).parent_path() / "beats-D-LAME-44100.mp3";
    if (fs::exists(twin)) {
        std::cout << "SKIPPED on a disk that takes capitals for the same letters\n";
        return;
    }
    std::ofstream(twin, std::ios::binary) << "another file";
    const QString other = QString::fromStdString(pathToUtf8(twin));

    check(page.pads.setAt(6, PressedMs), "pad 6 set: " + page.pads.message().toStdString());
    check(page.pads.hasUnsaved(file) && !page.pads.hasUnsaved(other), "unsaved on the one, not on the other");
    check(page.session->stage(std::make_unique<seabass::gui::CuePadChange>(
              stick.pioneer(), stick.engine(), other.toStdString(), "Other",
              seabass::gui::PadEdit{seabass::gui::PadEdit::Kind::Set, 6, 1000.0, {}, {}}, seabass::gui::TrackRows{},
              seabass::gui::PadHeld{})),
          "the other's pad 6 staged");
    check(page.session->pendingCount() == 2 && page.pads.hasUnsaved(file) && page.pads.hasUnsaved(other), "two changes");
    check(page.pads.takeBackOn(other, 6) && page.session->pendingCount() == 1 && page.pads.hasUnsaved(file)
              && !page.pads.hasUnsaved(other),
          "the other's taken back, this one's stays");

    page.pads.showTrack(Rekordbox, stick.pioneer(), QString(), other, QStringLiteral("Other"));
    checkIs(page.pads.state(), QStringLiteral("reading"), "the one's pads are not shown for the other: read again");
    checkComes([&] { return page.pads.state() != QLatin1String("reading"); }, "the other is read");
}

// A pad with a hot cue and a loop, as a Sync of Engine's separate lists
// leaves it (#516): said on the pad, the loop moved to the first pad free in
// every library, and with none free only the two others offered.
void testPairs()
{
    const Stick stick = copyStick("cue_pads_pairs");
    CuePoint loop = hot(1, 9000, "Loop 1");
    loop.isLoop = true;
    loop.loopEndMs = 11000;
    CuePoint engineLoop = loop;
    writeCues(stick, Lame, {hot(1, 7000, "Drop"), loop, hot(3, 8000, "Bass")},
              std::vector<CuePoint>{hot(1, 7000, "Drop"), engineLoop});
    // writeCues() leaves OneLibrary's cue table as the fixture has it, with
    // rows on pads the analysis file does not hold, and a pad with a row is
    // not free: the table goes, so only the cues above take pads.
    const std::string content = rowOf(stick, OneLibrary, Lame).id.toStdString();
    seabass::testing::execOnOneLibrary(pathToUtf8(stick.root),
                                       "DELETE FROM hotCueBankList_cue WHERE cue_id IN (SELECT cue_id FROM cue WHERE content_id = "
                                           + content + ")");
    seabass::testing::execOnOneLibrary(pathToUtf8(stick.root), "DELETE FROM cue WHERE content_id = " + content);
    Page page(stick, Lame);
    QVariantMap one = page.pad(1);
    check(one.value("pair").toBool(), "pad 1 holds a hot cue and a loop");
    checkIs(one.value("pairText").toString(),
            QStringLiteral("pad 1 holds a hot cue at 0:07.0 and a loop at 0:09.0, and a player shows only one of them."),
            "said in words");
    // Pads 1 and 3 are taken in rekordbox's libraries, 1 in Engine.
    check(one.value("loopTo").toInt() == 2, "the first pad free everywhere is 2, not " + one.value("loopTo").toString().toStdString());
    check(one.value("canSplit").toBool() && one.value("noFreeText").toString().isEmpty(), "it can be separated");
    for (const char *choice : {"moveLoopRefusal", "keepHotRefusal", "keepLoopRefusal"}) {
        check(one.contains(QString::fromLatin1(choice)) && one.value(QString::fromLatin1(choice)).toString().isEmpty(),
              std::string(choice) + ": each choice offered");
    }
    // Engine's loop is in the list of libraries too.
    check(one.value("libraries").toStringList().filter(QStringLiteral("Engine DJ: 0:07.000, loop at 0:09.000")).size() == 1,
          "Engine's loop is said: " + one.value("libraries").toStringList().join(" | ").toStdString());
    check(!one.value("canEdit").toBool() && one.value("refusal").toString().contains("Move the loop to a free pad"),
          "its other edits wait: " + one.value("refusal").toString().toStdString());
    check(!page.pads.moveTo(1, PressedMs) && page.pads.message().contains("holds a hot cue at 0:07.0 and a loop"),
          "Move Here is refused and says why: " + page.pads.message().toStdString());

    check(page.pads.moveLoop(1), "the loop moved: " + page.pads.message().toStdString());
    check(page.session->pendingCount() == 1 && page.unsaved(1), "one change, on pad 1");
    checkIs(page.pad(1).value("change").toString(), QStringLiteral("Move the loop on pad 1 of \"title\" to pad 2"), "in words");
    check(!page.pad(1).value("canSplit").toBool(), "not offered twice");
    checkIs(page.state(2), QStringLiteral("loop"), "pad 2 shows the loop coming");
    check(!page.pad(2).value("canEdit").toBool() && page.pad(2).value("refusal").toString().contains("the loop of pad 1 goes here"),
          "pad 2 waits for the save");
    check(!page.pads.setAt(2, PressedMs) && page.pads.message().contains("the loop of pad 1 goes here"), "nothing set on pad 2");
    check(!page.pads.keepLoop(1) && page.pads.message().contains("not saved yet"), "nor another choice on pad 1");

    save(page.session, 1, "the loop moved");
    page.ready();
    check(!page.pad(1).value("pair").toBool(), "pad 1 holds one cue");
    checkIs(page.state(1), QStringLiteral("taken"), "the hot cue on pad 1");
    checkIs(page.state(2), QStringLiteral("loop"), "the loop on pad 2");
    for (const QString &format : {Rekordbox, OneLibrary}) {
        const auto lists = seabass::infrastructure::rekordbox::hotCuePadOf(stick.pioneer().toStdString(),
                                                                           rowOf(stick, format, Lame).analysis, 2);
        check(lists && lists->newer && lists->newer->isLoop && lists->older && lists->older->isLoop,
              format.toStdString() + ": the loop on pad 2 for newer and older players");
    }
    {
        // Closed again before the next save: on Windows a save waits for
        // whoever has Engine's database open.
        const auto track = djinterop::engine::load_database(stick.engine().toStdString())
                               .track_by_id(rowOf(stick, Engine, Lame).id.toLongLong());
        const auto loops = track->loops();
        check(loops.size() >= 2 && !loops[0] && loops[1], "Engine's loop is on pad 2");
    }

    // Every other pad taken somewhere: nothing to move to.
    std::vector<CuePoint> full{hot(1, 7000, "Drop"), loop};
    for (int pad = 2; pad <= 8; ++pad) {
        full.push_back(hot(pad, 7000 + 500 * pad));
    }
    writeCues(stick, Lame, full, std::vector<CuePoint>{hot(1, 7000, "Drop"), engineLoop});
    page.show(Lavc);
    page.ready();
    page.show(Lame);
    page.ready();
    one = page.pad(1);
    check(one.value("pair").toBool() && one.value("canSplit").toBool() && one.value("loopTo").toInt() == 0,
          "no free pad: the two others only");
    check(one.value("noFreeText").toString().contains("every other pad holds a cue point")
              && one.value("noFreeText").toString().contains("clear the hot cue on pads 2, 3, 4, 5, 6, 7 or 8 here"),
          "and a line says why, and which pads can be cleared: " + one.value("noFreeText").toString().toStdString());
    check(!page.pads.moveLoop(1) && page.pads.message().contains("no other pad is free"), "Move is refused");
    check(page.pads.keepHotCue(1), "keep the hot cue: " + page.pads.message().toStdString());
    save(page.session, 1, "the hot cue kept");
    page.ready();
    check(!page.pad(1).value("pair").toBool(), "no pair any more");

    // Pad 8 taken only by a loop in Engine: it looks free in the bar, and
    // the line says where it is cleared.
    CuePoint engineEight = hot(8, 20000, "");
    engineEight.isLoop = true;
    engineEight.loopEndMs = 21000;
    std::vector<CuePoint> seven{hot(1, 7000, "Drop"), loop};
    for (int pad = 2; pad <= 7; ++pad) {
        seven.push_back(hot(pad, 7000 + 500 * pad));
    }
    writeCues(stick, Lame, seven, std::vector<CuePoint>{hot(1, 7000, "Drop"), engineLoop, engineEight});
    page.show(Lavc);
    page.ready();
    page.show(Lame);
    page.ready();
    one = page.pad(1);
    check(one.value("loopTo").toInt() == 0 && one.value("noFreeText").toString().contains("Pad 8 holds only a loop in Engine DJ"),
          "an Engine loop alone is named: " + one.value("noFreeText").toString().toStdString());

    // Engine with hot cue 1 and no loop 1: keeping only the loop is not
    // offered, and the panel says why.
    writeCues(stick, Lame, {hot(1, 7000, "Drop"), loop, hot(3, 8000, "Bass")}, std::vector<CuePoint>{hot(1, 7000, "Drop")});
    page.show(Lavc);
    page.ready();
    page.show(Lame);
    page.ready();
    one = page.pad(1);
    check(one.value("pair").toBool() && one.value("keepLoopRefusal").toString().contains("Engine DJ has only the hot cue on pad 1")
              && one.value("keepHotRefusal").toString().isEmpty() && one.value("moveLoopRefusal").toString().isEmpty(),
          "Engine without the loop: keep the loop not offered: " + one.value("keepLoopRefusal").toString().toStdString());
    check(!page.pads.keepLoop(1) && page.pads.message().contains("Engine DJ has only the hot cue on pad 1"),
          "and refused: " + page.pads.message().toStdString());
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    const std::vector<std::pair<std::string, void (*)()>> cases{
        {"staged-then-saved", testStagedThenSaved}, {"merged", testMerged}, {"apart", testLibrariesApart}, {"left-alone", testLeftAlone},
        {"failed-save", testFailedSave}, {"between-edits", testBetweenEdits}, {"refusals", testRefusals},
        {"damaged", testDamaged}, {"late", testLate}, {"mp3-setting", testMp3Setting}, {"add-cue", testAddCue},
        {"player", testPlayer}, {"stick-gone", testStickGone},
        {"details", testDetails}, {"rows-again", testRowsAgain}, {"rows-refused", testRowsRefused},
        {"twins", testTwins}, {"pairs", testPairs}};
    if (argc < 3) {
        std::cerr << "usage: cue_pad_controller_test FIXTURE_DIR CASE\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    std::cout << std::unitbuf;
    g_fixture = pathFromUtf8(argv[1]);
    const std::string which = argv[2];
    const fs::path scratch = testing::scratchRoot() / ("cue_pad_controller_" + which);
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);
    for (const auto &[name, run] : cases) {
        if (name == which) {
            run();
            std::cout << "PASS " << which << "\n";
            return 0;
        }
    }
    std::cerr << "unknown case " << which << "\n";
    return 2;
}
