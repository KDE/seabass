// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// RecordingsController (gui/recordings_controller.hpp) against a planted
// stick in scratch: the hub's quick summary, the listing with durations,
// a delete run end to end through the worker, the summary it reports,
// and the stick's operation log. What the summary claims is
// checked against the filesystem here.

#include <QCoreApplication>
#include <QSignalSpy>
#include <QStringList>

#include <atomic>
#include <cassert>
#include <chrono>
#include <thread>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>

#include "gui/keep_recording_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/recordings_controller.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/stick_events.hpp"
#include "infrastructure/local/local_keep_recording_files.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "nothing_else_running.hpp"
#include "progress_wait.hpp"
#include "scratch_path.hpp"

using seabass::gui::KeepRecordingController;
using seabass::gui::KeepRecordingParts;
using seabass::gui::RecordingsController;
using seabass::gui::pathToQString;
using seabass::tests::holdUntil;
using seabass::tests::waitUntil;
namespace fs = std::filesystem;

namespace
{

std::string wav(std::uint32_t frames, char fill)
{
    const std::uint32_t data = frames * 4;
    std::string out = "RIFF";
    auto put32 = [&out](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            out.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
        }
    };
    auto put16 = [&out](std::uint16_t v) {
        out.push_back(static_cast<char>(v & 0xff));
        out.push_back(static_cast<char>(v >> 8));
    };
    put32(36 + data);
    out += "WAVEfmt ";
    put32(16);
    put16(1);
    put16(2);
    put32(44100);
    put32(44100 * 4);
    put16(4);
    put16(16);
    out += "data";
    put32(data);
    return out + std::string(data, fill);
}

void write(const fs::path &path, const std::string &bytes)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << bytes;
}

std::string read(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

bool waitFor(QSignalSpy &spy, int count)
{
    return waitUntil([&] { return spy.count() >= count; });
}

// An encoder held until the test lets it go (or the job is cancelled),
// which then writes a stand-in FLAC: a keep that runs as long as the test
// needs it to.
class HeldEncoder : public seabass::application::RecordingEncoder
{
public:
    explicit HeldEncoder(std::atomic<bool> *release) : m_release(release) {}
    seabass::application::RecordingEncodeResult encode(const std::string &, const std::string &flacPath,
                                                       const seabass::application::RecordingEncodeOptions &options) override
    {
        seabass::application::RecordingEncodeResult result;
        holdUntil("a keep's encoder", [&] { return m_release->load() || options.cancel.cancelled(); });
        if (!m_release->load()) {
            result.cancelled = true;
            return result;
        }
        // Left unplaced, as the keep job asks: under a temporary name.
        const std::string temp = flacPath + ".0000000000000000.seabass-encode-tmp";
        write(seabass::pathFromUtf8(temp), "fLaC stand-in");
        result.encoded = true;
        result.unplaced.path = temp;
        result.unplaced.size = 13;
        return result;
    }
    seabass::application::RecordingPlaceResult placeVerified(const seabass::application::VerifiedFlac &file,
                                                             const std::string &flacPath) override
    {
        seabass::application::RecordingPlaceResult result;
        std::error_code ec;
        std::filesystem::rename(seabass::pathFromUtf8(file.path), seabass::pathFromUtf8(flacPath), ec);
        result.placed = !ec;
        result.error = ec.message();
        return result;
    }

private:
    std::atomic<bool> *m_release;
};

class NoCovers : public seabass::application::CoverArtPreparer
{
public:
    seabass::application::CoverArtResult prepare(const std::string &) override { return {std::nullopt, "no covers here"}; }
};

class PassingTags : public seabass::application::RecordingTagWriter
{
public:
    seabass::application::RecordingTagWriteResult tagInPlace(const seabass::application::VerifiedFlac &file,
                                                             const seabass::application::RecordingTags &) override
    {
        return {true, {}, file};
    }
};

void processFor(int ms)
{
    waitUntil([] { return false; }, ms);
}

void tick(RecordingsController &controller, const QStringList &names)
{
    auto *model = controller.recordings();
    for (int i = 0; i < model->rowCount(); ++i) {
        const QString name = model->data(model->index(i), seabass::gui::RecordingListModel::FileNameRole).toString();
        controller.setIncluded(i, names.contains(name));
    }
}

// A delete cut short by a pulled stick before it deleted anything runs
// again once that very stick is back (#232): from a fresh listing, on
// what the user ticked and is still there. While `pulled`, the stick
// answers no volume, so every recording is Vanished, as on a pulled stick.
// One that had deleted something runs nothing by itself: back and clean it
// offers "Carry on", which lists again with what is left of the ticked
// ones ticked, and deletes nothing until pressed (class B). Back with
// problems, nothing runs and the page says what the check found.
void pulledDeleteRunsAgain(const fs::path &scratch)
{
    using seabass::gui::EditSessionRegistry;
    const fs::path stick = scratch / "PULLED";
    const fs::path engine = stick / "Engine Library";
    fs::create_directories(engine / "Database2");
    const QString root = pathToQString(stick);
    EditSessionRegistry::setStickIdentityProbeForTesting(
        [](const QString &) { return EditSessionRegistry::ProbedIdentity{QStringLiteral("one"), true}; });
    QStringList toasts;
    QObject listening;
    QObject::connect(EditSessionRegistry::instance(), &EditSessionRegistry::taskRunsAgain, &listening,
                     [&toasts](const QString &message) { toasts << message; });
    std::atomic<bool> pulled{false};
    std::atomic<int> attempts{0};
    // After `deleteFirst` files of the first run the stick goes.
    std::atomic<int> deleteFirst{0};
    // The stick goes once a round: the re-run must not pull it again.
    std::atomic<bool> pullArmed{false};
    seabass::application::RecordingDeleteHooks hooks;
    hooks.beforeDelete = [&](const fs::path &) {
        if (++attempts > deleteFirst && pullArmed.exchange(false)) {
            pulled = true;
            QMetaObject::invokeMethod(
                qApp, [root] { seabass::gui::StickEvents::instance().announceStickGone(root); }, Qt::QueuedConnection);
        }
    };
    hooks.volumeIdOf = [&pulled](const fs::path &) -> std::optional<std::uint64_t> {
        if (pulled) {
            return std::nullopt;
        }
        return 7;
    };
    RecordingsController::setDeleteHooksForTesting(hooks);

    struct Way {
        QString back;
        int deleteFirst;
        const char *what;
        bool bothGone = false;
        bool problems = false;
    };
    for (const Way way : {Way{QStringLiteral("one"), 0, "pulled delete, the same stick back: "},
                          Way{QStringLiteral("two"), 0, "pulled delete, another stick back: "},
                          Way{QStringLiteral("one"), 1, "pulled delete after one went: "},
                          Way{QStringLiteral("one"), 0, "pulled delete, both gone while away: ", true},
                          Way{QStringLiteral("one"), 0, "pulled delete, back with problems: ", false, true},
                          Way{QStringLiteral("one"), 1, "pulled delete after one went, back with problems: ", false, true}}) {
        const std::string what = way.what;
        for (const char *name : {"R1.wav", "R2.wav", "R3.wav"}) {
            write(stick / "Sessions" / name, wav(1000, name[1]));
        }
        toasts.clear();
        pulled = false;
        pullArmed = true;
        attempts = 0;
        deleteFirst = way.deleteFirst;
        RecordingsController controller;
        controller.rerunForTesting().watchForTesting().setCheck([&way](const std::string &, const std::string &) {
            return way.problems ? std::vector<std::string>{"the Engine database is damaged"} : std::vector<std::string>{};
        });
        controller.load(QStringLiteral("PULLED"), QString(), pathToQString(engine));
        assert(waitUntil([&] { return controller.listed() && !controller.busy(); }));
        assert(controller.recordingCount() == 3);
        tick(controller, {QStringLiteral("R1.wav"), QStringLiteral("R2.wav")});
        assert(controller.selectedCount() == 2);
        controller.deleteSelected();
        assert(waitUntil([&] { return !controller.busy() && pulled; }));
        processFor(50);
        if (way.deleteFirst > 0) {
            assert(!fs::exists(stick / "Sessions" / "R1.wav"));
            assert(controller.rerunForTesting().waiting() && !controller.canCarryOn());
            std::cout << "ok: " << what << "it had deleted something: it waits, Carry on not offered yet\n";
            pulled = false;
            const int attemptsBefore = attempts;
            seabass::gui::StickEvents::instance().announceStickBack(root, QStringLiteral("hardware"), way.back);
            waitUntil([&] { return controller.canCarryOn() || !controller.errorMessage().isEmpty(); });
            processFor(100);
            assert(attempts == attemptsBefore && toasts.isEmpty() && fs::exists(stick / "Sessions" / "R2.wav"));
            assert(!controller.rerunForTesting().waiting());
            if (way.problems) {
                assert(!controller.canCarryOn());
                assert(controller.errorMessage().contains(QStringLiteral("the Engine database is damaged")));
                assert(controller.errorMessage().contains(QStringLiteral("Check and Repair")));
                std::cout << "ok: " << what << "nothing runs, the page says what was found\n";
                continue;
            }
            assert(controller.canCarryOn());
            std::cout << "ok: " << what << "back and clean, nothing runs by itself, Carry on offered\n";
            controller.carryOn();
            assert(waitUntil([&] { return controller.listed() && !controller.busy(); }));
            processFor(100);
            assert(!controller.canCarryOn() && attempts == attemptsBefore);
            assert(controller.recordingCount() == 2 && controller.selectedCount() == 1);
            assert(controller.selectedPaths() == QStringList{pathToQString(stick / "Sessions" / "R2.wav")});
            std::cout << "ok: " << what << "Carry on lists again, ticks what is left, deletes nothing\n";
            continue;
        }
        assert(fs::exists(stick / "Sessions" / "R1.wav") && fs::exists(stick / "Sessions" / "R2.wav"));
        assert(controller.rerunForTesting().waiting());
        std::cout << "ok: " << what << "it waits for the stick\n";
        // While it was away, one of the two went another way.
        fs::remove(stick / "Sessions" / "R2.wav");
        if (way.bothGone) {
            fs::remove(stick / "Sessions" / "R1.wav");
        }
        pulled = false;
        const int attemptsBefore = attempts;
        seabass::gui::StickEvents::instance().announceStickBack(root, QStringLiteral("hardware"), way.back);
        // Where nothing may run again the time runs out, so it is short there.
        const bool runsAgain = way.back == QStringLiteral("one") && !way.bothGone && !way.problems;
        waitUntil([&] { return attempts > attemptsBefore && !controller.busy(); },
                  runsAgain ? seabass::tests::HangLimitMs : 3000);
        processFor(100);
        if (way.problems) {
            assert(attempts == attemptsBefore && toasts.isEmpty() && fs::exists(stick / "Sessions" / "R1.wav"));
            assert(!controller.rerunForTesting().waiting() && !controller.canCarryOn());
            assert(controller.errorMessage().contains(QStringLiteral("the Engine database is damaged"))
                   && controller.errorMessage().contains(QStringLiteral("Check and Repair")));
            std::cout << "ok: " << what << "nothing runs, the page says what was found\n";
        } else if (way.bothGone) {
            // The listing runs again, but nothing ticked is left: no delete
            // starts, so the toast that says it runs again is never said.
            assert(attempts == attemptsBefore);
            assert(toasts.isEmpty());
            assert(!controller.rerunForTesting().waiting());
            std::cout << "ok: " << what << "nothing left to delete, no toast\n";
        } else if (way.back == QStringLiteral("one")) {
            assert(attempts == attemptsBefore + 1);
            assert(!fs::exists(stick / "Sessions" / "R1.wav"));
            assert(fs::exists(stick / "Sessions" / "R3.wav"));
            assert(controller.errorMessage().isEmpty());
            assert(toasts.size() == 1 && toasts.front().contains(QStringLiteral("Deleting recordings")));
            assert(!controller.rerunForTesting().waiting());
            std::cout << "ok: " << what << "it lists again and deletes only what was ticked and is still there\n";
        } else {
            assert(attempts == attemptsBefore);
            assert(fs::exists(stick / "Sessions" / "R1.wav"));
            assert(toasts.isEmpty() && controller.rerunForTesting().waiting());
            std::cout << "ok: " << what << "nothing runs, it still waits for its own\n";
        }
    }
    // #632: while the stick was away another recording got the ticked one's
    // name. The run that follows by itself leaves it alone and says so.
    {
        for (const char *name : {"R1.wav", "R2.wav", "R3.wav"}) {
            write(stick / "Sessions" / name, wav(1000, name[1]));
        }
        pulled = false;
        pullArmed = true;
        attempts = 0;
        deleteFirst = 0;
        RecordingsController controller;
        controller.rerunForTesting().watchForTesting().setCheck(
            [](const std::string &, const std::string &) { return std::vector<std::string>{}; });
        controller.load(QStringLiteral("PULLED"), QString(), pathToQString(engine));
        assert(waitUntil([&] { return controller.listed() && !controller.busy(); }));
        tick(controller, {QStringLiteral("R1.wav")});
        QSignalSpy finished(&controller, &RecordingsController::finished);
        controller.deleteSelected();
        assert(waitUntil([&] { return !controller.busy() && pulled; }));
        assert(waitUntil([&] { return controller.rerunForTesting().waiting(); }));
        write(stick / "Sessions" / "R1.wav", wav(1500, 'n'));
        finished.clear();
        pulled = false;
        seabass::gui::StickEvents::instance().announceStickBack(root, QStringLiteral("hardware"), QStringLiteral("one"));
        assert(waitFor(finished, 1));
        const QVariantMap said = finished.takeFirst().at(0).toMap();
        assert(said.value("written").toInt() == 0);
        assert(said.value("warning").toString().contains(QStringLiteral("left alone")));
        assert(fs::exists(stick / "Sessions" / "R1.wav"));
        waitUntil([&] { return !controller.busy(); });
        std::cout << "ok: pulled delete, another recording under that name: it stays, and is said\n";
    }
    RecordingsController::setDeleteHooksForTesting({});
    EditSessionRegistry::setStickIdentityProbeForTesting({});
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path scratch = seabass::testing::scratchRoot() / "recordings_controller_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    const fs::path stick = scratch / "STICK";
    const fs::path engine = stick / "Engine Library";
    fs::create_directories(engine / "Database2");
    const std::string one = wav(44100 * 3, 'a');  // three seconds
    const std::string two = wav(44100 * 2, 'b');
    write(stick / "Sessions" / "Session-0001.wav", one);
    write(stick / "PIONEER REC" / "REC001.WAV", two);
    write(stick / "Sessions" / "notes.txt", "not mine");
    write(stick / "Contents" / "Track.wav", wav(100, 'c'));

    RecordingsController controller;

    // The hub's summary: counts and sources, no durations.
    const QVariantMap summary = controller.summarize(QString(), pathToQString(engine));
    assert(summary.value("count").toInt() == 2);
    assert(static_cast<std::uint64_t>(summary.value("bytes").toDouble()) == one.size() + two.size());
    assert(summary.value("sources").toStringList() == (QStringList{"engine", "pioneer"}));
    assert(summary.value("unreadable").toBool() == false);
    std::cout << "ok: summary counts two recordings from Engine OS and a Pioneer deck\n";

    // The listing, on the worker. Nothing starts ticked.
    QSignalSpy listed(&controller, &RecordingsController::listingChanged);
    controller.load(QStringLiteral("STICK"), QString(), pathToQString(engine));
    assert(waitFor(listed, 1));
    assert(controller.listed());
    assert(controller.recordingCount() == 2);
    assert(controller.selectedCount() == 0);
    assert(controller.selectedBytes() == 0);
    assert(static_cast<std::uint64_t>(controller.totalBytes()) == one.size() + two.size());
    assert(controller.stickTotalBytes() > 0);
    assert(controller.stickFreeBytes() > 0);
    assert(controller.leftAlone().size() == 1);
    auto *model = controller.recordings();
#if defined(SEABASS_HAVE_TAGLIB)
    // TagLib is linked into this test exactly when the app has it.
    bool sawThreeSeconds = false;
    for (int i = 0; i < model->rowCount(); ++i) {
        const double seconds = model->data(model->index(i), seabass::gui::RecordingListModel::DurationSecondsRole).toDouble();
        sawThreeSeconds = sawThreeSeconds || (seconds > 2.9 && seconds < 3.1);
    }
    assert(sawThreeSeconds);
#endif
    std::cout << "ok: the listing names both, ticks none, leaves notes.txt alone, and reads a length\n";

    // Nothing ticked: nothing to delete, nothing starts.
    controller.deleteSelected();
    assert(!controller.working());

    // Tick one; the other must survive.
    int sessionRow = -1;
    for (int i = 0; i < model->rowCount(); ++i) {
        if (model->data(model->index(i), seabass::gui::RecordingListModel::FileNameRole).toString() == "Session-0001.wav") {
            sessionRow = i;
        }
    }
    assert(sessionRow >= 0);
    controller.setIncluded(sessionRow, true);
    assert(controller.selectedCount() == 1);
    assert(static_cast<std::uint64_t>(controller.selectedBytes()) == one.size());

    QSignalSpy finished(&controller, &RecordingsController::finished);
    QSignalSpy progress(&controller, &RecordingsController::progressChanged);
    controller.deleteSelected();
    assert(controller.working());
    assert(waitFor(finished, 1));
    const QVariantMap result = finished.takeFirst().at(0).toMap();
    assert(result.value("error").toString().isEmpty());
    assert(result.value("written").toInt() == 1);
    assert(result.value("total").toInt() == 1);
    assert(result.value("unit").toString() == "recordings");
    assert(result.value("verb").toString() == "deleted");
    assert(result.value("cancelled").toBool() == false);
    assert(result.value("warning").toString().isEmpty());
    assert(progress.count() > 1);
    // The claims, asked of the filesystem.
    assert(!fs::exists(stick / "Sessions" / "Session-0001.wav"));
    assert(read(stick / "PIONEER REC" / "REC001.WAV") == two);  // not ticked, not touched
    assert(fs::exists(stick / "Sessions" / "notes.txt"));
    assert(fs::exists(stick / "Contents" / "Track.wav"));
    assert(fs::is_directory(stick / "Sessions"));
    // The stick's own log says what happened.
    const std::string log = read(seabass::infrastructure::paths::stickOperationLog(stick));
    assert(log.find("recordings: permanently deleted") != std::string::npos);
    assert(log.find("Session-0001.wav") != std::string::npos);
    std::cout << "ok: the ticked recording is deleted, the other stays; the summary matches the stick\n";

    // After the run the list is read again from the stick.
    assert(waitFor(listed, 2));
    assert(!controller.busy());
    assert(controller.recordingCount() == 1);
    std::cout << "ok: the list is read again after the run\n";

    // Another recording took the listed one's name while the page was open:
    // it stays, and the end of the run says so (#632).
    {
        RecordingsController page;
        QSignalSpy pageListed(&page, &RecordingsController::listingChanged);
        page.load(QStringLiteral("STICK"), QString(), pathToQString(engine));
        assert(waitFor(pageListed, 1));
        assert(page.recordingCount() == 1);
        page.setIncluded(0, true);
        const std::string other = two + "and more";
        write(stick / "PIONEER REC" / "REC001.WAV", other);
        QSignalSpy pageFinished(&page, &RecordingsController::finished);
        page.deleteSelected();
        assert(waitFor(pageFinished, 1));
        const QVariantMap said = pageFinished.takeFirst().at(0).toMap();
        assert(said.value("written").toInt() == 0);
        assert(said.value("warning").toString().contains(QStringLiteral("left alone")));
        assert(read(stick / "PIONEER REC" / "REC001.WAV") == other);
        assert(waitFor(pageListed, 2));
        write(stick / "PIONEER REC" / "REC001.WAV", two);
        std::cout << "ok: another recording under a listed name stays, and the page says so\n";
    }

    // Cancelled mid-run: the worker is held inside the first delete until
    // the cancel has been asked for, so the answer does not depend on
    // timing. The file in flight finishes, the rest stay.
    {
        for (const char *name : {"C1.wav", "C2.wav", "C3.wav"}) {
            write(stick / "Sessions" / name, wav(1000, name[1]));
        }
        std::atomic<bool> release{false};
        seabass::application::RecordingDeleteHooks hooks;
        hooks.beforeDelete = [&release](const fs::path &) {
            holdUntil("the delete of a recording", [&] { return release.load(); });
        };
        RecordingsController::setDeleteHooksForTesting(hooks);
        const int listedBefore = listed.count();
        controller.load(QStringLiteral("STICK"), QString(), pathToQString(engine));
        assert(waitFor(listed, listedBefore + 1));
        assert(controller.recordingCount() == 4);
        controller.setAllIncluded(true);
        assert(controller.selectedCount() == 4);
        bool asked = false;
        auto cancelOnFirstWord = [&]() {
            // The first word from the worker, not the reset the start announces.
            if (!asked && controller.working() && !controller.currentItem().isEmpty()) {
                asked = true;
                controller.cancel();
                release = true;
            }
        };
        const QMetaObject::Connection watch =
            QObject::connect(&controller, &RecordingsController::progressChanged, &controller, cancelOnFirstWord);
        controller.deleteSelected();
        assert(waitFor(finished, 1));
        RecordingsController::setDeleteHooksForTesting({});
        QObject::disconnect(watch);  // it holds references into this block
        const QVariantMap stopped = finished.takeFirst().at(0).toMap();
        assert(asked);
        assert(stopped.value("cancelled").toBool());
        assert(stopped.value("written").toInt() == 1);
        assert(stopped.value("total").toInt() == 4);
        int onStick = 0;
        for (const char *name : {"C1.wav", "C2.wav", "C3.wav"}) {
            onStick += fs::exists(stick / "Sessions" / name) ? 1 : 0;
        }
        onStick += fs::exists(stick / "PIONEER REC" / "REC001.WAV") ? 1 : 0;
        assert(onStick == 3);
        std::cout << "ok: cancelled mid-run, 1 of 4 deleted and the rest left on the stick\n";
    }

    // What could not be deleted is named: a recording taken off the stick
    // after it was listed.
    {
        assert(waitUntil([&] { return !controller.busy(); }) && "the list is read and nothing runs");
        const int listedBefore = listed.count();
        controller.load(QStringLiteral("STICK"), QString(), pathToQString(engine));
        assert(waitFor(listed, listedBefore + 1));
        assert(controller.recordingCount() == 3);
        controller.setAllIncluded(true);
        fs::remove(stick / "Sessions" / "C3.wav");
        controller.deleteSelected();
        assert(waitFor(finished, 1));
        const QVariantMap partly = finished.takeFirst().at(0).toMap();
        assert(partly.value("written").toInt() == 2);
        const QString warning = partly.value("warning").toString();
        assert(warning.contains(QStringLiteral("not deleted")));
        assert(warning.contains(QStringLiteral("C3.wav")));
        std::cout << "ok: what could not be deleted is named in the summary\n";
    }

    // Keep this recording beside the list, wired in C++: the keep
    // controller learns the stick, nothing is deleted while it has work,
    // and nothing is kept while a delete runs.
    {
        assert(waitUntil([&] { return !controller.busy(); }) && "the list is read and nothing runs");
        write(stick / "Sessions" / "K1.wav", wav(1000, 'k'));
        write(stick / "Sessions" / "K2.wav", wav(1000, 'l'));
        std::atomic<bool> release{false};
        KeepRecordingController::setPartsForTesting([&release]() {
            KeepRecordingParts parts;
            parts.files = std::make_unique<seabass::infrastructure::LocalKeepRecordingFiles>();
            parts.encoder = std::make_unique<HeldEncoder>(&release);
            parts.covers = std::make_unique<NoCovers>();
            parts.tags = std::make_unique<PassingTags>();
            return parts;
        });
        // Wired before its first listing, as Main.qml wires them: the
        // stick is told when the list is read.
        KeepRecordingController keep;
        RecordingsController wired;
        QSignalSpy wiredListed(&wired, &RecordingsController::listingChanged);
        wired.setKeepController(&keep);
        assert(keep.stickRoot().isEmpty());
        const int listedBefore = wiredListed.count();
        wired.load(QStringLiteral("STICK"), QString(), pathToQString(engine));
        assert(waitFor(wiredListed, listedBefore + 1));
        assert(fs::equivalent(seabass::gui::pathFromQString(keep.stickRoot()), stick));
        assert(keep.folderProblem(pathToQString(stick / "Sessions")).contains(QStringLiteral("on the stick")));
        std::cout << "ok: the keep controller is told the stick, and refuses a folder on it\n";

        const fs::path keptFolder = scratch / "kept";
        const QVariantMap form{
            {"wavPath", pathToQString(stick / "Sessions" / "K1.wav")},
            {"recording", QStringLiteral("K1.wav")},
            {"artist", QString()},
            {"title", QStringLiteral("K1")},
            {"album", QString()},
            {"genre", QString()},
            {"year", QString()},
            {"folder", pathToQString(keptFolder)},
        };
        assert(keep.keep(form));
        assert(keep.hasWorkFor(keep.stickRoot()));
        wired.setAllIncluded(true);
        QSignalSpy finished(&wired, &RecordingsController::finished);
        wired.deleteSelected();
        assert(!wired.working());
        assert(wired.errorMessage().contains(QStringLiteral("being saved as FLAC")));
        assert(fs::exists(stick / "Sessions" / "K1.wav") && fs::exists(stick / "Sessions" / "K2.wav"));
        std::cout << "ok: nothing is deleted while a recording of this stick is being kept, and the page is told why\n";

        release = true;
        QSignalSpy keptSpy(&keep, &KeepRecordingController::finished);
        assert(waitFor(keptSpy, 1));
        assert(!keep.hasWorkFor(keep.stickRoot()));
        assert(keptSpy.first().first().toMap().value("state").toString() == QStringLiteral("kept"));

        // While the delete runs, nothing is kept.
        std::atomic<bool> letDelete{false};
        seabass::application::RecordingDeleteHooks hooks;
        hooks.beforeDelete = [&letDelete](const fs::path &) {
            holdUntil("the delete of a recording", [&] { return letDelete.load(); });
        };
        RecordingsController::setDeleteHooksForTesting(hooks);
        wired.deleteSelected();
        assert(wired.working());
        QVariantMap second = form;
        second.insert("wavPath", pathToQString(stick / "Sessions" / "K2.wav"));
        second.insert("recording", QStringLiteral("K2.wav"));
        second.insert("title", QStringLiteral("K2"));
        assert(!keep.keep(second));
        assert(keep.errorMessage().contains(QStringLiteral("deleted")));
        assert(!keep.hasWorkFor(keep.stickRoot()));
        // Let go of while the delete runs: it still keeps nothing until the
        // delete has ended.
        wired.setKeepController(nullptr);
        assert(!keep.keep(second));
        assert(keep.errorMessage().contains(QStringLiteral("deleted")));
        std::cout << "ok: a keep controller let go of during a delete still keeps nothing meanwhile\n";
        letDelete = true;
        assert(waitFor(finished, 1));
        // Told when it ended: the refusal is another one now.
        QVariantMap noFolder = second;
        noFolder.insert("folder", QString());
        assert(!keep.keep(noFolder));
        assert(!keep.errorMessage().contains(QStringLiteral("deleted")));
        std::cout << "ok: and is told when the delete has ended\n";
        RecordingsController::setDeleteHooksForTesting({});
        assert(!fs::exists(stick / "Sessions" / "K1.wav"));
        assert(fs::exists(keptFolder / "K1.flac"));
        std::cout << "ok: nothing is kept while recordings are being deleted; once the keep has ended, Delete runs\n";
        assert(waitUntil([&] { return !wired.busy(); }) && "the list is read and nothing runs");
        wired.setKeepController(nullptr);

        // The keep controller outlives the page (it lives with the window):
        // a page left while its delete runs tells it when the delete has
        // ended, and it keeps again after that.
        {
            write(stick / "Sessions" / "K3.wav", wav(1000, 'm'));
            auto page = std::make_unique<RecordingsController>();
            QSignalSpy pageListed(page.get(), &RecordingsController::listingChanged);
            page->setKeepController(&keep);
            page->load(QStringLiteral("STICK"), QString(), pathToQString(engine));
            assert(waitFor(pageListed, 1));
            page->setAllIncluded(true);
            letDelete = false;
            RecordingsController::setDeleteHooksForTesting(hooks);
            page->deleteSelected();
            assert(page->working());
            page.reset();
            QVariantMap third = form;
            third.insert("wavPath", pathToQString(stick / "Sessions" / "K3.wav"));
            third.insert("recording", QStringLiteral("K3.wav"));
            third.insert("title", QStringLiteral("K3"));
            third.insert("folder", pathToQString(scratch / "kept-after-page"));
            assert(!keep.keep(third));
            assert(keep.errorMessage().contains(QStringLiteral("deleted")));
            std::cout << "ok: a page left while its delete runs: nothing is kept until the delete has ended\n";
            letDelete = true;
            assert(waitUntil([&] {
                       QVariantMap noFolder = third;
                       noFolder.insert("folder", QString());
                       keep.keep(noFolder);
                       return !keep.errorMessage().contains(QStringLiteral("deleted"));
                   })
                   && "the keep controller hears that the delete has ended");
            std::cout << "ok: and once it has ended, the keep controller is told and keeps again\n";
        }
        RecordingsController::setDeleteHooksForTesting({});
        KeepRecordingController::setPartsForTesting({});
    }

    // Two sticks, one keep controller (the window's), a page each: a keep
    // of stick A leaves stick B's page free to delete, B's page does not
    // take A's records away, and a delete on B holds off keeps of B only.
    {
        assert(waitUntil([&] { return !controller.busy(); }) && "the list is read and nothing runs");
        const fs::path stickB = scratch / "STICK B";
        const fs::path engineB = stickB / "Engine Library";
        fs::create_directories(engineB / "Database2");
        write(stick / "Sessions" / "A1.wav", wav(1000, 'p'));
        write(stick / "Sessions" / "A2.wav", wav(1000, 'q'));
        write(stickB / "Sessions" / "B0.wav", wav(1000, 'r'));
        std::atomic<bool> release{true};
        KeepRecordingController::setPartsForTesting([&release]() {
            KeepRecordingParts parts;
            parts.files = std::make_unique<seabass::infrastructure::LocalKeepRecordingFiles>();
            parts.encoder = std::make_unique<HeldEncoder>(&release);
            parts.covers = std::make_unique<NoCovers>();
            parts.tags = std::make_unique<PassingTags>();
            return parts;
        });
        const auto formFor = [&scratch](const fs::path &recording) {
            return QVariantMap{
                {"wavPath", pathToQString(recording)},
                {"recording", pathToQString(recording.filename())},
                {"artist", QString()},
                {"title", pathToQString(recording.stem())},
                {"album", QString()},
                {"genre", QString()},
                {"year", QString()},
                {"folder", pathToQString(scratch / "kept-two-sticks")},
            };
        };
        KeepRecordingController keep;
        QSignalSpy kept(&keep, &KeepRecordingController::finished);

        RecordingsController pageA;
        QSignalSpy listedA(&pageA, &RecordingsController::listingChanged);
        pageA.setKeepController(&keep);
        pageA.load(QStringLiteral("STICK"), QString(), pathToQString(engine));
        assert(waitFor(listedA, 1));
        const QString rootA = pageA.stickRoot();
        assert(fs::equivalent(seabass::gui::pathFromQString(rootA), stick));
        assert(keep.keep(formFor(stick / "Sessions" / "A1.wav")));
        assert(waitFor(kept, 1));
        release = false;
        assert(keep.keep(formFor(stick / "Sessions" / "A2.wav")));
        assert(keep.busy() && keep.hasWorkFor(rootA));

        // Stick B's page opens while stick A's keep runs.
        RecordingsController pageB;
        QSignalSpy listedB(&pageB, &RecordingsController::listingChanged);
        QSignalSpy rootChangedB(&pageB, &RecordingsController::stickRootChanged);
        pageB.setKeepController(&keep);
        pageB.load(QStringLiteral("STICK B"), QString(), pathToQString(engineB));
        assert(waitFor(listedB, 1));
        const QString rootB = pageB.stickRoot();
        assert(rootChangedB.count() == 1 && fs::equivalent(seabass::gui::pathFromQString(rootB), stickB));
        assert(keep.stickRoot() == rootB);
        assert(keep.outcomeFor(rootA, pathToQString(stick / "Sessions" / "A1.wav")).value("state").toString()
               == QStringLiteral("kept"));
        assert(keep.finishedJobsFor(rootA).size() == 1);
        assert(!keep.hasWorkFor(rootB) && keep.finishedJobsFor(rootB).isEmpty());
        std::cout << "ok: stick B's page leaves stick A's records and work as they were\n";

        // Delete on B while A's keep runs: B's recordings are not involved.
        QSignalSpy deletedB(&pageB, &RecordingsController::finished);
        pageB.setAllIncluded(true);
        pageB.deleteSelected();
        assert(pageB.errorMessage().isEmpty());
        assert(waitFor(deletedB, 1));
        assert(deletedB.first().first().toMap().value("written").toInt() == 1);
        assert(!fs::exists(stickB / "Sessions" / "B0.wav"));
        assert(keep.busy() && keep.hasWorkFor(rootA));
        std::cout << "ok: a keep of stick A does not hold off a delete on stick B\n";

        // Stick A's page, the same: refused while A's keep runs.
        pageA.setAllIncluded(true);
        pageA.deleteSelected();
        assert(!pageA.working() && pageA.errorMessage().contains(QStringLiteral("being saved as FLAC")));
        assert(fs::exists(stick / "Sessions" / "A2.wav"));
        std::cout << "ok: and still holds off a delete on stick A\n";

        // A delete on B that runs: keeps of B wait for it, keeps of A not.
        assert(waitUntil([&] { return !pageB.busy(); }) && "the list is read and nothing runs");
        write(stickB / "Sessions" / "B1.wav", wav(1000, 's'));
        write(stickB / "Sessions" / "B2.wav", wav(1000, 't'));
        const int listedBefore = listedB.count();
        pageB.load(QStringLiteral("STICK B"), QString(), pathToQString(engineB));
        assert(waitFor(listedB, listedBefore + 1));
        std::atomic<bool> letDelete{false};
        seabass::application::RecordingDeleteHooks hooks;
        hooks.beforeDelete = [&letDelete](const fs::path &) {
            holdUntil("the delete of a recording", [&] { return letDelete.load(); });
        };
        RecordingsController::setDeleteHooksForTesting(hooks);
        int row = -1;
        for (int i = 0; i < pageB.recordings()->rowCount(); ++i) {
            if (pageB.recordings()->data(pageB.recordings()->index(i), seabass::gui::RecordingListModel::FileNameRole)
                    .toString() == QStringLiteral("B2.wav")) {
                row = i;
            }
        }
        assert(row >= 0);
        pageB.setIncluded(row, true);
        pageB.deleteSelected();
        assert(pageB.working());
        assert(!keep.keep(formFor(stickB / "Sessions" / "B1.wav")));
        assert(keep.errorMessage().contains(QStringLiteral("deleted")));
        keep.setStickRoot(rootA);
        write(stick / "Sessions" / "A3.wav", wav(1000, 'u'));
        assert(keep.keep(formFor(stick / "Sessions" / "A3.wav")));
        std::cout << "ok: a delete on stick B holds off keeps of B, not of A\n";
        letDelete = true;
        assert(waitFor(deletedB, 2));
        RecordingsController::setDeleteHooksForTesting({});
        assert(waitUntil([&] { return !pageB.busy(); }) && "the list is read and nothing runs");
        keep.setStickRoot(rootB);
        assert(keep.keep(formFor(stickB / "Sessions" / "B1.wav")));
        std::cout << "ok: and once it has ended, B keeps again\n";

        // Stick A's work is cancelled (cancelFor()): B's job waits on.
        keep.cancelFor(rootA);
        assert(keep.hasWorkFor(rootB) && !keep.queuedFor(rootB).isEmpty());
        release = true;
        assert(waitUntil([&] { return !keep.busy() && keep.queued().isEmpty(); }) && "stick B's keep ends");
        assert(keep.outcomeFor(rootB, pathToQString(stickB / "Sessions" / "B1.wav")).value("state").toString()
               == QStringLiteral("kept"));
        assert(keep.outcomeFor(rootA, pathToQString(stick / "Sessions" / "A3.wav")).value("state").toString()
               == QStringLiteral("dropped"));
        std::cout << "ok: stick A taken out stops its work; stick B's goes on and is kept\n";
        KeepRecordingController::setPartsForTesting({});
    }

#if defined(SEABASS_HAVE_RECORDING_ENCODER)
    // A recording whose header was not completed: its row says so, with
    // the seconds of audio the file holds, and the seconds the header
    // declares where it declares any (cut short). One without a whole
    // frame holds no audio.
    {
        assert(waitUntil([&] { return !controller.busy(); }) && "the list is read and nothing runs");
        std::string unfinished = wav(44100 * 2, 'u');
        unfinished.replace(40, 4, std::string(4, '\xff'));
        write(stick / "Sessions" / "U1.wav", unfinished);
        std::string cutShort = wav(44100 * 2, 'c');
        const std::uint32_t declared = 44100 * 4 * 4;  // four seconds
        for (int i = 0; i < 4; ++i) {
            cutShort[static_cast<std::size_t>(40 + i)] = static_cast<char>((declared >> (8 * i)) & 0xff);
        }
        cutShort += "\x01\x02";  // a partial last frame
        write(stick / "Sessions" / "C1.wav", cutShort);
        std::string empty = wav(0, 'e');
        empty.replace(40, 4, std::string(4, '\0'));
        write(stick / "Sessions" / "E1.wav", empty);
        // Cut before its data chunk: the header and the format, nothing
        // after. It holds no audio too, and is not offered to keep.
        write(stick / "Sessions" / "N1.wav", wav(44100, 'n').substr(0, 36));
        write(stick / "Sessions" / "F1.wav", wav(44100, 'f'));
        auto *model = controller.recordings();
        using Model = seabass::gui::RecordingListModel;
        // Keep off (Experimental off): no header is read, and every row
        // says nothing of one, as the released page's listing.
        assert(!controller.keepEnabled());
        int listedBefore = listed.count();
        controller.load(QStringLiteral("STICK"), QString(), pathToQString(engine));
        assert(waitFor(listed, listedBefore + 1));
        bool anyState = false;
        for (int i = 0; i < model->rowCount(); ++i) {
            const QModelIndex index = model->index(i);
            anyState = anyState || model->data(index, Model::UnfinishedRole).toBool()
                || model->data(index, Model::HoldsNoAudioRole).toBool()
                || model->data(index, Model::HeldSecondsRole).toDouble() >= 0
                || model->data(index, Model::MissingBytesRole).toDouble() >= 0;
        }
        assert(model->rowCount() >= 5 && !anyState);
        std::cout << "ok: with Keep off, no row says anything of its header\n";
        // Switched on once listed: listed again, with the header states.
        listedBefore = listed.count();
        controller.setKeepEnabled(true);
        assert(waitFor(listed, listedBefore + 1));
        bool sawUnfinished = false;
        bool sawCutShort = false;
        bool sawEmpty = false;
        bool sawNoDataChunk = false;
        bool sawFinished = false;
        for (int i = 0; i < model->rowCount(); ++i) {
            const QModelIndex index = model->index(i);
            const QString name = model->data(index, Model::FileNameRole).toString();
            const bool rowUnfinished = model->data(index, Model::UnfinishedRole).toBool();
            const double held = model->data(index, Model::HeldSecondsRole).toDouble();
            const double declaredSeconds = model->data(index, Model::DeclaredSecondsRole).toDouble();
            const bool noAudio = model->data(index, Model::HoldsNoAudioRole).toBool();
            const double missing = model->data(index, Model::MissingBytesRole).toDouble();
            const bool unusable = model->data(index, Model::DeclaredUnusableRole).toBool();
            if (name == QStringLiteral("U1.wav")) {
                sawUnfinished = rowUnfinished && held > 1.99 && held < 2.01 && declaredSeconds < 0 && !noAudio;
            } else if (name == QStringLiteral("C1.wav")) {
                sawCutShort = rowUnfinished && held > 1.99 && held < 2.01 && declaredSeconds > 3.99
                    && declaredSeconds < 4.01 && !noAudio && missing == 44100.0 * 4 * 2 - 2 && !unusable;
            } else if (name == QStringLiteral("E1.wav")) {
                sawEmpty = noAudio && !rowUnfinished;
            } else if (name == QStringLiteral("N1.wav")) {
                sawNoDataChunk = noAudio && !rowUnfinished;
            } else if (name == QStringLiteral("F1.wav")) {
                sawFinished = !rowUnfinished && held < 0 && declaredSeconds < 0 && !noAudio && missing < 0 && !unusable;
            }
        }
        assert(sawUnfinished);
        assert(sawCutShort);
        std::cout << "ok: a recording cut short is marked with both lengths and the bytes missing\n";
        assert(sawEmpty);
        std::cout << "ok: a recording without a whole frame holds no audio\n";
        assert(sawNoDataChunk);
        std::cout << "ok: a recording cut before its data chunk holds no audio\n";
        assert(sawFinished);
        std::cout << "ok: a recording whose header was not completed is marked, with the audio the file holds\n";
    }
#endif

    pulledDeleteRunsAgain(scratch);

    std::cout << "recordings_controller_test: all passed\n";
    return 0;
}
