// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// TrackImportController with the real session, tag reader and stick
// reads: files and folders offered as a drop offers them, staged, saved
// by the session and found in all three libraries; Seabass's own
// analysis of them; Analyse again, its cue review and the cues it moves;
// the analysis ledger; the rows a batch shows in Browse; the covers and
// the bar. Each case says what it checks where it runs.
//
// The cases run in five parts (the second argument; all without one),
// which ctest runs side by side:
// 1. cases 1 to 14 and 17 to 29: the import, its analysis, the ledger,
//    the rows, the covers, the bar, the background copy and its queue;
// 2. case 15 and 16 up to 16k: Analyse again, and the first of the cue
//    cases;
// 3. 16 with 16l to 16t: the rest of the cue cases;
// 4. case 30: a FLAC with damaged audio, imported and analysed again;
//    case 31: tracks that go on without a beat grid, named, analysed
//    again before the save and counted by it; case 32: Analyse again and
//    a track's old grid;
// 5. case 32f: damaged and missing analysis files made new; case 33:
//    the files copied onto the stick while the analysis runs ("Import
//    now"), and how that ends.
// Case 16's opening (16a, 16b) runs in parts 2 and 3, as both build on it.
//
// The audio is made here: PCM WAV files of silence with one differing
// sample, so that no two are the same bytes or the same length, and of
// beats and chords for the analysis.

#include <QBuffer>
#include <QCoreApplication>
#include <QColor>
#include <QFileInfo>
#include <QFile>
#include <QImage>
#include <QSettings>
#include <QSignalSpy>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <iterator>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_set>

#ifndef _WIN32
#include <sys/stat.h>
#endif

#include "gui/analysis_resources.hpp"
#include "gui/analysis_settings.hpp"
#include "gui/edit/changes/add_cue_change.hpp"
#include "gui/damaged_audio_view.hpp"
#include "gui/edit/changes/analysis_ledger_record.hpp"
#include "gui/edit/changes/delete_tracks_change.hpp"
#include "gui/edit/changes/free_up_space_changes.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/async_request.hpp"
#include "gui/edit/changes/reanalyse_track_change.hpp"
#include "gui/edit/direct_write_hold.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/rekordbox_baseline_ledger.hpp"
#include "gui/edit/track_reanalysis_prepare.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/whole_file.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/seabass_settings.hpp"
#include "gui/track_import_analysis.hpp"
#include "gui/track_import_controller.hpp"
#include "gui/playlist_import_model.hpp"
#include "hang_limit.hpp"
#include "infrastructure/stick_job_gate_hold.hpp"
#include "gui/unread_cues_text.hpp"
#include "infrastructure/rekordbox/anlz_salvage.hpp"
#include "infrastructure/rekordbox/big_endian.hpp"
#include "domain/mp3_lead_in.hpp"
#include "infrastructure/audio/mp3_lead_in_reader.hpp"
#ifdef SEABASS_HAVE_FFMPEG_DECODER
#include "infrastructure/audio/analysis_pcm_source.hpp"
#endif
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/engine/libdjinterop_beat_grid_reader.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/rekordbox/anlz_builder.hpp"
#include "infrastructure/rekordbox/rekordbox_beat_grid_reader.hpp"
#include "infrastructure/rekordbox/rekordbox_waveform_reader.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "application/path_key.hpp"
#include "application/prefetch_registry.hpp"
#include "infrastructure/audio/qt_multimedia_pcm_source.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/local/empty_libraries.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/rekordbox/anlz_analysis_merge.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/anlz_cue_codec.hpp"
#include "infrastructure/rekordbox/anlz_legacy_cue_codec.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "musicanalyze/version.hpp"
#include "hand_flac.hpp"

#include <djinterop/engine/v3/track_data_blob.hpp>

#include "engine_change_fixture.hpp"
#include "names_path.hpp"
#include "nothing_else_running.hpp"
#include "progress_wait.hpp"
#include "rekordbox_baseline_fixture.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;

namespace
{

class SkippingChange : public PendingChange
{
public:
    QString id() const override { return QStringLiteral("addcue:test-skip"); }
    QString owner() const override { return QStringLiteral("addcue"); }
    QString description() const override { return QStringLiteral("skips"); }
    QString unit() const override { return QStringLiteral("tracks"); }
    QStringList formatsTouched() const override { return {}; }
    ChangeOutcome apply(SaveContext &) override { return ChangeOutcome::skip(); }
};

// A change of the page that staged the import (its owner), that is not
// one of the import's own: a save of both is not the import's alone.
class SameOwnerChange : public PendingChange
{
public:
    explicit SameOwnerChange(QString owner) : m_owner(std::move(owner)) {}
    QString id() const override { return m_owner + QStringLiteral(":test-other"); }
    QString owner() const override { return m_owner; }
    QString description() const override { return QStringLiteral("something else"); }
    QString unit() const override { return QStringLiteral("tracks"); }
    QStringList formatsTouched() const override { return {}; }
    ChangeOutcome apply(SaveContext &) override { return ChangeOutcome::skip(); }

private:
    QString m_owner;
};

// A change whose apply() holds the save until `release` is set: a save
// still writing. `entered` says the save has reached it.
class HoldingChange : public PendingChange
{
public:
    HoldingChange(std::shared_ptr<std::atomic<bool>> entered, std::shared_ptr<std::atomic<bool>> release,
                  bool fails = false)
        : m_entered(std::move(entered)), m_release(std::move(release)), m_fails(fails)
    {
    }
    QString id() const override { return QStringLiteral("addcue:test-hold"); }
    QString owner() const override { return QStringLiteral("addcue"); }
    QString description() const override { return QStringLiteral("holds"); }
    QString unit() const override { return QStringLiteral("tracks"); }
    QStringList formatsTouched() const override { return {}; }
    ChangeOutcome apply(SaveContext &) override
    {
        m_entered->store(true);
        // Held until the case lets go: 30 s that let go by itself was less
        // than an analysis took on a busy machine, and the case then met a
        // save that was already over.
        seabass::tests::holdUntil("HoldingChange's save", [this] { return m_release->load(); });
        return m_fails ? ChangeOutcome::failure(QStringLiteral("fails (test)")) : ChangeOutcome::success();
    }

private:
    std::shared_ptr<std::atomic<bool>> m_entered;
    std::shared_ptr<std::atomic<bool>> m_release;
    bool m_fails;
};

// A 16 bit, 44.1 kHz, mono WAV of `frames` samples of silence, `mark`
// in its first.
void writeWav(const fs::path &file, std::uint32_t frames, std::int16_t mark)
{
    fs::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary);
    const auto u32 = [&](std::uint32_t v) { out.write(reinterpret_cast<const char *>(&v), 4); };
    const auto u16 = [&](std::uint16_t v) { out.write(reinterpret_cast<const char *>(&v), 2); };
    const std::uint32_t bytes = frames * 2;
    out << "RIFF";
    u32(36 + bytes);
    out << "WAVEfmt ";
    u32(16);
    u16(1);
    u16(1);
    u32(44100);
    u32(88200);
    u16(2);
    u16(16);
    out << "data";
    u32(bytes);
    std::vector<std::int16_t> samples(frames, 0);
    samples[0] = mark;
    out.write(reinterpret_cast<const char *>(samples.data()), bytes);
}

// A 16 bit, 44.1 kHz, mono WAV of `samples`.
void writeMonoWav(const fs::path &file, const std::vector<std::int16_t> &samples, std::uint32_t rate = 44100)
{
    fs::create_directories(file.parent_path());
    const std::uint32_t frames = static_cast<std::uint32_t>(samples.size());
    std::ofstream out(file, std::ios::binary);
    const auto u32 = [&](std::uint32_t v) { out.write(reinterpret_cast<const char *>(&v), 4); };
    const auto u16 = [&](std::uint16_t v) { out.write(reinterpret_cast<const char *>(&v), 2); };
    out << "RIFF";
    u32(36 + frames * 2);
    out << "WAVEfmt ";
    u32(16);
    u16(1);
    u16(1);
    u32(rate);
    u32(rate * 2);
    u16(2);
    u16(16);
    out << "data";
    u32(frames * 2);
    out.write(reinterpret_cast<const char *>(samples.data()), frames * 2);
}

// A 16 bit, 44.1 kHz, mono WAV of `seconds` with a kick on every beat at
// `bpm`, the first at 0.25 s: a 60 Hz thump that dies away in 150 ms.
// Kicks at `bpm`, and from halfway at `thenBpm` where one is given.
void writeBeatWav(const fs::path &file, int seconds, double bpm, double thenBpm = 0.0)
{
    const std::uint32_t frames = static_cast<std::uint32_t>(seconds) * 44100;
    std::vector<std::int16_t> samples(frames, 0);
    for (double at = 0.25 * 44100.0; at < frames; at += 60.0 / (thenBpm > 0.0 && at > frames / 2.0 ? thenBpm : bpm) * 44100.0) {
        for (std::uint32_t i = 0; i < 6615 && static_cast<std::uint32_t>(at) + i < frames; ++i) {
            const double t = i / 44100.0;
            samples[static_cast<std::uint32_t>(at) + i] =
                static_cast<std::int16_t>(24000.0 * std::exp(-t * 30.0) * std::sin(2.0 * 3.14159265358979 * 60.0 * t));
        }
    }
    writeMonoWav(file, samples);
}

// A 16 bit, 44.1 kHz, mono WAV of `seconds` with a burst of noise on
// every beat at `bpm`, the first at 0.25 s: a tempo and no pitch at all.
void writeNoiseBeatWav(const fs::path &file, int seconds, double bpm)
{
    const std::uint32_t frames = static_cast<std::uint32_t>(seconds) * 44100;
    std::vector<std::int16_t> samples(frames, 0);
    const double beat = 60.0 / bpm * 44100.0;
    std::uint32_t noise = 12345;
    for (double at = 0.25 * 44100.0; at < frames; at += beat) {
        for (std::uint32_t i = 0; i < 2205 && static_cast<std::uint32_t>(at) + i < frames; ++i) {
            noise = noise * 1664525u + 1013904223u;
            const double t = i / 44100.0;
            samples[static_cast<std::uint32_t>(at) + i] =
                static_cast<std::int16_t>(20000.0 * std::exp(-t * 60.0) * (static_cast<double>(noise >> 16) / 32768.0 - 1.0));
        }
    }
    writeMonoWav(file, samples);
}

// A WAV of `seconds` of the chord A minor (A, C and E over three
// octaves, each with two overtones), struck twice a second: something
// with a key in it.
void writeChordWav(const fs::path &file, int seconds)
{
    const std::uint32_t frames = static_cast<std::uint32_t>(seconds) * 44100;
    std::vector<std::int16_t> samples(frames, 0);
    const double notes[] = {110.0, 130.81, 164.81, 220.0, 261.63, 329.63, 440.0, 523.25, 659.26};
    for (std::uint32_t i = 0; i < frames; ++i) {
        const double t = i / 44100.0;
        const double struck = std::exp(-std::fmod(t, 0.5) * 4.0);
        double sum = 0.0;
        for (const double note : notes) {
            for (int overtone = 1; overtone <= 3; ++overtone) {
                sum += std::sin(2.0 * 3.14159265358979 * note * overtone * t) / overtone;
            }
        }
        samples[i] = static_cast<std::int16_t>(1500.0 * struck * sum);
    }
    writeMonoWav(file, samples);
}

// A WAV of `seconds` with a kick on every beat at `bpm` (as writeBeatWav(),
// the first at `firstBeatSeconds`) over a chord of `notes` (Hz, each with
// two overtones): a tempo and a key to hear. `rate` samples a second.
void writeBeatChordWav(const fs::path &file, int seconds, double bpm, const std::vector<double> &notes,
                       double firstBeatSeconds = 0.25, std::uint32_t rate = 44100)
{
    const std::uint32_t frames = static_cast<std::uint32_t>(seconds) * rate;
    std::vector<double> mix(frames, 0.0);
    const double beat = 60.0 / bpm * rate;
    for (double at = firstBeatSeconds * rate; at < frames; at += beat) {
        for (std::uint32_t i = 0; i < rate * 3 / 20 && static_cast<std::uint32_t>(at) + i < frames; ++i) {
            const double t = i / static_cast<double>(rate);
            mix[static_cast<std::uint32_t>(at) + i] += 20000.0 * std::exp(-t * 30.0) * std::sin(2.0 * 3.14159265358979 * 60.0 * t);
        }
    }
    for (std::uint32_t i = 0; i < frames; ++i) {
        const double t = i / static_cast<double>(rate);
        double sum = 0.0;
        for (const double note : notes) {
            for (int overtone = 1; overtone <= 3; ++overtone) {
                sum += std::sin(2.0 * 3.14159265358979 * note * overtone * t) / overtone;
            }
        }
        mix[i] += 600.0 * sum;
    }
    std::vector<std::int16_t> samples(frames);
    for (std::uint32_t i = 0; i < frames; ++i) {
        samples[i] = static_cast<std::int16_t>(std::clamp(mix[i], -32000.0, 32000.0));
    }
    writeMonoWav(file, samples, rate);
}

// Adds an ID3v2.3 tag of one frame to a WAV, in a chunk of its own.
void appendId3Frame(const fs::path &file, const std::string &id, const std::string &body)
{
    const auto be32 = [](std::uint32_t v) {
        return std::string{static_cast<char>(v >> 24), static_cast<char>(v >> 16), static_cast<char>(v >> 8), static_cast<char>(v)};
    };
    const std::string frame = id + be32(static_cast<std::uint32_t>(body.size())) + std::string(2, '\0') + body;
    const std::uint32_t n = static_cast<std::uint32_t>(frame.size());
    const std::string synchsafe{static_cast<char>((n >> 21) & 0x7f), static_cast<char>((n >> 14) & 0x7f),
                                static_cast<char>((n >> 7) & 0x7f), static_cast<char>(n & 0x7f)};
    std::string tag = std::string("ID3") + '\3' + '\0' + '\0' + synchsafe + frame;
    if (tag.size() % 2 != 0) {
        tag.push_back('\0');  // a frame of padding; chunks are of even length
    }
    std::string wav;
    {
        std::ifstream in(file, std::ios::binary);
        wav.assign(std::istreambuf_iterator<char>(in), {});
    }
    const std::uint32_t chunk = static_cast<std::uint32_t>(tag.size());
    wav += "id3 ";
    wav.append(reinterpret_cast<const char *>(&chunk), 4);
    wav += tag;
    const std::uint32_t riff = static_cast<std::uint32_t>(wav.size() - 8);
    wav.replace(4, 4, reinterpret_cast<const char *>(&riff), 4);
    std::ofstream(file, std::ios::binary | std::ios::trunc) << wav;
}

// A WAV like writeWav()'s with an ID3v2.3 tag in a chunk of its own,
// holding `picture` as the front cover.
void writeWavWithCover(const fs::path &file, std::uint32_t frames, std::int16_t mark, const std::string &picture)
{
    writeWav(file, frames, mark);
    std::string body = std::string(1, '\0') + "image/png" + std::string(1, '\0') + std::string(1, '\3') + std::string(1, '\0')
                       + picture;
    appendId3Frame(file, "APIC", body);
}

// "Don't Import" for several rows, in one call.
bool dropSeveral(TrackImportController &controller, const QStringList &changeIds)
{
    bool dropped = false;
    const bool there = QMetaObject::invokeMethod(&controller, "dropStagedTracks", Q_RETURN_ARG(bool, dropped),
                                                 Q_ARG(QStringList, changeIds));
    if (!there) {
        std::cerr << "TrackImportController has no dropStagedTracks()\n";
    }
    return there && dropped;
}

template <typename Reader>
std::string coverOf(Reader &&reader, const std::string &fileName)
{
    for (const auto &track : reader.readAll()) {
        if (pathToUtf8(pathFromUtf8(track.filePath).filename()) == fileName) {
            return track.artworkPath;
        }
    }
    return "no such track";
}

template <typename Reader>
std::vector<std::string> playlistOf(Reader &&reader, const std::string &name)
{
    std::map<int, std::string> byPosition;
    for (const auto &track : reader.readAll()) {
        for (const auto &membership : track.playlists) {
            if (membership.name == name) {
                assert(byPosition.emplace(membership.position, track.filePath).second && "one track per place");
            }
        }
    }
    std::vector<std::string> ordered;
    for (const auto &[position, file] : byPosition) {
        ordered.push_back(pathToUtf8(pathFromUtf8(file).filename()));
    }
    return ordered;
}

using seabass::tests::holdUntil;
using seabass::tests::waitFor;
using seabass::tests::waitUntil;

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    if (argc < 2) {
        std::cerr << "usage: track_import_controller_test <tests/fixtures/anonymized_library> [part]\n";
        return 2;
    }
    // One part of the cases, as ctest runs them side by side (1: the
    // import, its ledger and its rows; 2: Analyse again and its first
    // cue cases; 3: the rest of the cue cases; 6: a stick without room
    // for all); all without one.
    const int part = argc > 2 ? std::atoi(argv[2]) : 0;
    if (part < 0 || part > 6) {
        std::cerr << "track_import_controller_test: no part " << part << "\n";
        return 2;
    }
    const auto runs = [part](int which) { return part == 0 || part == which; };
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = pathFromUtf8(argv[1]);
    testing::sandboxSeabassHome(testing::scratchRoot() / "track_import_controller_home");
    testing::sandboxSettings(testing::scratchRoot() / "track_import_controller_config");
    QCoreApplication app(argc, argv);
    const fs::path computer = testing::scratchRoot() / "track_import_controller_computer";
    fs::remove_all(computer);
    const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "track_import_controller_stick");
    testing::levelImportCounter(stick);
    const QString pioneer = stick.pioneerPath();
    const QString engine = stick.enginePath();

    writeWav(computer / "Crate" / "a one.wav", 44100, 1);
    writeWav(computer / "Crate" / "B two.wav", 2 * 44100, 2);
    writeWav(computer / "Crate" / "Deeper" / "c three.wav", 3 * 44100, 3);
    std::ofstream(computer / "notes.txt") << "not audio";
    const QVariantList dropped{QUrl::fromLocalFile(pathToQString(computer / "Crate")),
                               QUrl::fromLocalFile(pathToQString(computer / "notes.txt"))};

    TrackImportController controller;
    controller.setExperimentalEnabled(true);
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(pioneer));
    assert(session);
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    QSignalSpy results(&controller, &TrackImportController::resultReady);
    QSignalSpy imported(&controller, &TrackImportController::tracksImported);
    const auto offer = [&](const QVariantList &files, const QString &playlist, bool create, int atIndex = -1) {
        const int before = results.count();
        const QString errorBefore = controller.errorMessage();
        // Each case here reads the result of its own offer, so the last one
        // is closed first, as the person closes it before offering again. A
        // drop on the window under an open result is an offer all the same
        // (case 29k). Nothing may wait in the queue: closing pumps it, and
        // the result waited on below would be the queue's.
        assert(controller.queue().isEmpty() && "offer() waits on its own result");
        controller.resultClosed();
        if (!controller.importFiles(pioneer, engine, files, playlist, create, atIndex)) {
            return false;
        }
        assert(controller.busy());
        assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
        return results.count() > before;
    };

    if (runs(1)) {
        // 1.
        assert(offer(dropped, QStringLiteral("Dropped"), true));
        if (!controller.errorMessage().isEmpty()) {
            std::cerr << controller.errorMessage().toStdString() << "\n";
        }
        QVariantMap result = controller.lastResult();
        assert(result.value("staged").toInt() == 3 && controller.stagedCount() == 3);
        assert(result.value("playlist").toString() == QLatin1String("Dropped") && result.value("playlistIsNew").toBool());
        assert(result.value("notImported").toList().size() == 1);
        assert(result.value("notImported").toList()[0].toMap().value("name").toString() == QLatin1String("notes.txt"));
        assert(result.value("notImported").toList()[0].toMap().value("why").toString().contains(QLatin1String("not a format")));
        assert(session->pendingCount() == 1 + 3 * 2);
        assert(controller.trackCountChange(QStringLiteral("Dropped")) == 3 && controller.trackCountChange(QStringLiteral("Other")) == 0);
        assert(controller.stagedPlaylist() == QLatin1String("Dropped") && controller.stagedPlaylistIsNew());
        std::cout << "case 1 (a folder and a text file dropped on a new playlist: three staged, the text file named) OK\n";

        // 2.
        assert(!controller.importFiles(pioneer, engine, dropped, QString(), false));
        assert(controller.errorMessage().contains(QLatin1String("waiting to be saved")));
        assert(session->pendingCount() == 7);
        std::cout << "case 2 (a second offer while one waits: refused) OK\n";

        // 3. Saved in the background, as the page saves an import alone:
        // the copy in the controller's words, track by track.
        assert(controller.savesInBackground() && "an import alone copies in the background");
        {
            const QString owner = session->pendingChanges().front()->owner();
            assert(session->stage(std::make_unique<SameOwnerChange>(owner)));
            assert(!controller.savesInBackground() && "not with another change beside it");
            session->unstage(owner + QStringLiteral(":test-other"));
            assert(controller.savesInBackground());
        }
        QStringList copyTexts;
        bool copyingSeen = false;
        const auto copyWatch = QObject::connect(&controller, &TrackImportController::copyChanged, [&] {
            copyingSeen = copyingSeen || controller.copying();
            if (controller.copying() && (copyTexts.isEmpty() || copyTexts.last() != controller.copyText())) {
                copyTexts << controller.copyText();
            }
        });
        session->saveInBackground();
        assert(session->writingPassively() && controller.copying());
        assert(!controller.savesInBackground() && "nothing more to save while it writes");
        // An offer while it copies waits its turn (29c runs the queue);
        // taken out again here, as this case goes on with the copy alone.
        assert(controller.importFiles(pioneer, engine, dropped, QStringLiteral("Later"), true));
        assert(controller.errorMessage().isEmpty() && "queued, not refused");
        assert(controller.queue().size() == 1);
        assert(controller.dropQueued(controller.queue().front().toMap().value("id").toInt()));
        assert(controller.queue().isEmpty());
        assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
        QObject::disconnect(copyWatch);
        assert(copyingSeen && !controller.copying());
        for (const QString &text : copyTexts) {
            std::cerr << "copy: " << text.toStdString() << "\n";
        }
        const QString stickName = session->stickName();
        assert(copyTexts.contains("Copying track 1 of 3 to " + stickName));
        assert(copyTexts.contains("Copying track 3 of 3 to " + stickName));
        assert(copyTexts.indexOf("Copying track 1 of 3 to " + stickName)
               < copyTexts.indexOf("Copying track 3 of 3 to " + stickName));
        assert(session->lastSummary().value("passive").toBool());
        if (session->lastSummary().value("written").toInt() != 7) {
            std::cerr << "save: " << session->lastSummary().value("error").toString().toStdString() << "\n";
        }
        assert(session->lastSummary().value("written").toInt() == 7);
        assert(imported.count() == 1 && controller.stagedCount() == 0 && session->pendingCount() == 0);
        assert(controller.trackCountChange(QStringLiteral("Dropped")) == 0);
        const std::vector<std::string> expected{"a one.wav", "B two.wav", "c three.wav"};
        assert(playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)), "Dropped") == expected);
        assert(playlistOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)), "Dropped") == expected);
        assert(playlistOf(infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()), "Dropped") == expected);
        assert(fs::file_size(stick.root / "Contents" / "UnknownArtist" / "Crate" / "B two.wav")
               == fs::file_size(computer / "Crate" / "B two.wav"));
        std::cout << "case 3 (saved: the files on the stick, the playlist in order in all three libraries) OK\n";

        // 4.
        assert(offer(dropped, QStringLiteral("Dropped"), false));
        result = controller.lastResult();
        assert(result.value("staged").toInt() == 0 && session->pendingCount() == 0);
        assert(result.value("notImported").toList().size() == 4);
        int already = 0;
        int onStick = 0;
        for (const QVariant &line : result.value("notImported").toList()) {
            const bool inIt = line.toMap().value("why").toString().contains(QLatin1String("is in \"Dropped\" already"));
            already += inIt ? 1 : 0;
            onStick += line.toMap().value("onStick").toBool() ? 1 : 0;
            // Marked as on the stick exactly when it is: the page says
            // "on the stick already" of those, not "cannot be imported".
            assert(line.toMap().value("onStick").toBool() == inIt);
        }
        assert(already == 3 && onStick == 3 && result.value("addedToPlaylist").toInt() == 0);
        std::cout << "case 4 (the same folder again on its playlist: nothing staged, each file named as in it already) OK\n";

        // 4b. The same folder again with no playlist named: listed already,
        //     so marked as on the stick too.
        assert(offer(dropped, QString(), false));
        result = controller.lastResult();
        assert(result.value("staged").toInt() == 0 && session->pendingCount() == 0);
        onStick = 0;
        for (const QVariant &line : result.value("notImported").toList()) {
            onStick += line.toMap().value("onStick").toBool() ? 1 : 0;
        }
        assert(result.value("notImported").toList().size() == 4 && onStick == 3);
        std::cout << "case 4b (the same folder again with no playlist: its three tracks marked as on the stick) OK\n";

        // 5.
        writeWav(computer / "d four.wav", 4 * 44100, 4);
        const QVariantList one{pathToQString(computer / "d four.wav")};
        assert(offer(one, QStringLiteral("Dropped"), false, 0));
        assert(controller.stagedCount() == 1 && session->pendingCount() == 3 && !controller.stagedPlaylistIsNew());
        // 5b. One more for the same playlist while that one waits: the two
        //     are one batch, in the order offered, with the first's place.
        writeWav(computer / "e five.wav", 5 * 44100, 5);
        assert(offer(QVariantList{pathToQString(computer / "e five.wav")}, QStringLiteral("Dropped"), false));
        assert(controller.errorMessage().isEmpty());
        assert(controller.stagedCount() == 2 && session->pendingCount() == 2 * 2 + 1);
        assert(controller.trackCountChange(QStringLiteral("Dropped")) == 2);
        // The same file once more joins nothing new.
        assert(offer(QVariantList{pathToQString(computer / "e five.wav")}, QStringLiteral("Dropped"), false));
        assert(controller.stagedCount() == 2 && session->pendingCount() == 5);
        // A joining offer that is cancelled costs the batch that waits
        // nothing.
        writeWav(computer / "e six.wav", 44100, 6);
        assert(controller.importFiles(pioneer, engine, QVariantList{pathToQString(computer / "e six.wav")},
                                      QStringLiteral("Dropped"), false));
        controller.cancel();
        assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
        assert(controller.stagedCount() == 2 && session->pendingCount() == 5);
        assert(controller.trackCountChange(QStringLiteral("Dropped")) == 2);
        // The batch that waits taken back while more is being added to it:
        // the joined one, which holds its tracks, is not staged in its place.
        assert(controller.importFiles(pioneer, engine, QVariantList{pathToQString(computer / "e six.wav")},
                                      QStringLiteral("Dropped"), false));
        controller.dropStaged();
        assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
        assert(controller.stagedCount() == 0 && session->pendingCount() == 0);
        assert(controller.errorMessage().contains(QLatin1String("Offer the new files again")));
        // And while one is prepared, the possible duplicates of the last
        // are not asked for at the cost of what waits.
        assert(offer(one, QStringLiteral("Dropped"), false, 0));
        assert(offer(QVariantList{pathToQString(computer / "e five.wav")}, QStringLiteral("Dropped"), false));
        assert(controller.stagedCount() == 2 && session->pendingCount() == 5);
        // Into another playlist it has to wait.
        assert(!controller.importFiles(pioneer, engine, one, QString(), false));
        assert(controller.errorMessage().contains(QLatin1String("another playlist")) && session->pendingCount() == 5);
        std::cout << "case 5b (a second offer for the playlist of the batch that waits joins it; one for elsewhere waits) OK\n";
        controller.dropStaged();
        assert(controller.stagedCount() == 0 && session->pendingCount() == 0);
        std::cout << "case 5 (one file at the top of the playlist, a path and not a url; taken back, nothing is staged) OK\n";

        // 6.
        assert(session->stage(std::make_unique<SkippingChange>()));
        assert(!controller.importFiles(pioneer, engine, one, QString(), false));
        assert(controller.errorMessage().contains(QLatin1String("Save or discard")));
        session->discard();
        assert(session->pendingCount() == 0);
        std::cout << "case 6 (an offer while other edits wait: refused) OK\n";

        // 6b. The same for tracks the stick has, one of which is staged to
        //     be deleted from it (Browse's "Delete from Stick..."): the
        //     import would put it into a playlist, and the delete is
        //     written after that and takes it out again.
        {
            const auto rows = infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readTracks();
            const auto going = std::find_if(rows.begin(), rows.end(), [](const domain::Track &t) {
                return pathToUtf8(pathFromUtf8(t.filePath).filename()) == "a one.wav";
            });
            assert(going != rows.end() && "precondition: imported above");
            DeleteTracksChange::Entry entry;
            entry.filePath = going->filePath;
            entry.title = going->title;
            entry.rows = {*going};
            assert(session->stage(DeleteTracksChange::forTrack(pioneer, engine, std::move(entry), {})));
            assert(!controller.importFiles(pioneer, engine, dropped, QStringLiteral("Dropped"), false));
            assert(controller.errorMessage().contains(QLatin1String("Save or discard")));
            assert(session->pendingCount() == 1 && controller.stagedCount() == 0);
            session->discard();
            assert(session->pendingCount() == 0);
        }
        std::cout << "case 6b (an offer of a track that waits to be deleted: refused) OK\n";

        // 7.
        assert(!offer(one, QStringLiteral("Never Made"), false));
        assert(controller.errorMessage().contains(QLatin1String("is not in every library")));
        assert(session->pendingCount() == 0 && controller.stagedCount() == 0);
        // And into no playlist at all it goes.
        assert(offer(one, QString(), false));
        assert(controller.stagedCount() == 1 && session->pendingCount() == 1 && controller.stagedPlaylist().isEmpty());
        std::cout << "case 7 (a playlist no library has: refused; no playlist: staged alone) OK\n";

        // 7b. A row that names an analysis file is longer: the title that
        //     just fits without one does not fit with one, and staging asks
        //     with it when the tracks will be analysed.
        {
            domain::ImportedTrack track;
            track.stickPath = "/Contents/A/B/long.wav";
            track.date = "2026-11-25";
            track.sampleRateHz = 44100;
            const QStringList pdbOnly{QStringLiteral("rekordbox")};
            std::size_t fits = 0;
            for (std::size_t length = 1; length < 5000; ++length) {
                track.title.assign(length, 'x');
                if (!ImportTrackChange::rowRefusal(track, pdbOnly, 1000).empty()) {
                    break;
                }
                fits = length;
            }
            assert(fits > 100 && fits < 4999);
            track.title.assign(fits, 'x');
            assert(ImportTrackChange::rowRefusal(track, pdbOnly, 1000).empty());
            assert(!ImportTrackChange::rowRefusal(track, pdbOnly, 1000, true).empty());
            std::cout << "case 7b (a row with an analysis file's name is checked at its real length) OK\n";
        }

        // 8. Files the stick already has, dropped on a playlist with a new
        //    one: none is copied again, all are in the playlist in the order
        //    offered, in every library.
        controller.dropStaged();
        assert(session->pendingCount() == 0);
        const QVariantList mixed{pathToQString(computer / "d four.wav"), QUrl::fromLocalFile(pathToQString(computer / "Crate"))};
        assert(offer(mixed, QStringLiteral("Mixed"), true));
        result = controller.lastResult();
        assert(result.value("staged").toInt() == 1 && result.value("addedToPlaylist").toInt() == 3);
        assert(result.value("notImported").toList().isEmpty());
        assert(session->pendingCount() == 1 + 2 + 3 && controller.trackCountChange(QStringLiteral("Mixed")) == 4);
        if (controller.copyTrackCount() != 4) {
            std::cerr << "case 8: copyTrackCount " << controller.copyTrackCount() << "\n";
        }
        assert(controller.copyTrackCount() == 4 && "the three the stick has count in the copy");
        const auto audioFiles = [&] {
            int count = 0;
            for (const auto &entry : fs::recursive_directory_iterator(stick.root / "Contents")) {
                count += entry.is_regular_file() ? 1 : 0;
            }
            return count;
        };
        const int filesBefore = audioFiles();
        finished.clear();
        session->save();
        assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
        if (session->lastSummary().value("written").toInt() != 6) {
            std::cerr << "save: " << session->lastSummary().value("error").toString().toStdString() << "\n";
        }
        assert(session->lastSummary().value("written").toInt() == 6 && session->pendingCount() == 0);
        assert(audioFiles() == filesBefore + 1 && controller.trackCountChange(QStringLiteral("Mixed")) == 0);
        const std::vector<std::string> mixedOrder{"d four.wav", "a one.wav", "B two.wav", "c three.wav"};
        assert(playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)), "Mixed") == mixedOrder);
        assert(playlistOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)), "Mixed") == mixedOrder);
        assert(playlistOf(infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()), "Mixed") == mixedOrder);
        // The first playlist still has its three.
        assert(playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)), "Dropped") == expected);
        std::cout << "case 8 (one new file and three the stick has, on a new playlist: one copied, four listed in order in "
                     "all three libraries) OK\n";

        // 8a. Only files the stick has, on a new playlist: the copy counts
        //     them, so the panel never says "Copying track 1 of 0".
        {
            assert(offer(dropped, QStringLiteral("Again"), true));
            assert(controller.lastResult().value("staged").toInt() == 0);
            if (controller.copyTrackCount() != 3) {
                std::cerr << "case 8a: copyTrackCount " << controller.copyTrackCount() << "\n";
            }
            assert(controller.copyTrackCount() == 3);
            controller.dropStaged();
            assert(session->pendingCount() == 0);
            std::cout << "case 8a (only tracks the stick has: the copy counts them) OK\n";
        }

        // 8b. A file on the stick that no library lists, offered from
        //     there: added where it is, without a copy, and Undo Last Save
        //     leaves it there (#494). A source gone by the save:
        //     the save fails, and the stick's log names the file by its name,
        //     with no folder of the computer anywhere in it.
        {
            writeWav(stick.root / "Contents" / "loose one.wav", 44100, 4);
            const fs::path loose = stick.root / "Contents" / "loose one.wav";
            const std::string looseBytes = testing::fileBytes(loose);
            const auto looseTime = fs::last_write_time(loose);
            const int filesWithLoose = audioFiles();
            const auto listsLoose = [&] {
                int in = 0;
                for (const auto &tracks : {infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll(),
                                           infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)).readAll(),
                                           infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()).readAll()}) {
                    for (const auto &track : tracks) {
                        in += track.filename == "loose one.wav" ? 1 : 0;
                    }
                }
                return in;
            };
            // The same bytes from the computer: what to do instead.
            fs::copy_file(loose, computer / "loose copy.wav");
            assert(offer(QVariantList{pathToQString(computer / "loose copy.wav")}, QString(), false));
            const QVariantList left = controller.lastResult().value("notImported").toList();
            assert(left.size() == 1 && session->pendingCount() == 0);
            assert(left[0].toMap().value("why").toString().contains(QLatin1String("drag that file from the stick onto Seabass")));
            assert(!left[0].toMap().value("onStick").toBool());

            // Taken back before the save: the file is as it was.
            assert(offer(QVariantList{pathToQString(loose)}, QString(), false));
            assert(session->pendingCount() == 1);
            controller.dropStaged();
            assert(session->pendingCount() == 0 && testing::fileBytes(loose) == looseBytes);
#ifndef _WIN32
            // A link on the computer onto the stick is the stick's file; one
            // on the stick that leads off it is a file from elsewhere.
            fs::create_directory_symlink(stick.root / "Contents", computer / "to the stick");
            assert(offer(QVariantList{pathToQString(computer / "to the stick" / "loose one.wav")}, QString(), false));
            assert(session->pendingCount() == 1 && controller.lastResult().value("inPlace").toInt() == 1);
            controller.dropStaged();
            fs::remove(computer / "to the stick");
            writeWav(computer / "off the stick.wav", 44100, 6);
            fs::create_symlink(computer / "off the stick.wav", stick.root / "Contents" / "a link.wav");
            assert(offer(QVariantList{pathToQString(stick.root / "Contents" / "a link.wav")}, QString(), false));
            assert(session->pendingCount() == 1 && controller.lastResult().value("inPlace").toInt() == 0);
            assert(!controller.copiesNothing());
            controller.dropStaged();
            fs::remove(stick.root / "Contents" / "a link.wav");
#endif

            assert(offer(QVariantList{pathToQString(loose)}, QString(), false));
            assert(controller.lastResult().value("notImported").toList().isEmpty());
            assert(controller.lastResult().value("inPlace").toInt() == 1 && session->pendingCount() == 1);
            assert(controller.copiesNothing());
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            if (session->lastSummary().value("written").toInt() != 1) {
                std::cerr << "save: " << session->lastSummary().value("error").toString().toStdString() << "\n";
            }
            assert(session->lastSummary().value("written").toInt() == 1 && listsLoose() == 3);
            assert(audioFiles() == filesWithLoose && "no copy of it");
            assert(testing::fileBytes(loose) == looseBytes && fs::last_write_time(loose) == looseTime);
            finished.clear();
            session->undoLastSave();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            assert(session->lastSummary().value("error").toString().isEmpty() && listsLoose() == 0);
            assert(audioFiles() == filesWithLoose && testing::fileBytes(loose) == looseBytes
                   && fs::last_write_time(loose) == looseTime && "Undo leaves the file");
            fs::remove(loose);

            // The whole stick: what lies in Seabass's folder, rekordbox's
            // and a bin is not taken and not listed; Engine DJ's Music is.
            // The stick's own files first, for what they add to the count.
            assert(offer(QVariantList{pathToQString(stick.root)}, QString(), false));
            const int before = controller.lastResult().value("inPlace").toInt();
            controller.dropStaged();
            const std::vector<fs::path> notMusic = {stick.root / "Seabass" / "backups" / "undo copy.wav",
                                                    stick.root / "PIONEER" / "not music.wav",
                                                    stick.root / ".Trashes" / "501" / "thrown away.wav"};
            std::uint32_t frames = 44100 * 2;
            for (const fs::path &each : notMusic) {
                writeWav(each, frames += 5000, 21);
            }
            writeWav(stick.root / "Engine Library" / "Music" / "from engine.wav", frames += 5000, 22);
            writeWav(stick.root / "at the root.wav", frames += 5000, 23);
            assert(offer(QVariantList{pathToQString(stick.root)}, QString(), false));
            assert(controller.lastResult().value("inPlace").toInt() == before + 2 && controller.copiesNothing());
            for (const QVariant &each : controller.lastResult().value("notImported").toList()) {
                const QString file = each.toMap().value("name").toString();
                for (const fs::path &no : notMusic) {
                    assert(!file.contains(pathToQString(no.filename())) && "not meant, so not listed either");
                }
            }
            controller.dropStaged();
            // By itself it was meant: it says why not.
            assert(offer(QVariantList{pathToQString(notMusic[0].parent_path())}, QString(), false));
            const QVariantList refusedOnes = controller.lastResult().value("notImported").toList();
            assert(session->pendingCount() == 0 && refusedOnes.size() == 1);
            assert(refusedOnes[0].toMap().value("why").toString().contains(QLatin1String("Copy it to another folder of the stick")));
            for (const fs::path &each : notMusic) {
                assert(fs::remove(each));
            }
            fs::remove_all(stick.root / ".Trashes");
            fs::remove(stick.root / "Engine Library" / "Music" / "from engine.wav");
            fs::remove(stick.root / "at the root.wav");

            writeWav(computer / "e gone.wav", 44100, 5);
            assert(offer(QVariantList{pathToQString(computer / "e gone.wav")}, QString(), false));
            assert(session->pendingCount() == 1);
            fs::remove(computer / "e gone.wav");
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            const QString error = session->lastSummary().value("error").toString();
            assert(error.contains(QLatin1String("e gone.wav")) && !testing::namesPath(error.toStdString(), computer));
            std::ifstream in(stick.root / "Seabass" / "seabass.log", std::ios::binary);
            const std::string log((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            assert(log.find("from a one.wav to") != std::string::npos && "an import names its source by name");
            assert(log.find("e gone.wav is not a file that can be read") != std::string::npos);
            assert(!testing::namesPath(log, computer) && "no folder of the computer in the stick's log");
            controller.dropStaged();
            assert(session->pendingCount() == 0);
        }
        std::cout << "case 8b (a file on the stick in no library is not added, and says so; the stick's log names sources "
                     "by name only) OK\n";

        // 9. A file with a picture in its tags: the cover in all three
        //    libraries, as rekordbox's two squares under the ids of the rows
        //    made for it and as Engine's own; a file without one has none.
        //    Undo takes the pictures away with the track.
        {
            QImage drawn(300, 200, QImage::Format_RGB32);
            drawn.fill(QColor(200, 40, 40));
            for (int y = 0; y < 200; ++y) {
                for (int x = 0; x < 50; ++x) {
                    drawn.setPixelColor(x, y, QColor(20, 20, 220));  // the left edge, cut away by the square
                }
            }
            QByteArray png;
            QBuffer buffer(&png);
            buffer.open(QIODevice::WriteOnly);
            assert(drawn.save(&buffer, "PNG"));
            writeWavWithCover(computer / "f covered.wav", 44100, 6, png.toStdString());
            writeWav(computer / "g bare.wav", 44100, 7);
            const QVariantList two{pathToQString(computer / "f covered.wav"), pathToQString(computer / "g bare.wav")};
            assert(offer(two, QStringLiteral("Mixed"), false));
            assert(controller.lastResult().value("staged").toInt() == 2);
            const auto pictures = [&] {
                std::vector<std::string> names;
                std::error_code ec;
                for (const auto &entry : fs::recursive_directory_iterator(stick.pioneer / "Artwork", ec)) {
                    if (entry.is_regular_file()) {
                        names.push_back(pathToUtf8(entry.path().filename()));
                    }
                }
                std::sort(names.begin(), names.end());
                return names;
            };
            const std::vector<std::string> picturesBefore = pictures();
            const auto enginePictures = [&] {
                std::vector<std::string> files;
                std::error_code ec;
                for (const auto &entry : fs::recursive_directory_iterator(pathFromUtf8(stick.engineUtf8()) / "Artwork", ec)) {
                    if (entry.is_regular_file()) {
                        files.push_back(pathToUtf8(entry.path()));
                    }
                }
                return files;
            };
            const std::vector<std::string> enginePicturesBefore = enginePictures();
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            if (!session->lastSummary().value("error").toString().isEmpty()) {
                std::cerr << "save: " << session->lastSummary().value("error").toString().toStdString() << "\n";
            }
            assert(session->lastSummary().value("written").toInt() == 4);
            const std::string a = coverOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)), "f covered.wav");
            const std::string b = coverOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)), "f covered.wav");
            // Engine's: the one file new under its Artwork folder.
            std::string e;
            for (const std::string &file : enginePictures()) {
                if (std::find(enginePicturesBefore.begin(), enginePicturesBefore.end(), file) == enginePicturesBefore.end()) {
                    assert(e.empty() && "one cover for the one track that has one");
                    e = file;
                }
            }
            assert(!e.empty() && "Engine keeps the cover as a file in this library");
            const auto small = [](const std::string &file) { return QImage(QString::fromStdString(file)); };
            const auto medium = [](const std::string &file) {
                return QImage(QString::fromStdString(file.substr(0, file.size() - 4) + "_m.jpg"));
            };
            const auto nameOf = [](const std::string &file) { return pathToUtf8(pathFromUtf8(file).filename()); };
            // The rows name files of their own id, each library its letter.
            // A file on the computer's file system, in its separators: the
            // stick's own '/' spelling is compared in generic form (#208).
            assert(nameOf(a).front() == 'a' && nameOf(b).front() == 'b'
                   && pathToGenericUtf8(pathFromUtf8(a)).find("/PIONEER/Artwork/0") != std::string::npos);
            for (const std::string &file : {a, b}) {
                assert(small(file).size() == QSize(80, 80) || medium(file).size() == QSize(80, 80));
                const std::string smallFile = nameOf(file).find("_m") == std::string::npos ? file : file.substr(0, file.size() - 6) + ".jpg";
                assert(small(smallFile).size() == QSize(80, 80) && medium(smallFile).size() == QSize(240, 240));
                // The middle square: red to its left edge, the blue strip gone.
                const QColor edge = medium(smallFile).pixelColor(2, 120);
                assert(edge.red() > 150 && edge.blue() < 100);
            }
            const QImage engines(QString::fromStdString(e));
            assert(engines.size() == QSize(200, 200) && engines.pixelColor(2, 100).red() > 150);
            assert(coverOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)), "g bare.wav").empty());
            assert(coverOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)), "g bare.wav").empty());
            assert(pictures().size() == picturesBefore.size() + 4);

            finished.clear();
            session->undoLastSave();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            for (const std::string &name : pictures()) {
                if (std::find(picturesBefore.begin(), picturesBefore.end(), name) == picturesBefore.end()) {
                    std::cerr << "left after Undo: " << name << std::endl;
                }
            }
            if (fs::exists(pathFromUtf8(e))) {
                std::cerr << "left after Undo: " << e << std::endl;
            }
            assert(pictures() == picturesBefore && !fs::exists(pathFromUtf8(e)));
            assert(coverOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)), "f covered.wav") == "no such track");
            std::cout << "case 9 (a picture in the tags: 80 and 240 pixel squares for both rekordbox libraries, Engine's own "
                         "cover, none for a file without; Undo takes them away) OK\n";
        }

        // 9b. Two files with a picture each in one save: each its own rows
        //     and files, each its own picture.
        {
            const auto pngOf = [](const QColor &colour) {
                QImage drawn(120, 120, QImage::Format_RGB32);
                drawn.fill(colour);
                QByteArray png;
                QBuffer buffer(&png);
                buffer.open(QIODevice::WriteOnly);
                assert(drawn.save(&buffer, "PNG"));
                return png.toStdString();
            };
            writeWavWithCover(computer / "i red.wav", 44100, 8, pngOf(QColor(220, 30, 30)));
            writeWavWithCover(computer / "j green.wav", 44100, 9, pngOf(QColor(30, 200, 30)));
            assert(offer(QVariantList{pathToQString(computer / "i red.wav"), pathToQString(computer / "j green.wav")}, QString(),
                         false));
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            assert(session->lastSummary().value("written").toInt() == 2);
            const auto colourOf = [](const std::string &file) {
                return QImage(QString::fromStdString(file.substr(0, file.size() - 4) + "_m.jpg")).pixelColor(120, 120);
            };
            for (const bool one : {false, true}) {
                std::string red, green;
                if (one) {
                    infrastructure::onelibrary::OneLibraryReader reader(pathToUtf8(stick.pioneer));
                    red = coverOf(reader, "i red.wav");
                    green = coverOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)), "j green.wav");
                } else {
                    red = coverOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)), "i red.wav");
                    green = coverOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)), "j green.wav");
                }
                assert(!red.empty() && !green.empty() && red != green);
                assert(colourOf(red).red() > 150 && colourOf(red).green() < 100);
                assert(colourOf(green).green() > 150 && colourOf(green).red() < 100);
            }
            finished.clear();
            session->undoLastSave();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            std::cout << "case 9b (two covers in one save: two artwork rows and two pictures in each rekordbox library) OK\n";
        }

        // 10. Seabass's own analysis: a 30 s track with a kick at 125 BPM
        //     gets a beat grid and waveforms in every library, the rows the
        //     grid's tempo, and new analysis files that Undo takes away.
        {
            writeBeatWav(computer / "h beat.wav", 30, 125.0);
            assert(offer(QVariantList{pathToQString(computer / "h beat.wav")}, QString(), false));
            result = controller.lastResult();
            std::cerr << "  analysed " << result.value("analysed").toInt() << ", with grid " << result.value("withGrid").toInt()
                      << std::endl;
            assert(result.value("staged").toInt() == 1 && result.value("analysed").toInt() == 1);
            assert(result.value("withGrid").toInt() == 1);
            const auto analysisFiles = [&] {
                std::vector<std::string> files;
                std::error_code ec;
                for (const auto &entry : fs::recursive_directory_iterator(stick.pioneer / "USBANLZ", ec)) {
                    if (entry.is_regular_file()) {
                        files.push_back(pathToUtf8(entry.path()));
                    }
                }
                std::sort(files.begin(), files.end());
                return files;
            };
            // The folder the track's analysis would go to first is taken by
            // a file nothing names: left as it is, the track goes elsewhere.
            std::unordered_set<std::string> inUse;
            for (const std::string &file : analysisFiles()) {
                inUse.insert("/PIONEER/" + pathToGenericUtf8(fs::relative(pathFromUtf8(file), stick.pioneer)));
            }
            const std::string first =
                infrastructure::rekordbox::newAnlzPathFor("/Contents/UnknownArtist/track_import_controller_computer/h beat.wav", inUse);
            const fs::path planted = stick.root / pathFromUtf8(first.substr(1, first.size() - 4) + "EXT");
            fs::create_directories(planted.parent_path());
            std::ofstream(planted, std::ios::binary) << "somebody else's";
            const std::vector<std::string> analysisBefore = analysisFiles();
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            if (!session->lastSummary().value("error").toString().isEmpty()) {
                std::cerr << "save: " << session->lastSummary().value("error").toString().toStdString() << "\n";
            }
            assert(session->lastSummary().value("written").toInt() == 1);
            assert(analysisFiles().size() == analysisBefore.size() + 3);
            {
                std::ifstream in(planted, std::ios::binary);
                const std::string kept((std::istreambuf_iterator<char>(in)), {});
                assert(kept == "somebody else's" && fs::is_regular_file(planted));
                assert(!fs::exists(planted.parent_path() / "ANLZ0000.DAT") && "nothing was written beside it");
            }

            const auto rowOf = [](auto &&reader) {
                for (const auto &track : reader.readAll()) {
                    if (pathToUtf8(pathFromUtf8(track.filePath).filename()) == "h beat.wav") {
                        return track;
                    }
                }
                assert(false && "the track is in the library");
                return domain::Track{};
            };
            // Beats 480 ms apart, the first on the first kick, to the end.
            const auto checkGrid = [](const std::vector<domain::Beat> &beats, const char *library) {
                std::cerr << "  " << library << ": " << beats.size() << " beats, first at "
                          << (beats.empty() ? -1.0 : beats.front().timeMs) << " ms" << std::endl;
                assert(beats.size() >= 55 && beats.size() <= 64);
                for (std::size_t i = 1; i < beats.size(); ++i) {
                    assert(std::abs(beats[i].timeMs - beats[i - 1].timeMs - 480.0) < 2.0);
                }
                // On a kick: 250 ms and every 480 after it.
                const double phase = std::fmod(beats.front().timeMs - 250.0 + 4800.0, 480.0);
                assert(std::min(phase, 480.0 - phase) < 12.0);
            };
            const domain::Track rekordboxRow = rowOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)));
            const domain::Track oneRow = rowOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)));
            // In the players' folder, beside the file nothing names, as
            // rekordbox numbers a second track's (#550).
            assert(rekordboxRow.analysisFile == first.substr(0, first.rfind('/')) + "/ANLZ0001.DAT");
            assert(oneRow.analysisFile == rekordboxRow.analysisFile);
            const domain::Track engineRow = rowOf(infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()));
            std::cerr << "  bpm " << rekordboxRow.bpm << " | " << oneRow.bpm << " | " << engineRow.bpm << std::endl;
            assert(std::abs(rekordboxRow.bpm - 125.0) < 0.3 && std::abs(oneRow.bpm - 125.0) < 0.3
                   && std::abs(engineRow.bpm - 125.0) < 0.3);
            checkGrid(infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer), rekordboxRow.sourceId), "rekordbox");
            checkGrid(infrastructure::engine::readBeatGrid(stick.engineUtf8(), engineRow.sourceId), "Engine");
            const auto sections = infrastructure::rekordbox::readWaveformSections(pathToUtf8(stick.pioneer), rekordboxRow.sourceId);
            assert(sections.threeBandPreview && sections.colourPreview && sections.scrollEntries
                   && *sections.scrollEntries == 30 * 150);
            // A kick is bass: the low band of the three-band preview is its
            // loudest.
            {
                long low = 0, mid = 0, high = 0;
                const std::string &body = *sections.threeBandPreview;
                for (std::size_t i = 0; i + 2 < body.size(); i += 3) {
                    low += static_cast<unsigned char>(body[i]);
                    mid += static_cast<unsigned char>(body[i + 1]);
                    high += static_cast<unsigned char>(body[i + 2]);
                }
                std::cerr << "  preview low/mid/high " << low << " " << mid << " " << high << std::endl;
                assert(low > 0 && low > mid && low > high);
            }
            finished.clear();
            session->undoLastSave();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            assert(analysisFiles() == analysisBefore);
            std::cout << "case 10 (a 125 BPM click track: analysed, the grid on the kicks in rekordbox's files and in Engine, "
                         "the tempo in all three rows, a bass-heavy preview; Undo takes the analysis files away) OK\n";
        }

        // 10b. A player's own file for the track in the players' folder
        //      (#550): replaced by the track's, the cue a DJ saved on the
        //      player carried over, and Undo puts the player's file back.
        //      Made from one a player wrote (tests/fixtures/player_anlz_stubs),
        //      its PPTH this track's.
        {
            const std::string path = "/Contents/UnknownArtist/track_import_controller_computer/s stub.wav";
            const std::string folder = infrastructure::rekordbox::anlzFolderFor(path);
            assert(folder == "/PIONEER/USBANLZ/P01A/0002CF8E");
            infrastructure::rekordbox::AnlzFile stub = infrastructure::rekordbox::AnlzFile::readRaw(
                pathToUtf8(fixture.parent_path() / "player_anlz_stubs" / "P076" / "0001FF6E" / "ANLZ0000.DAT"));
            for (auto &section : stub.sections) {
                if (section.fourcc == 0x50505448) {  // PPTH
                    section.rawBytes = infrastructure::rekordbox::anlzPathSection(path);
                } else if (section.fourcc == 0x50434F42
                           && infrastructure::rekordbox::readU32BE(section.rawBytes, 12) == infrastructure::rekordbox::CueListTypeHot) {
                    infrastructure::rekordbox::LegacyCueEntry entry;
                    entry.hotCueNumber = 3;
                    entry.timeMs = 7000;
                    section.rawBytes = infrastructure::rekordbox::AnlzLegacyCueCodec::encodeCues({entry}, infrastructure::rekordbox::CueListTypeHot);
                }
            }
            const std::string stubBytes = stub.toBytes();
            const fs::path planted = stick.root / pathFromUtf8(folder.substr(1)) / "ANLZ0000.DAT";
            fs::create_directories(planted.parent_path());
            {
                std::ofstream(planted, std::ios::binary) << stubBytes;
            }
            writeBeatWav(computer / "s stub.wav", 30, 125.0);
            assert(offer(QVariantList{pathToQString(computer / "s stub.wav")}, QString(), false));
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            if (!session->lastSummary().value("error").toString().isEmpty()) {
                std::cerr << "save: " << session->lastSummary().value("error").toString().toStdString() << "\n";
            }
            assert(session->lastSummary().value("written").toInt() == 1);
            domain::Track row;
            for (const auto &track : infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll()) {
                if (pathToUtf8(pathFromUtf8(track.filePath).filename()) == "s stub.wav") {
                    row = track;
                }
            }
            assert(row.analysisFile == folder + "/ANLZ0000.DAT");
            assert(infrastructure::readWholeFile(planted) != stubBytes);
            assert(fs::is_regular_file(planted.parent_path() / "ANLZ0000.EXT") && fs::is_regular_file(planted.parent_path() / "ANLZ0000.2EX"));
            assert(!infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer), row.sourceId).empty());
            std::size_t carried = 0;
            for (const domain::CuePoint &cue : row.cues) {
                std::cerr << "  cue " << (cue.kind == domain::CuePoint::Kind::Hot ? "hot " : "memory ") << cue.hotCueNumber << " at "
                          << cue.positionMs << std::endl;
                carried += cue.kind == domain::CuePoint::Kind::Hot && cue.hotCueNumber == 3 && std::abs(cue.positionMs - 7000.0) < 1.0 ? 1 : 0;
            }
            assert(carried == 1);
            finished.clear();
            session->undoLastSave();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            assert(infrastructure::readWholeFile(planted) == stubBytes);
            assert(!fs::exists(planted.parent_path() / "ANLZ0000.EXT") && !fs::exists(planted.parent_path() / "ANLZ0000.2EX"));
            fs::remove(planted);
            std::cout << "case 10b (a player's own file in the players' folder: replaced, its cue carried over, put back by Undo) OK\n";
        }

        // 10c. A track whose path gives the folder of another track's
        //      files (#550): it takes the next number, ANLZ0001, and leaves
        //      theirs as they are; also where their files are gone and only
        //      their row names ANLZ0000. The other track is one of the
        //      fixture's, the name found by trying.
        {
            std::map<std::string, std::string> theirs;  // folder -> their .DAT
            for (const auto &track : infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll()) {
                if (track.analysisFile.ends_with("/ANLZ0000.DAT")) {
                    theirs[track.analysisFile.substr(0, track.analysisFile.rfind('/'))] = track.analysisFile;
                }
            }
            std::string name, folder;
            for (int n = 0; name.empty() && n < 1000000; ++n) {
                const std::string candidate = "c" + std::to_string(n) + ".wav";
                const std::string f =
                    infrastructure::rekordbox::anlzFolderFor("/Contents/UnknownArtist/track_import_controller_computer/" + candidate);
                if (theirs.contains(f) && !fs::exists(stick.root / pathFromUtf8(f.substr(1)) / "ANLZ0001.DAT")) {
                    name = candidate;
                    folder = f;
                }
            }
            assert(!name.empty());
            std::cerr << "  " << name << " gives " << folder << ", the folder of a track of the fixture" << std::endl;
            const fs::path theirStem = stick.root / pathFromUtf8(folder.substr(1)) / "ANLZ0000";
            std::map<std::string, std::string> theirBytes;
            for (const char *extension : {".DAT", ".EXT", ".2EX"}) {
                const fs::path file = fs::path(theirStem).replace_extension(extension);
                if (fs::exists(file)) {
                    theirBytes[extension] = *infrastructure::readWholeFile(file);
                }
            }
            assert(theirBytes.contains(".DAT"));
            const auto importOnce = [&](double bpm) {
                writeBeatWav(computer / name, 30, bpm);
                assert(offer(QVariantList{pathToQString(computer / name)}, QString(), false));
                assert(controller.lastResult().value("staged").toInt() == 1);
                finished.clear();
                session->save();
                assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
                assert(session->lastSummary().value("written").toInt() == 1);
                domain::Track found;
                for (const auto &track : infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll()) {
                    if (pathToUtf8(pathFromUtf8(track.filePath).filename()) == name) {
                        found = track;
                    }
                }
                assert(found.analysisFile == folder + "/ANLZ0001.DAT");
                assert(!infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer), found.sourceId).empty());
                finished.clear();
                session->undoLastSave();
                assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
                assert(!fs::exists(fs::path(theirStem).replace_filename("ANLZ0001.DAT")));
            };
            importOnce(125.0);
            for (const auto &[extension, bytes] : theirBytes) {
                assert(infrastructure::readWholeFile(fs::path(theirStem).replace_extension(extension)) == bytes);
            }
            for (const auto &[extension, bytes] : theirBytes) {
                fs::remove(fs::path(theirStem).replace_extension(extension));
            }
            importOnce(128.0);
            assert(!fs::exists(fs::path(theirStem).replace_extension(".DAT")));
            for (const auto &[extension, bytes] : theirBytes) {
                std::ofstream(fs::path(theirStem).replace_extension(extension), std::ios::binary) << bytes;
            }
            std::cout << "case 10c (another track's folder: ANLZ0001 beside theirs, untouched; also where only their row names ANLZ0000) OK\n";
        }

        // 11. An MP3: rekordbox counts the decoder's lead-in as audio, so
        //     what the decoder hears at 1.5 s is later in rekordbox's files,
        //     by the file's own offset. The waveform is written there (and a
        //     grid would be, with it). Three seconds of two clicks have no
        //     grid, so the row keeps no tempo and Engine is left to the
        //     player.
        {
            const fs::path click = fixture.parent_path() / "mp3-click" / "click-D-lame-44100.mp3";
            assert(fs::is_regular_file(click));
            fs::copy_file(click, computer / "k click.mp3");
            const auto leadIn = infrastructure::audio::readMp3LeadIn(pathToUtf8(computer / "k click.mp3"));
            assert(leadIn.has_value());
            const double offsetMs = domain::engineToRekordboxOffsetMs(*leadIn);
            std::cerr << "  the MP3's offset: " << offsetMs << " ms" << std::endl;
            assert(offsetMs > 10.0 && "an offset of several waveform entries, or this case shows nothing");
            assert(offer(QVariantList{pathToQString(computer / "k click.mp3")}, QString(), false));
            result = controller.lastResult();
            assert(result.value("staged").toInt() == 1 && result.value("analysed").toInt() == 1
                   && result.value("withGrid").toInt() == 0);
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            assert(session->lastSummary().value("written").toInt() == 1);
            std::string id;
            for (const auto &track : infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll()) {
                if (pathToUtf8(pathFromUtf8(track.filePath).filename()) == "k click.mp3") {
                    id = track.sourceId;
                }
            }
            assert(!id.empty());
            const domain::DetailWaveform detail = infrastructure::rekordbox::readDetailWaveform(pathToUtf8(stick.pioneer), id);
            assert(detail.columns.size() > 400);
            std::size_t loudest = 0;
            const auto level = [](const domain::WaveformColumn &c) { return c.low + c.mid + c.high; };
            for (std::size_t i = 1; i < detail.columns.size(); ++i) {
                if (level(detail.columns[i]) > level(detail.columns[loudest])) {
                    loudest = i;
                }
            }
            const long expected = std::lround((1500.0 + offsetMs) * 150.0 / 1000.0);
            std::cerr << "  the click is in entry " << loudest << ", expected " << expected << " (225 as decoded)" << std::endl;
            assert(std::labs(static_cast<long>(loudest) - expected) <= 1);
            assert(infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer), id).empty());
            finished.clear();
            session->undoLastSave();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            std::cout << "case 11 (an MP3: its waveform on rekordbox's timeline, the file's own offset later than decoded) OK\n";
        }

        // 12. The tempo range of Preferences decides between a tempo and its
        //     double: a kick at 80 BPM is 80 in the default range and 160
        //     once the range is 88 to 175, read when the import starts.
        {
            // Another length each: the same bytes twice would be one track.
            const auto tempoOf = [&](const char *name, int seconds) {
                writeBeatWav(computer / name, seconds, 80.0);
                assert(offer(QVariantList{pathToQString(computer / name)}, QString(), false));
                assert(controller.lastResult().value("withGrid").toInt() == 1);
                finished.clear();
                session->save();
                assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
                assert(session->lastSummary().value("written").toInt() == 1);
                for (const auto &track : infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll()) {
                    if (pathToUtf8(pathFromUtf8(track.filePath).filename()) == name) {
                        return track.bpm;
                    }
                }
                return 0.0;
            };
            const double asDefault = tempoOf("l slow.wav", 30);
            {
                QSettings settings = openSeabassSettings();
                settings.setValue(QLatin1String(AnalysisTempoRangeKey), QStringLiteral("88-175"));
                settings.sync();
            }
            const double inRange = tempoOf("m slow.wav", 31);
            std::cerr << "  80 BPM kicks: " << asDefault << " by default, " << inRange << " in 88 to 175" << std::endl;
            assert(std::abs(asDefault - 80.0) < 0.3 && std::abs(inRange - 160.0) < 0.6);
            // And what Preferences says about the grid reaches the
            // analyser: kicks that go from 120 to 126 halfway are followed,
            // and not with only static grids.
            const auto followed = [&](const char *name, int seconds) {
                writeBeatWav(computer / name, seconds, 120.0, 126.0);
                assert(offer(QVariantList{pathToQString(computer / name)}, QString(), false));
                assert(controller.lastResult().value("withGrid").toInt() == 1);
                const qsizetype count = controller.lastResult().value("followedGrids").toList().size();
                finished.clear();
                session->save();
                assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
                return count;
            };
            assert(followed("m step.wav", 90) == 1);
            {
                QSettings settings = openSeabassSettings();
                settings.setValue(QLatin1String(AnalysisStaticGridsOnlyKey), true);
                settings.sync();
            }
            assert(followed("m step static.wav", 91) == 0);
            {
                QSettings settings = openSeabassSettings();
                settings.remove(QLatin1String(AnalysisStaticGridsOnlyKey));
                // The whole BPM travels in the same value.
                assert(storedAnalysisGridOptions(settings).shape == musicanalyze::GridShape::FollowTempo);
                settings.setValue(QLatin1String(AnalysisPreferWholeBpmKey), true);
                assert(storedAnalysisGridOptions(settings).shape == musicanalyze::GridShape::PreferWholeBpm);
                settings.remove(QLatin1String(AnalysisPreferWholeBpmKey));
                settings.sync();
            }
            std::cout << "case 12 (the tempo range of Preferences: 80 BPM by default, 160 in 88 to 175) OK\n";
        }

        // 13. Several files at once, each analysed in a thread of its own:
        //     every track gets its own tempo, not a neighbour's.
        {
            const std::vector<std::pair<std::string, double>> tempos{
                {"n 100.wav", 100.0}, {"n 110.wav", 110.0}, {"n 120.wav", 120.0}, {"n 130.wav", 130.0}, {"n 140.wav", 140.0}};
            QVariantList files;
            int seconds = 32;
            for (const auto &[name, bpm] : tempos) {
                writeBeatWav(computer / name, seconds++, bpm);
                files.push_back(pathToQString(computer / name));
            }
            assert(offer(files, QString(), false));
            assert(controller.lastResult().value("withGrid").toInt() == 5);
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            assert(session->lastSummary().value("written").toInt() == 5);
            std::size_t found = 0;
            for (const auto &track : infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll()) {
                for (const auto &[name, bpm] : tempos) {
                    if (pathToUtf8(pathFromUtf8(track.filePath).filename()) == name) {
                        assert(std::abs(track.bpm - bpm) < 0.3);
                        ++found;
                    }
                }
            }
            assert(found == tempos.size());
            std::cout << "case 13 (five files analysed at once: each track its own tempo) OK\n";
        }

        // 14. The key the analyser hears goes into the rows of all three
        //     libraries where the file's tags name none; a tag's key stays.
        {
            writeChordWav(computer / "o chord.wav", 20);
            writeChordWav(computer / "o tagged.wav", 21);
            appendId3Frame(computer / "o tagged.wav", "TKEY", std::string(1, '\0') + "Dm");
            const auto heard = analyseForImport(pathToUtf8(computer / "o chord.wav"), application::CancellationToken{});
            assert(heard && !heard->key.empty());
            assert(heard->key != "Dm");
            assert(offer(QVariantList{pathToQString(computer / "o chord.wav"), pathToQString(computer / "o tagged.wav")}, QString(),
                         false));
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            assert(session->lastSummary().value("written").toInt() == 2);
            const auto keysOf = [&](auto &&reader) {
                std::map<std::string, std::string> keys;
                for (const auto &track : reader.readAll()) {
                    keys[pathToUtf8(pathFromUtf8(track.filePath).filename())] = track.key;
                }
                return keys;
            };
            const auto check = [&](const char *library, const std::map<std::string, std::string> &keys) {
                std::cerr << "  " << library << ": heard " << keys.at("o chord.wav") << ", tagged " << keys.at("o tagged.wav")
                          << std::endl;
                assert(keys.at("o chord.wav") == heard->key);
                assert(keys.at("o tagged.wav") == "Dm");
            };
            check("DeviceLibrary", keysOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer))));
            check("OneLibrary", keysOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer))));
            check("Engine", keysOf(infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8())));
            std::cout << "case 14 (the analyser's key in all three libraries, a tag's key kept) OK\n";
        }

        // 4c. A file the libraries list, offered with no playlist named:
        //     there was nothing to do for it. Taken out of Engine alone, it
        //     is on the stick but not where an import would have put it, so
        //     it is not one of the files the page calls "on the stick already".
        {
            const fs::path held = stick.root / "Contents" / "UnknownArtist" / "Deeper" / "c three.wav";
            assert(offer(QVariantList{pathToQString(held)}, QString(), false));
            QVariantList left = controller.lastResult().value("notImported").toList();
            assert(left.size() == 1 && session->pendingCount() == 0);
            assert(left[0].toMap().value("onStick").toBool());
            assert(testing::sqlExec(pathToUtf8(stick.engine / "Database2" / "m.db"),
                                    "DELETE FROM Track WHERE path LIKE '%/c three.wav';"));
            LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
            assert(offer(QVariantList{pathToQString(held)}, QString(), false));
            left = controller.lastResult().value("notImported").toList();
            assert(left.size() == 1 && session->pendingCount() == 0);
            assert(left[0].toMap().value("why").toString().contains(QLatin1String("is on the stick already")));
            assert(!left[0].toMap().value("onStick").toBool());
            assert(left[0].toMap().value("why").toString().contains(QLatin1String("but not in Engine DJ. Nothing was added. "
                                                                                  "Sync after rekordbox Export adds it to Engine DJ")));
            std::cout << "case 4c (a file only some libraries list, no playlist named: not marked as on the stick, and "
                         "which library lacks it is said) OK\n";
        }
    }


    // 15. Analyse again. Five tracks imported into a playlist and saved,
    //     one given a hot cue; then three files on the stick are replaced
    //     by audio of another tempo and chord (the same size), one by a
    //     longer file, and one is taken away. Analyse again on the
    //     playlist stages one change for each of the three and leaves the
    //     other two as they are, counted (the longer file is not the one
    //     its rows describe); staging again replaces, Take back takes them
    //     all. Saved: the new tempo and grid in all three libraries, the
    //     hot cue still there, every key a row has kept (the analyser's
    //     and a tag's), the analyser's key only in rows that name none and
    //     whose writer can take it, a .2EX that was gone made again. A
    //     second Analyse again is not taken for a grid moved on the
    //     player.
    if (runs(2)) {
        const std::vector<double> aMinor{110.0, 130.81, 164.81, 220.0, 261.63, 329.63};
        const std::vector<double> eMinor{82.41, 98.0, 123.47, 164.81, 196.0, 246.94};
        writeBeatChordWav(computer / "p plain.wav", 30, 120.0, aMinor);
        writeBeatChordWav(computer / "p tagged.wav", 31, 120.0, aMinor);
        appendId3Frame(computer / "p tagged.wav", "TKEY", std::string(1, '\0') + "Dm");
        writeBeatChordWav(computer / "p gone.wav", 32, 120.0, aMinor);
        writeBeatChordWav(computer / "p bigger.wav", 34, 120.0, aMinor);
        assert(offer(QVariantList{pathToQString(computer / "p plain.wav"), pathToQString(computer / "p tagged.wav"),
                                  pathToQString(computer / "p gone.wav"), pathToQString(computer / "p bigger.wav")},
                     QStringLiteral("Again"), true));
        assert(controller.lastResult().value("withGrid").toInt() == 4);
        finished.clear();
        session->save();
        assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
        assert(session->lastSummary().value("written").toInt() == 4 + 1 + 4);
        // One more whose rows name no key: imported with a grid and the
        // analysis's key left out, through the import's own worker.
        {
            writeBeatChordWav(computer / "p keyless.wav", 33, 120.0, aMinor);
            ImportRequest request;
            request.offered = {pathToUtf8(computer / "p keyless.wav")};
            request.rekordboxPath = pioneer;
            request.enginePath = engine;
            request.playlist = ImportPlaylist{"Again", false, std::nullopt};
            request.date = "2026-11-26";
            request.analyser = [](const std::string &file, const application::CancellationToken &cancel, std::string *) {
                auto made = analyseForImport(file, cancel, domain::GridOptions{.tempoRange = {.lowestBpm = 88.0, .highestBpm = 175.0}});
                auto keyless = std::make_shared<ImportAnalysis>(*made);
                keyless->key.clear();
                return std::shared_ptr<const ImportAnalysis>(keyless);
            };
            const PreparedImport prepared = prepareTrackImport(request, application::CancellationToken{});
            assert(prepared.refusal.empty() && prepared.withGrid == 1);
            assert(session->stageAll(prepared.staged.changes));
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            assert(session->lastSummary().value("written").toInt() == 2);
        }

        const auto rowOf = [](auto &&reader, const std::string &name) {
            for (const auto &track : reader.readAll()) {
                if (pathToUtf8(pathFromUtf8(track.filePath).filename()) == name) {
                    return track;
                }
            }
            assert(false && "the track is in the library");
            return domain::Track{};
        };
        const auto pdbRow = [&](const std::string &name) {
            return rowOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)), name);
        };
        const auto oneRow = [&](const std::string &name) {
            return rowOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)), name);
        };
        const auto engineRow = [&](const std::string &name) {
            return rowOf(infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()), name);
        };
        const domain::Track plainBefore = pdbRow("p plain.wav");
        const std::string engineKeyBefore = engineRow("p plain.wav").key;
        assert(!plainBefore.key.empty() && !engineKeyBefore.empty());
        std::cerr << "  keyless after the import: '" << pdbRow("p keyless.wav").key << "' '" << oneRow("p keyless.wav").key
                  << "' '" << engineRow("p keyless.wav").key << "'" << std::endl;
        assert(pdbRow("p keyless.wav").key.empty() && oneRow("p keyless.wav").key.empty()
               && engineRow("p keyless.wav").key.empty());

        // A hot cue through the app's own cue writer.
        assert(session->stage(std::make_unique<AddCueChange>(
            QStringLiteral("rekordbox"), pioneer, QString::fromStdString(plainBefore.sourceId), 1234.0,
            QStringLiteral("hot"), 2, QStringLiteral("#FF0000"), QStringLiteral("drop"), false, 0.0,
            QStringLiteral("p plain"))));
        finished.clear();
        session->save();
        assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
        assert(session->lastSummary().value("written").toInt() == 1);
        const auto hasTheCue = [](const domain::Track &track) {
            for (const auto &cue : track.cues) {
                if (cue.kind == domain::CuePoint::Kind::Hot && cue.hotCueNumber == 2
                    && std::abs(cue.positionMs - 1234.0) < 1.0) {
                    return true;
                }
            }
            return false;
        };
        assert(hasTheCue(pdbRow("p plain.wav")) && hasTheCue(oneRow("p plain.wav")));

        // The files on the stick, replaced; one gone; one .2EX gone.
        const fs::path onStick = stick.root / "Contents" / "UnknownArtist" / "track_import_controller_computer";
        writeBeatChordWav(onStick / "p plain.wav", 30, 140.0, eMinor);
        writeBeatChordWav(onStick / "p tagged.wav", 31, 140.0, eMinor);
        appendId3Frame(onStick / "p tagged.wav", "TKEY", std::string(1, '\0') + "Dm");
        fs::remove(onStick / "p gone.wav");
        writeBeatChordWav(onStick / "p keyless.wav", 33, 140.0, eMinor);
        writeBeatChordWav(onStick / "p bigger.wav", 35, 140.0, eMinor);
        const std::string plainDat = plainBefore.analysisFile;
        assert(!plainDat.empty());
        const fs::path plainTwoEx = stick.root / pathFromUtf8(plainDat.substr(1, plainDat.size() - 4) + "2EX");
        assert(fs::is_regular_file(plainTwoEx));
        fs::remove(plainTwoEx);
        const auto heard = analyseForImport(pathToUtf8(onStick / "p plain.wav"), application::CancellationToken{});
        assert(heard && !heard->key.empty() && heard->key != plainBefore.key && heard->key != "Dm");
        std::cerr << "  key before " << plainBefore.key << ", heard now " << heard->key << std::endl;

        QSignalSpy reanalysed(&controller, &TrackImportController::reanalysisReady);
        const auto analyseAgain = [&] {
            const int before = reanalysed.count();
            assert(controller.analyseAgain(pioneer, engine, QStringLiteral("Again")));
            assert(controller.busy() && controller.reanalysingPlaylist() == QLatin1String("Again"));
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
            if (!controller.errorMessage().isEmpty()) {
                std::cerr << controller.errorMessage().toStdString() << "\n";
            }
            return reanalysed.count() > before;
        };
        assert(analyseAgain());
        QVariantMap again = controller.lastReanalysis();
        std::cerr << "  analysed " << again.value("analysed").toInt() << ", left " << again.value("leftAlone").toInt()
                  << std::endl;
        assert(again.value("analysed").toInt() == 3 && again.value("leftAlone").toInt() == 2);
        assert(again.value("playlist").toString() == QLatin1String("Again"));
        assert(session->pendingCount() == 3 && controller.reanalysisCount(QStringLiteral("Again")) == 3);
        // While it runs, an import waits.
        assert(controller.analyseAgain(pioneer, engine, QStringLiteral("Again")));
        const QVariantList one{pathToQString(computer / "d four.wav")};
        assert(!controller.importFiles(pioneer, engine, one, QString(), false));
        assert(controller.errorMessage().contains(QLatin1String("analysed again")));
        assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
        // Twice: still one change a track.
        assert(session->pendingCount() == 3 && controller.reanalysisCount(QStringLiteral("Again")) == 3);
        controller.dropReanalysis(QStringLiteral("Again"));
        assert(session->pendingCount() == 0 && controller.reanalysisCount(QStringLiteral("Again")) == 0);
        // Asked by its titles, the run is that playlist's alone: another
        // that reads the same counts none and takes back none (#324).
        {
            const QString path = QStringLiteral("Again");
            const QStringList its{path};
            const QStringList anothers{QStringLiteral("Ag"), QStringLiteral("ain")};
            assert(controller.analyseAgain(pioneer, engine, path, its));
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
            const int ownCount = controller.reanalysisCount(path, its);
            const int othersCount = controller.reanalysisCount(path, anothers);
            controller.dropReanalysis(path, anothers);
            const int left = session->pendingCount();
            std::cerr << "  by titles: own " << ownCount << ", another's " << othersCount << ", left after its take back "
                      << left << std::endl;
            assert(ownCount == 3 && othersCount == 0 && left == 3);
            assert(controller.lastReanalysis().value("playlistName").toString() == path && "shown by its name");
            // The result's own Take back names the run by what it was given.
            controller.dropReanalysis(controller.lastReanalysis().value("playlist").toString());
            assert(session->pendingCount() == 0);
        }
        assert(analyseAgain() && session->pendingCount() == 3);
        // An import waits for them, and says so.
        assert(!controller.importFiles(pioneer, engine, one, QString(), false));
        std::cerr << "  import: " << controller.errorMessage().toStdString() << std::endl;
        assert(controller.errorMessage().contains(QLatin1String("Tracks analysed again are waiting to be saved")));
        std::cout << "case 15a (Analyse again: three staged, the missing file and the one of another size left as they "
                     "are and counted, again replaces, Take back takes them all) OK\n";

        // 15b. Analyse again for All tracks (an empty playlist): every track
        //     of the library, each once however many playlists hold it (p
        //     plain is put into a second playlist first), and the take-back
        //     drops them all.
        controller.dropReanalysis(QStringLiteral("Again"));
        assert(session->pendingCount() == 0 && controller.reanalysisCount(QStringLiteral("Again")) == 0);
        {
            const QStringList allThree{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"),
                                       QStringLiteral("engine")};
            assert(session->stage(std::make_unique<CreatePlaylistChange>(pioneer, engine, "Twice", allThree)));
            assert(session->stage(std::make_unique<AddToPlaylistChange>(pioneer, engine, "Twice",
                                                                         pathToUtf8(onStick / "p plain.wav"),
                                                                         QStringLiteral("p plain"), allThree)));
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            assert(session->pendingCount() == 0);
            assert(playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)), "Twice")
                   == std::vector<std::string>{"p plain.wav"});
        }
        {
            const int before = reanalysed.count();
            assert(controller.analyseAgain(pioneer, engine, QString()));
            assert(controller.busy() && controller.reanalysingAllTracks()
                   && controller.reanalysingPlaylist().isEmpty());
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
            if (!controller.errorMessage().isEmpty()) {
                std::cerr << controller.errorMessage().toStdString() << "\n";
            }
            assert(reanalysed.count() > before);
            QVariantMap all = controller.lastReanalysis();
            std::cerr << "  all tracks: analysed " << all.value("analysed").toInt() << ", left "
                      << all.value("leftAlone").toInt() << std::endl;
            assert(all.value("playlist").toString().isEmpty());
            // The three with audio on the stick of the right size; the
            // fixture's tracks have no files, and the gone and the bigger
            // are left as they are. p plain is in two playlists and is
            // staged once.
            assert(all.value("analysed").toInt() == 3 && all.value("leftAlone").toInt() >= 2);
            assert(session->pendingCount() == 3);
            assert(controller.reanalysisCount(QString()) == 3);
            assert(controller.reanalysisCount(QStringLiteral("Again")) == 0
                   && controller.reanalysisCount(QStringLiteral("Twice")) == 0);
            controller.dropReanalysis(QString());
            assert(session->pendingCount() == 0 && controller.reanalysisCount(QString()) == 0);
            std::cout << "case 15b (Analyse again for All tracks: every track of the library staged once, a track of "
                         "two playlists once, Take back drops them all) OK\n";

            // 15b2. Analyse again for one track, from its row's menu: the
            //     prepare takes that file's rows alone, whatever playlists
            //     hold it; a file gone from the stick is left as it is with
            //     the reason, one no library lists is refused, and the
            //     controller refuses a row with no file at once. Staged, the
            //     one change is kept under the track's own key, apart from
            //     the playlists', and Take back drops it.
            {
                const auto oneTrack = [&](const fs::path &file) {
                    ReanalysisRequest request;
                    request.rekordboxPath = pioneer;
                    request.enginePath = engine;
                    request.playlist = "Again";
                    request.filePath = pathToUtf8(file);
                    request.analyser = [](const std::string &f, const application::CancellationToken &c,
                                          std::string *whyNot) { return analyseForImport(f, c, {}, whyNot); };
                    return prepareReanalysis(request, application::CancellationToken{});
                };
                const PreparedReanalysis plain = oneTrack(onStick / "p plain.wav");
                std::cerr << "  one track: refusal '" << plain.refusal << "', tracks " << plain.tracks << ", changes "
                          << plain.changes.size() << ", left " << plain.leftAlone.size() << std::endl;
                assert(plain.refusal.empty() && plain.tracks == 1 && plain.changes.size() == 1 && plain.leftAlone.empty());
                assert(application::normalizedPathKey(plain.changes.front()->audioFile())
                       == application::normalizedPathKey(pathToUtf8(onStick / "p plain.wav")));
                const PreparedReanalysis gone = oneTrack(onStick / "p gone.wav");
                assert(gone.refusal.empty() && gone.tracks == 1 && gone.changes.empty() && gone.leftAlone.size() == 1);
                assert(gone.leftAlone.front().why == "is not on the stick");
                const PreparedReanalysis unlisted = oneTrack(onStick / "never listed.wav");
                std::cerr << "  unlisted: " << unlisted.refusal << std::endl;
                assert(!unlisted.refusal.empty() && unlisted.changes.empty() && unlisted.tracks == 0);
                // A path of blanks names no track: refused, never read as "All tracks".
                const PreparedReanalysis blank = oneTrack(fs::path("   "));
                assert(!blank.refusal.empty() && blank.changes.empty() && blank.tracks == 0);

                assert(!controller.analyseTrackAgain(pioneer, engine, QString()));
                assert(!controller.busy() && !controller.errorMessage().isEmpty());
                const QString plainFile = pathToQString(onStick / "p plain.wav");
                const QString key = TrackImportController::trackReanalysisKey(plainFile);
                int before = reanalysed.count();
                assert(controller.analyseTrackAgain(pioneer, engine, plainFile));
                assert(controller.busy() && controller.reanalysingTrack() == QLatin1String("p plain.wav")
                       && controller.reanalysingPlaylist().isEmpty() && !controller.reanalysingAllTracks());
                assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
                assert(controller.errorMessage().isEmpty() && reanalysed.count() > before);
                assert(controller.reanalysingTrack().isEmpty());
                const QVariantMap track = controller.lastReanalysis();
                assert(track.value("analysed").toInt() == 1 && track.value("leftAlone").toInt() == 0);
                assert(track.value("track").toString() == QLatin1String("p plain.wav"));
                assert(track.value("playlist").toString() == key);
                assert(session->pendingCount() == 1 && controller.reanalysisCount(key) == 1);
                assert(controller.reanalysisCount(QStringLiteral("Again")) == 0 && controller.reanalysisCount(QString()) == 0);
                controller.dropReanalysis(key);
                assert(session->pendingCount() == 0 && controller.reanalysisCount(key) == 0);
                // No library lists it: the prepare's refusal, said, nothing staged.
                before = reanalysed.count();
                assert(controller.analyseTrackAgain(pioneer, engine, pathToQString(onStick / "never listed.wav")));
                assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
                assert(controller.errorMessage() == QString::fromStdString(unlisted.refusal));
                assert(reanalysed.count() == before && session->pendingCount() == 0);
                std::cout << "case 15b2 (Analyse again for one track: that file alone, one gone left as it is, one "
                             "no library lists refused, a row with no file refused at once, kept under its own key "
                             "and taken back) OK\n";
            }
            // The playlist's own run again, for the save below.
            assert(analyseAgain() && session->pendingCount() == 3);
        }

        finished.clear();
        session->save();
        assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
        if (!session->lastSummary().value("error").toString().isEmpty()) {
            std::cerr << "save: " << session->lastSummary().value("error").toString().toStdString() << "\n";
        }
        assert(session->lastSummary().value("written").toInt() == 3);
        assert(session->pendingCount() == 0 && controller.reanalysisCount(QStringLiteral("Again")) == 0);

        const auto checkGrid = [](const std::vector<domain::Beat> &beats, double spacing, const char *library) {
            std::cerr << "  " << library << ": " << beats.size() << " beats, "
                      << (beats.size() > 1 ? beats[1].timeMs - beats[0].timeMs : 0.0) << " ms apart" << std::endl;
            assert(beats.size() > 20);
            for (std::size_t i = 1; i < beats.size(); ++i) {
                assert(std::abs(beats[i].timeMs - beats[i - 1].timeMs - spacing) < 2.0);
            }
        };
        for (const char *name : {"p plain.wav", "p tagged.wav", "p keyless.wav"}) {
            const domain::Track d = pdbRow(name);
            const domain::Track o = oneRow(name);
            const domain::Track e = engineRow(name);
            std::cerr << "  " << name << " bpm " << d.bpm << " | " << o.bpm << " | " << e.bpm << std::endl;
            assert(std::abs(d.bpm - 140.0) < 0.3 && std::abs(o.bpm - 140.0) < 0.3 && std::abs(e.bpm - 140.0) < 0.3);
            checkGrid(infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer), d.sourceId), 60000.0 / 140.0,
                      "rekordbox");
            checkGrid(infrastructure::engine::readBeatGrid(stick.engineUtf8(), e.sourceId), 60000.0 / 140.0, "Engine");
        }
        // The cue stayed, in both rekordbox libraries.
        assert(hasTheCue(pdbRow("p plain.wav")) && hasTheCue(oneRow("p plain.wav")));
        // The key: every key a row has stays, the analyser's of the import
        // as a tag's.
        assert(pdbRow("p plain.wav").key == plainBefore.key && oneRow("p plain.wav").key == plainBefore.key);
        assert(engineRow("p plain.wav").key == engineKeyBefore);
        assert(pdbRow("p tagged.wav").key == "Dm" && oneRow("p tagged.wav").key == "Dm");
        assert(engineRow("p tagged.wav").key == "Dm");
        // Rows with none take the analyser's where the writer can: not
        // Engine's analysed row, whose key lives in the analysis record
        // (ReanalyseTrackChange says why).
        const auto heardKeyless = analyseForImport(pathToUtf8(onStick / "p keyless.wav"), application::CancellationToken{});
        assert(heardKeyless && !heardKeyless->key.empty());
        std::cerr << "  keyless now: " << pdbRow("p keyless.wav").key << " | " << oneRow("p keyless.wav").key << " | '"
                  << engineRow("p keyless.wav").key << "', heard " << heardKeyless->key << std::endl;
        assert(pdbRow("p keyless.wav").key == heardKeyless->key && oneRow("p keyless.wav").key == heardKeyless->key);
        assert(engineRow("p keyless.wav").key.empty());
        assert(fs::is_regular_file(plainTwoEx));
        // The track that is gone, and the one of another size, are as they
        // were.
        assert(std::abs(pdbRow("p gone.wav").bpm - 120.0) < 0.3);
        assert(std::abs(pdbRow("p bigger.wav").bpm - 120.0) < 0.3 && std::abs(engineRow("p bigger.wav").bpm - 120.0) < 0.3);
        // The save's log names the track and what each library got.
        {
            std::ifstream in(stick.root / "Seabass" / "seabass.log", std::ios::binary);
            std::string line;
            std::string found;
            while (std::getline(in, line)) {
                if (line.find("track-reanalysis: analysed") != std::string::npos
                    && line.find("p plain.wav") != std::string::npos) {
                    found = line;
                }
            }
            std::cerr << "  log: " << found << std::endl;
            assert(found.find("export.pdb: tempo of 1 row(s), keys left as they are") != std::string::npos);
            assert(found.find("exportLibrary.db: tempo of 1 row(s), keys left as they are") != std::string::npos);
            assert(found.find("Engine id") != std::string::npos && found.find("grid written") != std::string::npos);
            assert(found.find(".2EX made") != std::string::npos);
        }
        std::cout << "case 15b (saved: 140 BPM and its grid in all three libraries, the hot cue kept, every key a row has "
                     "kept, the analyser's only into rows with none, a missing .2EX made) OK\n";

        // Once more at another tempo: the grid Seabass wrote last time is
        // known for its own, not taken for one moved on the player.
        writeBeatChordWav(onStick / "p plain.wav", 30, 125.0, eMinor);
        // A tempo out of step with a grid that is the new one already: the
        // tempo goes in all the same.
        const std::string taggedEngineId = engineRow("p tagged.wav").sourceId;
        assert(testing::sqlExec(pathToUtf8(stick.engine / "Database2" / "m.db"),
                                "UPDATE Track SET bpm = 100, bpmAnalyzed = 100 WHERE id = " + taggedEngineId));
        assert(std::abs(engineRow("p tagged.wav").bpm - 100.0) < 0.01);
        assert(analyseAgain() && controller.lastReanalysis().value("analysed").toInt() == 3);
        finished.clear();
        session->save();
        assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
        assert(session->lastSummary().value("written").toInt() == 3);
        const domain::Track e = engineRow("p plain.wav");
        std::cerr << "  again at 125: Engine bpm " << e.bpm << std::endl;
        assert(std::abs(e.bpm - 125.0) < 0.3 && std::abs(pdbRow("p plain.wav").bpm - 125.0) < 0.3);
        checkGrid(infrastructure::engine::readBeatGrid(stick.engineUtf8(), e.sourceId), 480.0, "Engine");
        assert(hasTheCue(pdbRow("p plain.wav")));
        std::cerr << "  tagged, its grid the same already: Engine bpm " << engineRow("p tagged.wav").bpm << std::endl;
        assert(std::abs(engineRow("p tagged.wav").bpm - 140.0) < 0.3);
        std::cout << "case 15c (Analyse again twice: Seabass's own grid replaced the second time too, and a tempo "
                     "beside a grid that is the same already put right) OK\n";
    }


    // 16. Cues on the old grid, carried onto the new one when the person
    //     asks. Two tracks, each with a hot cue on a beat and a memory cue
    //     off the beats in all three libraries; their audio replaced by
    //     the same music 40 ms later. Analyse again counts them and the
    //     review shows each cue where it is and where it would go, every
    //     switch off; all on and all off reach the changes. Saved with
    //     one track switched on: its hot cue is 40 ms later in all three
    //     libraries, its memory cue where it was; the other track's cues
    //     are untouched.
    if (runs(2) || runs(3)) {
        const std::vector<double> aMinor{110.0, 130.81, 164.81, 220.0, 261.63, 329.63};
        writeBeatChordWav(computer / "r on.wav", 30, 120.0, aMinor);
        writeBeatChordWav(computer / "r off.wav", 31, 120.0, aMinor);
        assert(offer(QVariantList{pathToQString(computer / "r on.wav"), pathToQString(computer / "r off.wav")},
                     QStringLiteral("Cues"), true));
        finished.clear();
        session->save();
        assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
        assert(session->lastSummary().value("written").toInt() == 2 + 1 + 2);
        const auto rowOf = [](auto &&reader, const std::string &name) {
            for (const auto &track : reader.readAll()) {
                if (pathToUtf8(pathFromUtf8(track.filePath).filename()) == name) {
                    return track;
                }
            }
            assert(false && "the track is in the library");
            return domain::Track{};
        };
        const auto rowsOf = [&](const std::string &name) {
            return std::vector<domain::Track>{
                rowOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)), name),
                rowOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)), name),
                rowOf(infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()), name)};
        };
        std::map<std::string, std::pair<double, double>> placed;  // name: on a beat, off the beats
        for (const char *name : {"r on.wav", "r off.wav"}) {
            const std::vector<domain::Track> rows = rowsOf(name);
            const auto grid = infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer), rows[0].sourceId);
            assert(grid.size() > 20);
            const double onBeat = std::round(grid[8].timeMs);
            const double offBeat = std::round(grid[10].timeMs) + 180.0;
            placed[name] = {onBeat, offBeat};
            for (const auto &[format, path, row] :
                 {std::tuple{QStringLiteral("rekordbox"), pioneer, rows[0]}, std::tuple{QStringLiteral("engine"), engine, rows[2]}}) {
                assert(session->stage(std::make_unique<AddCueChange>(format, path, QString::fromStdString(row.sourceId),
                                                                     onBeat, QStringLiteral("hot"), 1,
                                                                     QStringLiteral("#00FF00"), QStringLiteral("drop"),
                                                                     false, 0.0, QStringLiteral("r"))));
                assert(session->stage(std::make_unique<AddCueChange>(format, path, QString::fromStdString(row.sourceId),
                                                                     offBeat, QStringLiteral("memory"), 0, QString(),
                                                                     QString(), false, 0.0, QStringLiteral("r"))));
            }
        }
        finished.clear();
        session->save();
        assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
        if (!session->lastSummary().value("error").toString().isEmpty()) {
            std::cerr << "save: " << session->lastSummary().value("error").toString().toStdString() << "\n";
        }
        // The hot cue and the memory cue of a track, in each library, by
        // position: what each library holds now.
        const auto cueAt = [](const domain::Track &track, bool hotCue) {
            for (const auto &cue : track.cues) {
                if ((cue.kind == domain::CuePoint::Kind::Hot) == hotCue && !cue.isLoop) {
                    return cue.positionMs;
                }
            }
            return -1.0;
        };
        for (const char *name : {"r on.wav", "r off.wav"}) {
            for (const domain::Track &row : rowsOf(name)) {
                assert(std::abs(cueAt(row, true) - placed[name].first) < 1.0);
                assert(std::abs(cueAt(row, false) - placed[name].second) < 1.0);
            }
        }

        const fs::path onStick = stick.root / "Contents" / "UnknownArtist" / "track_import_controller_computer";
        writeBeatChordWav(onStick / "r on.wav", 30, 120.0, aMinor, 0.29);
        writeBeatChordWav(onStick / "r off.wav", 31, 120.0, aMinor, 0.29);
        assert(controller.analyseAgain(pioneer, engine, QStringLiteral("Cues")));
        assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
        const QVariantMap again = controller.lastReanalysis();
        std::cerr << "  cues: " << again.value("cueTracks").toInt() << " tracks, " << again.value("cuesToMove").toInt()
                  << " to move, " << again.value("gridChangedTooMuch").toInt() << " too different" << std::endl;
        assert(again.value("analysed").toInt() == 2 && again.value("cueTracks").toInt() == 2);
        assert(again.value("cuesToMove").toInt() == 2 && again.value("gridChangedTooMuch").toInt() == 0);
        assert(controller.cueReviewTooDifferent().isEmpty());

        // The review: per track its one cue on a beat, every switch off.
        QVariantList review = controller.cueReview();
        assert(review.size() == 2);
        QString onId;
        for (const QVariant &entry : review) {
            const QVariantMap track = entry.toMap();
            const bool isOn = track.value("title").toString().startsWith(QLatin1String("r on"));
            if (isOn) {
                onId = track.value("id").toString();
            }
            const auto &[onBeat, offBeat] = placed[isOn ? "r on.wav" : "r off.wav"];
            std::cerr << "  " << track.value("title").toString().toStdString() << std::endl;
            assert(!track.value("moveCues").toBool() && track.value("offBeat").toInt() == 1);
            // The review names the track's id in each library, each its
            // own (the ids are not one space), and its audio file, for the
            // cover and the play key (#304).
            {
                const std::string fileName = isOn ? "r on.wav" : "r off.wav";
                const auto idIn = [&](const std::vector<domain::Track> &rows) {
                    for (const domain::Track &row : rows) {
                        if (row.filePath.size() >= fileName.size()
                            && row.filePath.compare(row.filePath.size() - fileName.size(), fileName.size(), fileName) == 0) {
                            return QString::fromStdString(row.sourceId);
                        }
                    }
                    return QString();
                };
                const QString pdbId = idIn(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll());
                const QString oneId = idIn(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)).readAll());
                const QString engineId = idIn(infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()).readAll());
                std::cerr << "  ids " << pdbId.toStdString() << " | " << oneId.toStdString() << " | "
                          << engineId.toStdString() << std::endl;
                assert(!pdbId.isEmpty() && !oneId.isEmpty() && !engineId.isEmpty());
                const QVariantMap ids = track.value("sourceIds").toMap();
                assert(ids.value("rekordbox").toString() == pdbId);
                assert(ids.value("onelibrary").toString() == oneId);
                assert(ids.value("engine").toString() == engineId);
                assert(track.value("filePath").toString().endsWith(QString::fromStdString(fileName)));
            }
            const QVariantList rows = track.value("rows").toList();
            assert(rows.size() == 1);
            const QVariantMap row = rows[0].toMap();
            std::cerr << "  row: " << row.value("label").toString().toStdString() << " \""
                      << row.value("name").toString().toStdString() << "\" " << row.value("oldText").toString().toStdString()
                      << " to " << row.value("newText").toString().toStdString() << std::endl;
            assert(row.value("label").toString() == QLatin1String("Hot cue 1"));
            assert(row.value("oldText").toString() == ReanalyseTrackChange::clockText(onBeat));
            const int diff = row.value("diffMs").toInt();
            assert(std::abs(diff - 40) <= 3);
            assert(row.value("newText").toString() == ReanalyseTrackChange::clockText(onBeat + diff)
                   || std::abs(diff - 40) <= 3);
            // The strip: in its window, in order, the old place before the
            // new one by the move.
            const QVariantMap strip = row.value("strip").toMap();
            const double span = strip.value("spanMs").toDouble();
            assert(span > 1000.0 && strip.value("columns").toList().size() > 100);
            for (const char *grid : {"oldBeats", "newBeats"}) {
                const QVariantList beats = strip.value(grid).toList();
                assert(beats.size() >= 3);
                for (int i = 0; i < beats.size(); ++i) {
                    assert(beats[i].toDouble() >= 0.0 && beats[i].toDouble() <= span);
                    assert(i == 0 || beats[i].toDouble() > beats[i - 1].toDouble());
                }
            }
            const double oldCue = strip.value("oldCueMs").toDouble();
            const double newCue = strip.value("newCueMs").toDouble();
            assert(oldCue > 0.0 && newCue < span && std::abs(newCue - oldCue - diff) < 1.0);
        }
        assert(!onId.isEmpty());
        const auto switches = [&] {
            QStringList on;
            for (const QVariant &entry : controller.cueReview()) {
                if (entry.toMap().value("moveCues").toBool()) {
                    on << entry.toMap().value("id").toString();
                }
            }
            return on;
        };
        controller.setMoveCuesForAll(true);
        assert(switches().size() == 2);
        controller.setMoveCuesForAll(false);
        assert(switches().isEmpty());
        {
            // One switch turned is that one switch: the review is not
            // rebuilt (the QML follows moveCuesChanged alone).
            QSignalSpy rebuilt(&controller, &TrackImportController::cueReviewChanged);
            QSignalSpy choice(&controller, &TrackImportController::moveCuesChanged);
            controller.setMoveCues(onId, true);
            assert(choice.count() == 1 && choice.at(0).at(0).toString() == onId && choice.at(0).at(1).toBool());
            controller.setMoveCuesForAll(false);
            controller.setMoveCuesForAll(true);
            assert(choice.count() == 1 + 1 + 2 && rebuilt.count() == 0);
            controller.setMoveCuesForAll(false);
            controller.setMoveCues(onId, true);
        }
        assert(switches() == QStringList{onId});
        // A second Analyse again that stages nothing leaves the review of
        // the changes that still wait, switches and all.
        assert(controller.analyseAgain(pioneer, engine, QStringLiteral("No Such Playlist")));
        assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
        assert(controller.lastReanalysis().value("analysed").toInt() == 0);
        assert(controller.cueReview().size() == 2 && switches() == QStringList{onId});
        std::cout << "case 16a (cues on the old grid: counted, reviewed with old and new times and a strip, every switch "
                     "off until turned on) OK\n";

        finished.clear();
        session->save();
        assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
        if (!session->lastSummary().value("error").toString().isEmpty()) {
            std::cerr << "save: " << session->lastSummary().value("error").toString().toStdString() << "\n";
        }
        assert(session->lastSummary().value("written").toInt() == 2);
        assert(controller.cueReview().isEmpty());
        const char *libraries[] = {"DeviceLibrary", "OneLibrary", "Engine DJ"};
        for (const char *name : {"r on.wav", "r off.wav"}) {
            const bool moved = std::string(name) == "r on.wav";
            const std::vector<domain::Track> rows = rowsOf(name);
            for (std::size_t i = 0; i < rows.size(); ++i) {
                const double hotCue = cueAt(rows[i], true);
                std::cerr << "  " << name << " " << libraries[i] << ": hot cue " << placed[name].first << " to " << hotCue
                          << ", memory cue " << placed[name].second << " to " << cueAt(rows[i], false) << std::endl;
                assert(std::abs(hotCue - (placed[name].first + (moved ? 40.0 : 0.0))) < (moved ? 4.0 : 1.0));
                assert(std::abs(cueAt(rows[i], false) - placed[name].second) < 1.0);
            }
        }
        // OneLibrary's cue table, kept in step with its analysis file.
        for (const char *name : {"r on.wav", "r off.wav"}) {
            const bool moved = std::string(name) == "r on.wav";
            infrastructure::onelibrary::OneLibraryCueWriter table(pathToUtf8(stick.pioneer));
            const auto ids = table.contentIdsForFile(pathToUtf8(onStick / name));
            assert(ids.size() == 1);
            double hotCue = -1.0;
            for (const auto &entry : table.cueTableOf(ids.front())) {
                if (entry.understood() && entry.cue.kind == domain::CuePoint::Kind::Hot) {
                    hotCue = entry.cue.positionMs;
                }
            }
            std::cerr << "  " << name << " OneLibrary cue table: hot cue at " << hotCue << std::endl;
            assert(std::abs(hotCue - (placed[name].first + (moved ? 40.0 : 0.0))) < (moved ? 4.0 : 1.0));
        }
        {
            std::ifstream in(stick.root / "Seabass" / "seabass.log", std::ios::binary);
            std::string line;
            bool named = false;
            while (std::getline(in, line)) {
                named = named
                        || (line.find("track-reanalysis: analysed \"r on\"") != std::string::npos
                            && line.find("moved Hot cue 1 from " + ReanalyseTrackChange::clockText(placed["r on.wav"].first).toStdString())
                                   != std::string::npos);
            }
            assert(named);
        }
        std::cout << "case 16b (saved: the switched-on track's cue on a beat moved 40 ms in all three libraries, the one "
                     "off the beats kept; the other track's cues untouched) OK\n";

        // Shared by the cases below.
        const auto saveNow = [&]() {
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            if (!session->lastSummary().value("error").toString().isEmpty()) {
                std::cerr << "save: " << session->lastSummary().value("error").toString().toStdString() << "\n";
            }
            return session->lastSummary();
        };
        const auto stageCue = [&](const QString &format, const domain::Track &row, double ms, bool hot, int pad) {
            const QString path = format == QLatin1String("engine") ? engine : pioneer;
            assert(session->stage(std::make_unique<AddCueChange>(
                format, path, QString::fromStdString(row.sourceId), ms, hot ? QStringLiteral("hot") : QStringLiteral("memory"),
                hot ? pad : 0, hot ? QStringLiteral("#00FF00") : QString(), QString(), false, 0.0, QStringLiteral("t"))));
        };
        // Tracks imported into `playlist`, saved, each given hot cue 1 on its
        // ninth beat in all three libraries; that beat's time, by name.
        const auto cuedTracks = [&](const std::vector<std::pair<std::string, int>> &tracks, const QString &playlist) {
            QVariantList files;
            for (const auto &[name, seconds] : tracks) {
                writeBeatChordWav(computer / name, seconds, 120.0, aMinor);
                files.push_back(pathToQString(computer / name));
            }
            assert(offer(files, playlist, true));
            assert(controller.lastResult().value("staged").toInt() == static_cast<int>(tracks.size()));
            assert(saveNow().value("error").toString().isEmpty());
            std::map<std::string, double> onBeat;
            const auto [name, seconds] = tracks.front();
            const std::vector<domain::Track> rows = rowsOf(name);
            const auto grid = infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer), rows[0].sourceId);
            onBeat[name] = std::round(grid[8].timeMs);
            stageCue(QStringLiteral("rekordbox"), rows[0], onBeat[name], true, 1);
            stageCue(QStringLiteral("engine"), rows[2], onBeat[name], true, 1);
            assert(saveNow().value("written").toInt() == 2);
            return onBeat;
        };
        const auto analyseAgainOn = [&](const QString &playlist) {
            assert(controller.analyseAgain(pioneer, engine, playlist));
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
            assert(controller.errorMessage().isEmpty());
        };
        const auto cuesOf = [&](const domain::Track &row) {
            std::vector<std::pair<bool, double>> cues;
            for (const auto &cue : row.cues) {
                cues.emplace_back(cue.kind == domain::CuePoint::Kind::Hot, cue.positionMs);
            }
            return cues;
        };
        const auto logSince = [&](std::size_t from) {
            std::ifstream in(stick.root / "Seabass" / "seabass.log", std::ios::binary);
            const std::string all((std::istreambuf_iterator<char>(in)), {});
            return all.size() > from ? all.substr(from) : std::string();
        };
        // Whether the log, from `text` on, says that a save's Engine
        // session opened by `label` put m.db behind a scratch copy.
        const auto scratchBy = [](const std::string &text, const std::string &label) {
            const auto at = text.find(label + ": applying up to ");
            if (at == std::string::npos) {
                return false;
            }
            const std::string line = text.substr(at, text.find('\n', at) - at);
            std::cerr << "  " << line.substr(0, 90) << std::endl;
            return line.find(" engine update(s) to a local scratch copy") != std::string::npos;
        };
        const auto logSize = [&]() {
            std::error_code ec;
            return static_cast<std::size_t>(fs::file_size(stick.root / "Seabass" / "seabass.log", ec));
        };

        if (runs(2)) {
            // 16c. One save: Analyse again with the cues moved, and a memory
            //      cue added to the same track after it in all three
            //      libraries. Both are there in all three, the hot cue at its
            //      new place. The catalog cache is made as blind as a FAT32
            //      stick makes it (one mtime for every write, the analysis
            //      files' check window never over), so only a change that says
            //      it wrote lets the next one see it.
            {
                const auto onBeat = cuedTracks({{"s same.wav", 36}}, QStringLiteral("Same"));
                const double hotAt = onBeat.at("s same.wav");
                writeBeatChordWav(onStick / "s same.wav", 36, 120.0, aMinor, 0.29);
                analyseAgainOn(QStringLiteral("Same"));
                assert(controller.lastReanalysis().value("cuesToMove").toInt() == 1);
                controller.setMoveCuesForAll(true);
                const std::vector<domain::Track> rows = rowsOf("s same.wav");
                const double memoryAt = hotAt + 700.0;  // between two beats
                stageCue(QStringLiteral("rekordbox"), rows[0], memoryAt, false, 0);
                stageCue(QStringLiteral("engine"), rows[2], memoryAt, false, 0);
                {
                    LibraryCatalogCache blind(LibraryCatalogCache::realStageForTesting(),
                                              [](const std::string &, const std::string &) {
                                                  return std::chrono::system_clock::time_point{};
                                              });
                    const auto frozen = std::chrono::steady_clock::now();
                    blind.setNowFnForTesting([frozen] { return frozen; });
                    LibraryCatalogCache::setInstanceForTesting(&blind);
                    assert(saveNow().value("written").toInt() == 3);
                    LibraryCatalogCache::setInstanceForTesting(nullptr);
                }
                const char *libraries[] = {"DeviceLibrary", "OneLibrary", "Engine DJ"};
                const std::vector<domain::Track> after = rowsOf("s same.wav");
                for (std::size_t i = 0; i < after.size(); ++i) {
                    std::cerr << "  s same " << libraries[i] << ": hot " << cueAt(after[i], true) << " (was " << hotAt
                              << "), memory " << cueAt(after[i], false) << std::endl;
                    assert(std::abs(cueAt(after[i], true) - (hotAt + 40.0)) < 4.0);
                    assert(std::abs(cueAt(after[i], false) - memoryAt) < 1.0);
                }
                std::cout << "case 16c (a cue added after Analyse again in the same save, the cache blind as on FAT32: the "
                             "moved cue and the new one in all three libraries) OK\n";
            }

            // 16d. Fifteen tracks analysed again put m.db behind a scratch
            //      copy for the save. A memory cue added to another track in
            //      that save, before its own Analyse again change, is in the
            //      copy only: the move reads Engine there, and every library
            //      ends up with the moved cue and the new one.
            {
                const auto onBeat = cuedTracks({{"z last.wav", 27}}, QStringLiteral("Last"));
                const double hotAt = onBeat.at("z last.wav");
                QVariantList files;
                std::vector<std::pair<std::string, int>> many;
                for (int i = 0; i < 15; ++i) {
                    many.emplace_back((i < 10 ? "m 0" : "m ") + std::to_string(i) + ".wav", 12 + i);
                    writeBeatChordWav(computer / many.back().first, many.back().second, 120.0, aMinor);
                    files.push_back(pathToQString(computer / many.back().first));
                }
                assert(offer(files, QStringLiteral("Many"), true));
                assert(saveNow().value("error").toString().isEmpty());
                for (const auto &[name, seconds] : many) {
                    writeBeatChordWav(onStick / name, seconds, 120.0, aMinor, 0.29);
                }
                writeBeatChordWav(onStick / "z last.wav", 27, 120.0, aMinor, 0.29);
                analyseAgainOn(QStringLiteral("Many"));
                assert(controller.lastReanalysis().value("analysed").toInt() == 15);
                const std::vector<domain::Track> rows = rowsOf("z last.wav");
                const double memoryAt = hotAt + 700.0;
                stageCue(QStringLiteral("rekordbox"), rows[0], memoryAt, false, 0);
                stageCue(QStringLiteral("engine"), rows[2], memoryAt, false, 0);
                analyseAgainOn(QStringLiteral("Last"));
                assert(controller.lastReanalysis().value("cuesToMove").toInt() == 1);
                controller.setMoveCuesForAll(true);
                const std::size_t from = logSize();
                assert(saveNow().value("written").toInt() == 18);
                assert(scratchBy(logSince(from), "track-reanalysis"));
                for (const domain::Track &row : rowsOf("z last.wav")) {
                    std::cerr << "  z last " << row.format << ": hot " << cueAt(row, true) << ", memory " << cueAt(row, false)
                              << std::endl;
                    assert(std::abs(cueAt(row, true) - (hotAt + 40.0)) < 4.0);
                    assert(std::abs(cueAt(row, false) - memoryAt) < 1.0);
                }
                std::cout << "case 16d (m.db behind a scratch copy, a cue added there before the move: the moved cue and "
                             "the new one in all three libraries) OK\n";
            }

            // 16e. One track's Engine row holds a cue on a beat the others
            //      lack: every cue of it moves where it is, that one in Engine
            //      alone (#260). Another track's cue is put on another beat
            //      after the review: with every switch on, no cue of it moves
            //      in any library, its grid moves all the same, and the save
            //      says why.
            {
                auto onBeat = cuedTracks({{"t extra.wav", 37}}, QStringLiteral("Differ"));
                writeBeatChordWav(computer / "t later.wav", 38, 120.0, aMinor);
                assert(offer(QVariantList{pathToQString(computer / "t later.wav")}, QStringLiteral("Differ"), false));
                assert(saveNow().value("error").toString().isEmpty());
                {
                    const std::vector<domain::Track> rows = rowsOf("t later.wav");
                    const auto grid = infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer), rows[0].sourceId);
                    onBeat["t later.wav"] = std::round(grid[8].timeMs);
                    stageCue(QStringLiteral("rekordbox"), rows[0], onBeat["t later.wav"], true, 1);
                    stageCue(QStringLiteral("engine"), rows[2], onBeat["t later.wav"], true, 1);
                    const domain::Track extra = rowsOf("t extra.wav")[2];
                    const auto extraGrid = infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer),
                                                                                   rowsOf("t extra.wav")[0].sourceId);
                    stageCue(QStringLiteral("engine"), extra, std::round(extraGrid[12].timeMs), true, 2);
                    assert(saveNow().value("written").toInt() == 3);
                }
                const auto before = [&](const std::string &name) {
                    std::vector<std::vector<std::pair<bool, double>>> all;
                    for (const domain::Track &row : rowsOf(name)) {
                        all.push_back(cuesOf(row));
                    }
                    return all;
                };
                const auto extraBefore = before("t extra.wav");
                const auto gridBefore = infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer),
                                                                                rowsOf("t extra.wav")[0].sourceId);
                writeBeatChordWav(onStick / "t extra.wav", 37, 120.0, aMinor, 0.29);
                writeBeatChordWav(onStick / "t later.wav", 38, 120.0, aMinor, 0.29);
                analyseAgainOn(QStringLiteral("Differ"));
                assert(controller.lastReanalysis().value("cuesToMove").toInt() == 3);
                controller.setMoveCuesForAll(true);
                // After the review, its hot cue put on another beat in
                // rekordbox's analysis file (shared by OneLibrary), as another
                // program would: as many cues as the review showed, not the same.
                {
                    const domain::Track later = rowsOf("t later.wav")[0];
                    std::vector<domain::CuePoint> cues = later.cues;
                    const auto grid = infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer), later.sourceId);
                    assert(cues.size() == 1);
                    cues[0].positionMs = std::round(grid[14].timeMs);
                    infrastructure::rekordbox::RekordboxCueWriter(pathToUtf8(stick.pioneer)).writeHotCues(later.sourceId, cues);
                    LibraryCatalogCache::instance().invalidateWithOneLibraryMirror("rekordbox", pathToUtf8(stick.pioneer));
                }
                const auto laterBefore = before("t later.wav");
                const QVariantMap summary = saveNow();
                std::cerr << "  notes: " << summary.value("notes").toString().toStdString() << std::endl;
                assert(summary.value("written").toInt() == 2);
                assert(before("t later.wav") == laterBefore);
                const auto extraAfter = before("t extra.wav");
                assert(extraBefore[0].size() == 1 && extraBefore[2].size() == 2 && extraAfter.size() == extraBefore.size());
                for (std::size_t row = 0; row < extraBefore.size(); ++row) {
                    assert(extraAfter[row].size() == extraBefore[row].size() && "no cue copied, none lost");
                    for (std::size_t i = 0; i < extraBefore[row].size(); ++i) {
                        assert(extraAfter[row][i].first == extraBefore[row][i].first);
                        assert(std::abs(extraAfter[row][i].second - extraBefore[row][i].second - 40.0) < 4.0);
                    }
                }
                const auto gridAfter = infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer),
                                                                               rowsOf("t extra.wav")[0].sourceId);
                assert(std::abs(gridAfter[8].timeMs - gridBefore[8].timeMs - 40.0) < 4.0 && "the grid moved all the same");
                assert(summary.value("notes").toString().contains(
                    QLatin1String("The cue points of one track analysed again were left where they are")));
                std::cout << "case 16e (a cue only Engine holds moves there with the rest; one put elsewhere after the "
                             "review: no cue of that track moves, its grid does, and the save says why) OK\n";
            }

            // 16f. A row whose grid is locked on the player is left whole. With
            //      Engine the only library the change has, nothing is written
            //      and the track is not counted as analysed again; with the
            //      rekordbox side as well, that is written and the save names a
            //      library left as it was.
            {
                writeBeatChordWav(onStick / "t extra.wav", 37, 120.0, aMinor, 0.33);
                const domain::Track row = rowsOf("t extra.wav")[2];
                const std::string mdb = pathToUtf8(stick.engine / "Database2" / "m.db");
                assert(testing::sqlExec(mdb, "UPDATE Track SET isBeatGridLocked = 1 WHERE id = " + row.sourceId));
                const auto engineGridBefore = infrastructure::engine::readBeatGrid(stick.engineUtf8(), row.sourceId);
                const auto analysis = analyseForImport(pathToUtf8(onStick / "t extra.wav"), application::CancellationToken{},
                                                       domain::GridOptions{.tempoRange = {.lowestBpm = 88.0, .highestBpm = 175.0}});
                auto change = std::make_unique<ReanalyseTrackChange>(
                    pathToUtf8(onStick / "t extra.wav"), "/Contents/UnknownArtist/track_import_controller_computer/t extra.wav",
                    pathToQString(stick.root), QString(), engine, std::vector<ReanalyseTrackChange::AnalysisFileOf>{}, analysis,
                    std::string(), QStringLiteral("t extra"), QString(), 1);
                const QString changeId = change->id();
                assert(session->stage(std::move(change)));
                const std::size_t from = logSize();
                const QVariantMap summary = saveNow();
                assert(summary.value("written").toInt() == 0 && session->lastSkippedIds().contains(changeId));
                // Skipped for the lock, not for want of a row.
                assert(logSince(from).find("nothing written: Engine id " + row.sourceId + ": grid locked on the player")
                       != std::string::npos);
                assert(infrastructure::engine::readBeatGrid(stick.engineUtf8(), row.sourceId).front().timeMs
                       == engineGridBefore.front().timeMs);
                analyseAgainOn(QStringLiteral("Differ"));
                const QVariantMap mixed = saveNow();
                std::cerr << "  notes: " << mixed.value("notes").toString().toStdString() << std::endl;
                assert(mixed.value("written").toInt() == 2);
                assert(mixed.value("notes").toString().contains(QLatin1String("a library was left as it was")));
                assert(infrastructure::engine::readBeatGrid(stick.engineUtf8(), row.sourceId).front().timeMs
                       == engineGridBefore.front().timeMs);
                std::cout << "case 16f (a grid locked on the player: Engine alone, nothing written and not counted; beside "
                             "rekordbox, the save names the library left) OK\n";
            }

            // 16h. A track that is in rekordbox's library on the stick but has
            //      no row in Engine's: Analyse again writes rekordbox's side
            //      and the log says "Engine: it has no row for the file", but
            //      the summary gives no note for it (#316) -- a library with
            //      no row for the track is normal, not a problem.
            {
                writeBeatChordWav(computer / "t noengine.wav", 39, 120.0, aMinor);
                assert(offer(QVariantList{pathToQString(computer / "t noengine.wav")}, QStringLiteral("Differ"), true));
                assert(saveNow().value("error").toString().isEmpty());
                const std::vector<domain::Track> rows = rowsOf("t noengine.wav");
                assert(rows.size() == 3);
                // The track leaves Engine's library: no row there any more.
                const std::string mdb = pathToUtf8(stick.engine / "Database2" / "m.db");
                assert(testing::sqlExec(mdb, "DELETE FROM Track WHERE id = " + rows[2].sourceId));
                writeBeatChordWav(onStick / "t noengine.wav", 39, 120.0, aMinor, 0.37);
                const auto analysis = analyseForImport(pathToUtf8(onStick / "t noengine.wav"),
                                                       application::CancellationToken{}, domain::GridOptions{.tempoRange = {.lowestBpm = 88.0, .highestBpm = 175.0}});
                const std::optional<std::string> datPath =
                    infrastructure::rekordbox::findAnlzPathForTrackId(pathToUtf8(stick.pioneer),
                                                                      static_cast<std::uint32_t>(std::stoul(rows[0].sourceId)));
                assert(datPath && !datPath->empty());
                auto change = std::make_unique<ReanalyseTrackChange>(
                    pathToUtf8(onStick / "t noengine.wav"), "/Contents/UnknownArtist/track_import_controller_computer/t noengine.wav",
                    pathToQString(stick.root), pathToQString(stick.pioneer), engine,
                    std::vector<ReanalyseTrackChange::AnalysisFileOf>{{QStringLiteral("rekordbox"), *datPath}}, analysis,
                    std::string(), QStringLiteral("t noengine"), QString(), 1);
                assert(session->stage(std::move(change)));
                const std::size_t from = logSize();
                const QVariantMap summary = saveNow();
                std::cerr << "  notes: " << summary.value("notes").toString().toStdString() << std::endl;
                assert(summary.value("error").toString().isEmpty());
                assert(summary.value("written").toInt() == 1);
                // The log still says which library was left and why.
                assert(logSince(from).find("Engine: it has no row for the file") != std::string::npos);
                // The summary does not: no row for the file is no note.
                assert(!summary.value("notes").toString().contains(QLatin1String("a library was left as it was")));
                std::cout << "case 16h (no Engine row for the file: rekordbox's side written, the log names Engine, "
                             "the summary gives no note) OK\n";
            }

            // 16g. A save that fails after a change of Analyse again landed puts
            //      every library and analysis file back byte for byte, and Undo
            //      Last Save after one that landed, with cues moved, does too.
            //      The failure: a folder where the save's next track is to go.
            {
                const auto snapshot = [&]() {
                    std::map<std::string, std::string> files;
                    for (const fs::path &top : {stick.pioneer, stick.engine}) {
                        for (const auto &entry : fs::recursive_directory_iterator(top)) {
                            // Not SQLite's shared-memory index beside a WAL
                            // database: no library content, rebuilt by every
                            // connection that opens the database.
                            if (entry.is_regular_file() && entry.path().extension() != ".db-shm") {
                                std::ifstream in(entry.path(), std::ios::binary);
                                files[pathToUtf8(entry.path())] = std::string((std::istreambuf_iterator<char>(in)), {});
                            }
                        }
                    }
                    return files;
                };
                const auto differs = [](const std::map<std::string, std::string> &a,
                                        const std::map<std::string, std::string> &b) {
                    std::vector<std::string> names;
                    for (const auto &[file, bytes] : a) {
                        const auto other = b.find(file);
                        if (other == b.end() || other->second != bytes) {
                            names.push_back(file);
                        }
                    }
                    for (const auto &[file, bytes] : b) {
                        if (a.count(file) == 0) {
                            names.push_back(file + " (new)");
                        }
                    }
                    for (const std::string &name : names) {
                        std::cerr << "  differs: " << name << std::endl;
                    }
                    return names;
                };
                writeBeatChordWav(onStick / "s same.wav", 36, 120.0, aMinor, 0.33);
                analyseAgainOn(QStringLiteral("Same"));
                assert(controller.lastReanalysis().value("cuesToMove").toInt() == 1);
                controller.setMoveCuesForAll(true);
                writeBeatChordWav(computer / "u blocked.wav", 39, 120.0, aMinor);
                ImportRequest request;
                request.offered = {pathToUtf8(computer / "u blocked.wav")};
                request.rekordboxPath = pioneer;
                request.enginePath = engine;
                request.date = "2026-11-26";
                const PreparedImport prepared = prepareTrackImport(request, application::CancellationToken{});
                assert(prepared.refusal.empty() && !prepared.staged.changes.empty());
                assert(session->stageAll(prepared.staged.changes));
                QStringList importIds;
                fs::path destination;
                for (const auto &staged : prepared.staged.changes) {
                    importIds << staged->id();
                    if (const auto import = std::dynamic_pointer_cast<ImportTrackChange>(staged)) {
                        destination = pathFromUtf8(import->destinationFile());
                    }
                }
                assert(!destination.empty());
                fs::create_directories(destination);  // in the way
                const auto beforeSave = snapshot();
                const QVariantMap failed = saveNow();
                assert(!failed.value("error").toString().isEmpty());
                assert(differs(beforeSave, snapshot()).empty() && "a failed save leaves the stick as it was");
                fs::remove(destination);
                session->unstageAll(importIds);
                // The rekordbox baseline, so the save records Seabass's writes.
                {
                    const auto tracks = infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll();
                    const std::string root = testing::stickRootOf(stick);
                    testing::plantBaseline(stick, domain::baselineFrom(
                                                      tracks, {}, testing::pdbSequence(stick),
                                                      [&](const std::string &file) { return baselineStickRelativePath(root, file); },
                                                      [](const std::string &relative) { return baselinePathKey(relative); }));
                }
                const double hotBefore = cueAt(rowsOf("s same.wav")[0], true);
                assert(saveNow().value("written").toInt() == 1);
                {
                    const domain::Track moved = rowsOf("s same.wav")[0];
                    std::cerr << "  s same: hot cue " << hotBefore << " to " << cueAt(moved, true) << std::endl;
                    assert(std::abs(cueAt(moved, true) - hotBefore - 40.0) < 4.0);
                    const auto baseline = testing::readBaseline(stick);
                    const domain::BaselineTrack *row = baseline->findTrack(testing::keyOf(stick, moved));
                    assert(row != nullptr);
                    bool recorded = false;
                    for (const auto &cue : row->cues) {
                        recorded = recorded
                                   || (cue.cue.kind == domain::CuePoint::Kind::Hot && cue.origin == domain::ValueOrigin::Seabass
                                       && std::abs(cue.cue.positionMs - cueAt(moved, true)) < 1.0);
                    }
                    assert(recorded && "the moved cue is Seabass's own write in the rekordbox baseline");
                }
                assert(!differs(beforeSave, snapshot()).empty());
                assert(std::abs(cueAt(rowsOf("s same.wav")[2], true) - (cueAt(rowsOf("s same.wav")[0], true))) < 4.0);
                finished.clear();
                session->undoLastSave();
                assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
                assert(differs(beforeSave, snapshot()).empty() && "Undo puts every file back");
                std::cout << "case 16g (a failed save, and Undo Last Save after one with cues moved: every library and "
                             "analysis file as it was; the move recorded as Seabass's in the rekordbox baseline) OK\n";

                // 16h. A refusal inside the change after its first cue write (a
                //      step the test fails there): the save goes back whole.
                {
                    // The audio 40 ms later than the grid Undo brought back.
                    writeBeatChordWav(onStick / "s same.wav", 36, 120.0, aMinor, 0.33);
                    analyseAgainOn(QStringLiteral("Same"));
                    assert(controller.lastReanalysis().value("cuesToMove").toInt() == 1);
                    controller.setMoveCuesForAll(true);
                    const auto before = snapshot();
                    bool reachedCues = false;
                    ReanalyseTrackChange::setStepHookForTesting([&](const std::string &step) {
                        if (step.rfind("rekordbox-cues:", 0) == 0) {
                            reachedCues = true;
                            throw std::runtime_error("refused after the first cue write");
                        }
                    });
                    const QVariantMap failed = saveNow();
                    ReanalyseTrackChange::setStepHookForTesting({});
                    assert(reachedCues && failed.value("error").toString().contains(QLatin1String("refused after the first cue write")));
                    assert(differs(before, snapshot()).empty() && "the save went back whole");
                    std::cout << "case 16h (a refusal after the first cue write: every library and analysis file as it "
                                 "was) OK\n";
                }

                // 16i. An Engine row the plan moved cues on that does not take
                //      the new grid when the save writes it (its grid locked
                //      between the preview and the write): the change fails,
                //      and the save goes back whole.
                {
                    const domain::Track row = rowsOf("s same.wav")[2];
                    const std::string mdb = pathToUtf8(stick.engine / "Database2" / "m.db");
                    const auto before = snapshot();
                    bool locked = false;
                    ReanalyseTrackChange::setStepHookForTesting([&](const std::string &step) {
                        if (step == "engine-grid:" + row.sourceId) {
                            locked = testing::sqlExec(mdb, "UPDATE Track SET isBeatGridLocked = 1 WHERE id = " + row.sourceId);
                        }
                    });
                    const QVariantMap failed = saveNow();
                    ReanalyseTrackChange::setStepHookForTesting({});
                    std::cerr << "  failed: " << failed.value("error").toString().toStdString() << std::endl;
                    assert(locked && failed.value("error").toString().contains(QLatin1String("did not take the new grid")));
                    // The lock was the test's own write, made inside the save:
                    // the save puts m.db back as it was before it, without it.
                    assert(differs(before, snapshot()).empty() && "the save went back whole");
                    controller.dropReanalysis(QStringLiteral("Same"));
                    std::cout << "case 16i (an Engine row that does not take the grid the plan counted on: the change fails "
                                 "and the save goes back whole) OK\n";
                }
            }

            // 16j. Each library moves the cues it holds (#260). A track with a
            //      hot cue, two memory cues and a memory loop on beats in
            //      rekordbox's libraries, the hot cue in Engine too, and
            //      Engine's main cue on a beat rekordbox has no memory cue at;
            //      one whose Engine hot cue sits on another beat than
            //      rekordbox's; and one whose Engine row lacks a pad rekordbox
            //      moves: every cue follows its own beat, none is copied.
            {
                auto onBeat = cuedTracks({{"k all.wav", 40}}, QStringLiteral("Kinds"));
                writeBeatChordWav(computer / "k differ.wav", 41, 120.0, aMinor);
                writeBeatChordWav(computer / "k missing.wav", 43, 120.0, aMinor);
                assert(offer(QVariantList{pathToQString(computer / "k differ.wav"), pathToQString(computer / "k missing.wav")},
                             QStringLiteral("Kinds"), false));
                assert(saveNow().value("error").toString().isEmpty());
                const std::vector<domain::Track> all = rowsOf("k all.wav");
                const auto grid = infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer), all[0].sourceId);
                const auto beatAt = [&](int i) { return std::round(grid[static_cast<std::size_t>(i)].timeMs); };
                stageCue(QStringLiteral("rekordbox"), all[0], beatAt(10), false, 0);
                stageCue(QStringLiteral("rekordbox"), all[0], beatAt(12), false, 0);
                assert(session->stage(std::make_unique<AddCueChange>(QStringLiteral("rekordbox"), pioneer,
                                                                     QString::fromStdString(all[0].sourceId), beatAt(14),
                                                                     QStringLiteral("memory"), 0, QString(), QString(), true,
                                                                     beatAt(16), QStringLiteral("k"))));
                stageCue(QStringLiteral("engine"), all[2], beatAt(20), false, 0);  // Engine's main cue
                const std::vector<domain::Track> differ = rowsOf("k differ.wav");
                const auto differGrid = infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer), differ[0].sourceId);
                onBeat["k differ.wav"] = std::round(differGrid[8].timeMs);
                stageCue(QStringLiteral("rekordbox"), differ[0], onBeat["k differ.wav"], true, 1);
                stageCue(QStringLiteral("engine"), differ[2], std::round(differGrid[9].timeMs), true, 1);
                // Pads 1 and 2 in rekordbox, only pad 1 in Engine.
                const std::vector<domain::Track> missing = rowsOf("k missing.wav");
                const auto missingGrid = infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer), missing[0].sourceId);
                stageCue(QStringLiteral("rekordbox"), missing[0], std::round(missingGrid[8].timeMs), true, 1);
                stageCue(QStringLiteral("rekordbox"), missing[0], std::round(missingGrid[12].timeMs), true, 2);
                stageCue(QStringLiteral("engine"), missing[2], std::round(missingGrid[8].timeMs), true, 1);
                assert(saveNow().value("written").toInt() == 9);
                const auto cuesBefore = [&](const std::string &name) {
                    std::vector<std::vector<domain::CuePoint>> rows;
                    for (const domain::Track &row : rowsOf(name)) {
                        rows.push_back(row.cues);
                    }
                    return rows;
                };
                const auto allBefore = cuesBefore("k all.wav");
                const auto differBefore = cuesBefore("k differ.wav");
                const auto missingBefore = cuesBefore("k missing.wav");
                assert(allBefore[0].size() == 4 && allBefore[1].size() == 4 && allBefore[2].size() == 2);
                writeBeatChordWav(onStick / "k all.wav", 40, 120.0, aMinor, 0.29);
                writeBeatChordWav(onStick / "k differ.wav", 41, 120.0, aMinor, 0.29);
                writeBeatChordWav(onStick / "k missing.wav", 43, 120.0, aMinor, 0.29);
                analyseAgainOn(QStringLiteral("Kinds"));
                controller.setMoveCuesForAll(true);
                const std::size_t from = logSize();
                const QVariantMap summary = saveNow();
                // The log says what Engine itself moved: its pad and its main
                // cue, not rekordbox's memory cues it does not hold.
                {
                    const std::string log = logSince(from);
                    const std::string engineRow = "Engine id " + all[2].sourceId + ": moved ";
                    std::size_t lines = 0;
                    for (std::size_t at = log.find(engineRow); at != std::string::npos; at = log.find(engineRow, at + 1)) {
                        ++lines;
                    }
                    std::cerr << "  Engine moves logged: " << lines << std::endl;
                    assert(lines == 2 && log.find(engineRow + "Hot cue 1") != std::string::npos);
                }
                std::cerr << "  notes: " << summary.value("notes").toString().toStdString() << std::endl;
                assert(summary.value("written").toInt() == 3);
                const std::vector<domain::Track> after = rowsOf("k all.wav");
                for (std::size_t library = 0; library < after.size(); ++library) {
                    for (const domain::CuePoint &was : allBefore[library]) {
                        bool found = false;
                        for (const domain::CuePoint &now : after[library].cues) {
                            if (now.kind == was.kind && now.hotCueNumber == was.hotCueNumber && now.isLoop == was.isLoop) {
                                const double by = now.positionMs - was.positionMs;
                                std::cerr << "  k all " << after[library].format << ": " << (was.isLoop ? "loop " : "cue ")
                                          << was.positionMs << " to " << now.positionMs << std::endl;
                                found = found || std::abs(by - 40.0) < 4.0;
                            }
                        }
                        assert(found);
                    }
                }
                assert(cuesBefore("k differ.wav").size() == 3);
                for (const auto &[name, wasBefore] :
                     {std::pair{std::string("k differ.wav"), differBefore}, std::pair{std::string("k missing.wav"), missingBefore}}) {
                    const auto now = cuesBefore(name);
                    for (std::size_t library = 0; library < now.size(); ++library) {
                        assert(now[library].size() == wasBefore[library].size());
                        for (std::size_t i = 0; i < now[library].size(); ++i) {
                            assert(now[library][i].hotCueNumber == wasBefore[library][i].hotCueNumber);
                            assert(std::abs(now[library][i].positionMs - wasBefore[library][i].positionMs - 40.0) < 4.0);
                        }
                    }
                }
                assert(!summary.value("notes").toString().contains(QLatin1String("left where they are")));
                std::cout << "case 16j (memory cues and a memory loop move beside Engine's pads; Engine's own main cue, "
                             "a hot cue on another beat and a missing one block nothing, each follows its beat) OK\n";
            }

            // 16k. A cue change asking first, with hint 0, does not decide for
            //      the bulk Engine write behind it in the same save: m.db goes
            //      behind a scratch copy all the same.
            {
                stageCue(QStringLiteral("engine"), rowsOf("m 00.wav")[2], 1000.0, false, 0);
                analyseAgainOn(QStringLiteral("Many"));
                const std::size_t from = logSize();
                assert(saveNow().value("error").toString().isEmpty());
                assert(scratchBy(logSince(from), "add-cue"));
                std::cout << "case 16k (a cue first, fifteen analyses behind it: m.db behind a scratch copy) OK\n";
            }
        }

        if (runs(3)) {
            // 16l. An Engine row the player never analysed that names a key: the
            //      completed row's analysis record carries that key.
            {
                writeBeatChordWav(computer / "n unanalysed.wav", 42, 120.0, aMinor);
                appendId3Frame(computer / "n unanalysed.wav", "TKEY", std::string(1, '\0') + "Dm");
                ImportRequest request;
                request.offered = {pathToUtf8(computer / "n unanalysed.wav")};
                request.rekordboxPath = pioneer;
                request.enginePath = engine;
                request.playlist = ImportPlaylist{"Unanalysed", true, std::nullopt};
                request.date = "2026-11-26";
                const PreparedImport prepared = prepareTrackImport(request, application::CancellationToken{});
                assert(prepared.refusal.empty() && prepared.analysed == 0);
                assert(session->stageAll(prepared.staged.changes));
                assert(saveNow().value("error").toString().isEmpty());
                {
                    // The Pioneer rows of the track went onto the stick naming no analysis file (#153).
                    const auto before = rowsOf("n unanalysed.wav");
                    assert(before[0].analysisFile.empty() && before[1].analysisFile.empty());
                }
                const std::string id = rowsOf("n unanalysed.wav")[2].sourceId;
                const std::string mdb = pathToUtf8(stick.engine / "Database2" / "m.db");
                assert(testing::sqlScalar(mdb, "SELECT isAnalyzed FROM Track WHERE id = " + id) == 0);
                const std::int64_t column = testing::sqlScalar(mdb, "SELECT key FROM Track WHERE id = " + id);
                assert(column > 0);
                analyseAgainOn(QStringLiteral("Unanalysed"));
                {
                    // Analyse again gives Engine's row its analysis and cannot give the Pioneer rows files
                    // (none is named to write): said, not left unsaid (#153).
                    const QVariantMap again = controller.lastReanalysis();
                    assert(again.value("analysed").toInt() == 1);
                    const QVariantList bare = again.value("pioneerWithoutFiles").toList();
                    if (bare.size() != 1) {
                        std::cerr << "  Analyse again named " << bare.size() << " track(s) whose Pioneer rows have no analysis file, not 1\n";
                    }
                    assert(bare.size() == 1 && "the track whose Pioneer rows name no analysis file is named");
                    assert(bare.at(0).toMap().value("name").toString() == "n unanalysed.wav");
                }
                assert(saveNow().value("written").toInt() == 1);
                assert(testing::sqlScalar(mdb, "SELECT isAnalyzed FROM Track WHERE id = " + id) == 1);
                const auto rows = testing::sqlRows(mdb, "SELECT trackData FROM PerformanceData WHERE trackId = " + id);
                const std::string &hex = rows.at(0).at(0);  // x'...', as sqlRows gives a blob
                assert(hex.size() > 3 && hex.rfind("x'", 0) == 0);
                std::vector<std::byte> blob;
                for (std::size_t i = 2; i + 1 < hex.size() - 1; i += 2) {
                    blob.push_back(static_cast<std::byte>(std::stoi(hex.substr(i, 2), nullptr, 16)));
                }
                const auto record = djinterop::engine::v3::track_data_blob::from_blob(blob);
                std::cerr << "  key column " << column << ", record " << record.key << std::endl;
                assert(record.key == column && testing::sqlScalar(mdb, "SELECT key FROM Track WHERE id = " + id) == column);
                std::cout << "case 16l (a completed row keeps its key in the column and the analysis record alike) OK\n";
            }

            // 16m. A save of twenty Analyse-again changes reads the stick's
            //      rekordbox catalogs a bounded number of times, with cues
            //      moved or not: never once per change. The catalog cache
            //      counts its passes; the save is timed.
            {
                std::vector<std::pair<std::string, int>> twenty;
                for (int i = 0; i < 20; ++i) {
                    twenty.emplace_back((i < 10 ? "v 0" : "v ") + std::to_string(i) + ".wav", 10 + i);
                }
                const auto onBeat = cuedTracks(twenty, QStringLiteral("Twenty"));
                const double hotAt = onBeat.at("v 00.wav");
                const auto countedSave = [&](const char *what) {
                    std::map<std::string, int> passes;
                    std::mutex counting;
                    const auto real = LibraryCatalogCache::realStageForTesting();
                    LibraryCatalogCache counted(
                        [&](LibraryCatalogCache::Detail stage, const std::string &format, const std::string &path,
                            std::vector<domain::Track> &tracks, LibraryCatalogCache::StageNotes &notes,
                            application::ProgressReporter &progress, application::CancellationToken cancel) {
                            {
                                const std::lock_guard<std::mutex> lock(counting);
                                ++passes[format];
                            }
                            real(stage, format, path, tracks, notes, progress, cancel);
                        },
                        LibraryCatalogCache::realMtimeForTesting());
                    LibraryCatalogCache::setInstanceForTesting(&counted);
                    const auto started = std::chrono::steady_clock::now();
                    const QVariantMap summary = saveNow();
                    const auto seconds =
                        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
                    LibraryCatalogCache::setInstanceForTesting(nullptr);
                    std::cerr << "  twenty, " << what << ": " << seconds << " s, catalog passes rekordbox "
                              << passes["rekordbox"] << ", onelibrary " << passes["onelibrary"] << ", engine "
                              << passes["engine"] << std::endl;
                    assert(summary.value("written").toInt() == 20);
                    assert(passes["rekordbox"] <= 3 && passes["onelibrary"] <= 3 && passes["engine"] <= 3);
                };
                for (const auto &[name, seconds] : twenty) {
                    writeBeatChordWav(onStick / name, seconds, 120.0, aMinor, 0.29);
                }
                analyseAgainOn(QStringLiteral("Twenty"));
                assert(controller.lastReanalysis().value("cuesToMove").toInt() == 1);
                controller.setMoveCuesForAll(true);
                countedSave("one cue moved");
                for (const domain::Track &row : rowsOf("v 00.wav")) {
                    assert(std::abs(cueAt(row, true) - (hotAt + 40.0)) < 4.0);
                }
                for (const auto &[name, seconds] : twenty) {
                    writeBeatChordWav(onStick / name, seconds, 120.0, aMinor, 0.33);
                }
                analyseAgainOn(QStringLiteral("Twenty"));
                countedSave("no cue moved");
                std::cout << "case 16m (twenty tracks analysed again in one save: the catalogs read a bounded number of "
                             "times, cues moved or not) OK\n";
            }

            // 16n. A cue only OneLibrary holds, off the beats, beside a cue on a
            //      beat both rekordbox libraries hold: OneLibrary's row names
            //      an analysis file of its own. Nothing moves, and OneLibrary's
            //      cue is still there.
            {
                const auto onBeat = cuedTracks({{"o split.wav", 44}}, QStringLiteral("Split"));
                const double hotAt = onBeat.at("o split.wav");
                const domain::Track one = rowsOf("o split.wav")[1];
                // A copy of the track's analysis files in a folder of their own,
                // named by OneLibrary's row alone.
                const std::string ownDat = "/PIONEER/USBANLZ/P07E/0000AAAA/ANLZ0000.DAT";
                const fs::path ownFolder = stick.root / "PIONEER" / "USBANLZ" / "P07E" / "0000AAAA";
                fs::create_directories(ownFolder);
                for (const char *extension : {"DAT", "EXT", "2EX"}) {
                    const fs::path from =
                        stick.root / pathFromUtf8(one.analysisFile.substr(1, one.analysisFile.size() - 4) + extension);
                    if (fs::is_regular_file(from)) {
                        fs::copy_file(from, ownFolder / (std::string("ANLZ0000.") + extension));
                    }
                }
                {
                    infrastructure::onelibrary::SqlCipherLibrary lib;
                    infrastructure::onelibrary::SqlCipherDb raw(lib, pathToUtf8(stick.pioneer / "rekordbox" / "exportLibrary.db"),
                                                               false);
                    raw.exec(infrastructure::onelibrary::oneLibraryKeyPragma(pathToUtf8(stick.pioneer / "rekordbox" / "exportLibrary.db")));
                    raw.exec("UPDATE content SET analysisDataFilePath = '" + ownDat + "' WHERE content_id = " + one.sourceId
                             + ";");
                }
                std::vector<domain::CuePoint> cues = one.cues;
                const double offBeatAt = hotAt + 700.0;
                cues.push_back(domain::CuePoint{domain::CuePoint::Kind::Memory, 0, offBeatAt, "", ""});
                {
                    infrastructure::onelibrary::OneLibraryCueWriter writer(pathToUtf8(stick.pioneer));
                    writer.writeCuesForPath(pathToUtf8(onStick / "o split.wav"), cues);
                    writer.finishWriting();
                }
                LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
                assert(rowsOf("o split.wav")[1].cues.size() == 2 && rowsOf("o split.wav")[0].cues.size() == 1);
                writeBeatChordWav(onStick / "o split.wav", 44, 120.0, aMinor, 0.29);
                analyseAgainOn(QStringLiteral("Split"));
                assert(controller.lastReanalysis().value("cuesToMove").toInt() == 1);
                controller.setMoveCuesForAll(true);
                const std::size_t from = logSize();
                const QVariantMap summary = saveNow();
                assert(summary.value("written").toInt() == 1);
                assert(logSince(from).find("DeviceLibrary and OneLibrary hold different cue points") != std::string::npos);
                assert(summary.value("notes").toString().contains(
                    QLatin1String("The cue points of one track analysed again were left where they are")));
                const std::vector<domain::Track> after = rowsOf("o split.wav");
                for (const domain::Track &row : after) {
                    assert(std::abs(cueAt(row, true) - hotAt) < 1.0);
                }
                assert(after[1].cues.size() == 2 && std::abs(cueAt(after[1], false) - offBeatAt) < 1.0);
                std::cout << "case 16n (a cue only OneLibrary holds: nothing moves, and it is still there) OK\n";
            }

            // 16o. A 48 kHz track whose Engine row the player has not analysed
            //      (no rate stored) holds a hot cue on a beat: read at the
            //      file's rate it is the cue rekordbox holds, and moves with it.
            {
                writeBeatChordWav(computer / "q 48k.wav", 45, 120.0, aMinor, 0.25, 48000);
                assert(offer(QVariantList{pathToQString(computer / "q 48k.wav")}, QStringLiteral("Fortyeight"), true));
                assert(saveNow().value("error").toString().isEmpty());
                std::vector<domain::Track> rows = rowsOf("q 48k.wav");
                const auto grid = infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer), rows[0].sourceId);
                const double hotAt = std::round(grid[8].timeMs);
                stageCue(QStringLiteral("rekordbox"), rows[0], hotAt, true, 1);
                assert(saveNow().value("written").toInt() == 1);
                // Engine's row as the player leaves one it has not analysed,
                // and its hot cue put there at the file's own rate.
                const std::string mdb = pathToUtf8(stick.engine / "Database2" / "m.db");
                assert(testing::sqlExec(mdb, "UPDATE Track SET isAnalyzed = 0 WHERE id = " + rows[2].sourceId));
                assert(testing::sqlExec(mdb, "UPDATE PerformanceData SET trackData = NULL, beatData = NULL, "
                                             "overviewWaveFormData = NULL WHERE trackId = " + rows[2].sourceId));
                {
                    infrastructure::engine::LibdjinteropEngineCueWriter writer(stick.engineUtf8());
                    writer.writeHotCuesAtSampleRate(
                        rows[2].sourceId, {domain::CuePoint{domain::CuePoint::Kind::Hot, 1, hotAt, "", ""}}, 48000.0);
                }
                LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
                writeBeatChordWav(onStick / "q 48k.wav", 45, 120.0, aMinor, 0.29, 48000);
                analyseAgainOn(QStringLiteral("Fortyeight"));
                assert(controller.lastReanalysis().value("cuesToMove").toInt() == 1);
                controller.setMoveCuesForAll(true);
                const QVariantMap summary = saveNow();
                std::cerr << "  notes: " << summary.value("notes").toString().toStdString() << std::endl;
                assert(summary.value("written").toInt() == 1);
                for (const domain::Track &row : rowsOf("q 48k.wav")) {
                    std::cerr << "  q 48k " << row.format << ": hot " << cueAt(row, true) << " (was " << hotAt << ")"
                              << std::endl;
                    assert(std::abs(cueAt(row, true) - (hotAt + 40.0)) < 4.0);
                }
                std::cout << "case 16o (a 48 kHz row the player has not analysed: its cue read at the file's rate, and "
                             "moved with the others) OK\n";
            }

            // 16p. A cancel landing inside an Analyse again change stops the
            //      save after it, as after any change: what landed stays, and
            //      nothing is called a failure.
            {
                const auto onBeat = cuedTracks({{"w one.wav", 46}, {"w two.wav", 47}, {"w three.wav", 48}},
                                               QStringLiteral("Cancel"));
                for (const auto &[name, seconds] :
                     std::vector<std::pair<std::string, int>>{{"w one.wav", 46}, {"w two.wav", 47}, {"w three.wav", 48}}) {
                    writeBeatChordWav(onStick / name, seconds, 120.0, aMinor, 0.29);
                }
                analyseAgainOn(QStringLiteral("Cancel"));
                controller.setMoveCuesForAll(true);
                bool asked = false;
                ReanalyseTrackChange::setStepHookForTesting([&](const std::string &step) {
                    if (!asked && step.rfind("engine-grid:", 0) == 0) {
                        asked = true;
                        QMetaObject::invokeMethod(session, "cancelWrite", Qt::BlockingQueuedConnection);
                    }
                });
                const QVariantMap summary = saveNow();
                ReanalyseTrackChange::setStepHookForTesting({});
                std::cerr << "  cancelled: written " << summary.value("written").toInt() << ", error '"
                          << summary.value("error").toString().toStdString() << "'" << std::endl;
                assert(asked && summary.value("cancelled").toBool() && summary.value("error").toString().isEmpty());
                assert(summary.value("written").toInt() == 1);
                assert(std::abs(cueAt(rowsOf("w one.wav")[0], true) - (onBeat.at("w one.wav") + 40.0)) < 4.0);
                controller.dropReanalysis(QStringLiteral("Cancel"));
                std::cout << "case 16p (a cancel inside a change: that change lands, the rest wait, no failure) OK\n";
            }

            // 16q. The threshold: two tracks, their audio replaced by the same
            //      music about 5 ms and 40 ms later. Under the default 10 ms
            //      the 5 ms track's cue follows on its own (its switch on,
            //      counted apart), the 40 ms one is asked (off). Apply to all
            //      at 50 turns both on, at 0 both off, each switch told and
            //      the list not made again; the threshold is kept and the next
            //      run takes it. Saved at 10: the 5 ms track's cue moved in all
            //      three libraries and the log says it moved on its own, the
            //      40 ms track's cue where it was.
            {
                assert(controller.cueFollowThresholdMs() == DefaultCueFollowThresholdMs);
                const std::vector<std::pair<std::string, double>> tracks{{"q near.wav", 0.255}, {"q far.wav", 0.29}};
                QVariantList files;
                int seconds = 51;
                for (const auto &[name, firstBeat] : tracks) {
                    (void)firstBeat;
                    writeBeatChordWav(computer / name, seconds++, 120.0, aMinor);
                    files.push_back(pathToQString(computer / name));
                }
                assert(offer(files, QStringLiteral("Threshold"), true));
                assert(controller.lastResult().value("staged").toInt() == 2);
                assert(saveNow().value("error").toString().isEmpty());
                std::map<std::string, double> onBeat;
                for (const auto &[name, firstBeat] : tracks) {
                    (void)firstBeat;
                    const std::vector<domain::Track> rows = rowsOf(name);
                    const auto grid = infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer), rows[0].sourceId);
                    onBeat[name] = std::round(grid[8].timeMs);
                    stageCue(QStringLiteral("rekordbox"), rows[0], onBeat[name], true, 1);
                    stageCue(QStringLiteral("engine"), rows[2], onBeat[name], true, 1);
                }
                assert(saveNow().value("written").toInt() == 4);
                seconds = 51;
                for (const auto &[name, firstBeat] : tracks) {
                    writeBeatChordWav(onStick / name, seconds++, 120.0, aMinor, firstBeat);
                }
                analyseAgainOn(QStringLiteral("Threshold"));
                QVariantMap again = controller.lastReanalysis();
                std::cerr << "  threshold " << again.value("cueFollowThresholdMs").toInt() << ": "
                          << again.value("autoCueTracks").toInt() << " on their own (" << again.value("autoCues").toInt()
                          << " cues), " << again.value("askedCueTracks").toInt() << " asked ("
                          << again.value("askedCues").toInt() << " cues)" << std::endl;
                assert(again.value("cueFollowThresholdMs").toInt() == 10);
                assert(again.value("cueTracks").toInt() == 2 && again.value("cuesToMove").toInt() == 2);
                assert(again.value("autoCueTracks").toInt() == 1 && again.value("autoCues").toInt() == 1);
                assert(again.value("askedCueTracks").toInt() == 1 && again.value("askedCues").toInt() == 1);
                QString nearId;
                QString farId;
                double nearMove = 0.0;
                for (const QVariant &entry : controller.cueReview()) {
                    const QVariantMap track = entry.toMap();
                    const double largest = track.value("largestMoveMs").toDouble();
                    std::cerr << "  " << track.value("title").toString().toStdString() << ": largest move " << largest
                              << " ms, switch " << track.value("moveCues").toBool() << std::endl;
                    if (track.value("title").toString().startsWith(QLatin1String("q near"))) {
                        nearId = track.value("id").toString();
                        nearMove = largest;
                        assert(largest >= 1.0 && largest < 10.0 && track.value("moveCues").toBool());
                    } else if (track.value("title").toString().startsWith(QLatin1String("q far"))) {
                        farId = track.value("id").toString();
                        assert(std::abs(largest - 40.0) <= 3.0 && !track.value("moveCues").toBool());
                    }
                }
                assert(!nearId.isEmpty() && !farId.isEmpty());
                assert(controller.movesCues(nearId) && !controller.movesCues(farId));
                const auto storedThreshold = [] { return storedCueFollowThresholdMs(openSeabassSettings()); };
                {
                    QSignalSpy rebuilt(&controller, &TrackImportController::cueReviewChanged);
                    QSignalSpy choice(&controller, &TrackImportController::moveCuesChanged);
                    QSignalSpy threshold(&controller, &TrackImportController::cueFollowThresholdChanged);
                    controller.applyCueThreshold(50);
                    assert(controller.movesCues(nearId) && controller.movesCues(farId));
                    assert(choice.count() == 1 && choice.at(0).at(0).toString() == farId && choice.at(0).at(1).toBool());
                    assert(threshold.count() == 1 && controller.cueFollowThresholdMs() == 50 && storedThreshold() == 50);
                    controller.applyCueThreshold(0);
                    assert(!controller.movesCues(nearId) && !controller.movesCues(farId));
                    assert(choice.count() == 3 && storedThreshold() == 0);
                    assert(rebuilt.count() == 0);
                }
                // Out of range is taken to its end.
                controller.applyCueThreshold(500);
                assert(storedThreshold() == MaxCueFollowThresholdMs);
                // The next run takes the threshold kept: at 50, both follow on
                // their own.
                controller.applyCueThreshold(50);
                analyseAgainOn(QStringLiteral("Threshold"));
                again = controller.lastReanalysis();
                assert(again.value("cueFollowThresholdMs").toInt() == 50);
                assert(again.value("autoCueTracks").toInt() == 2 && again.value("askedCueTracks").toInt() == 0);
                assert(controller.movesCues(nearId) && controller.movesCues(farId));
                controller.applyCueThreshold(DefaultCueFollowThresholdMs);
                assert(controller.movesCues(nearId) && !controller.movesCues(farId));

                const std::size_t logFrom = logSize();
                assert(saveNow().value("written").toInt() == 2);
                const char *libraries[] = {"DeviceLibrary", "OneLibrary", "Engine DJ"};
                for (const auto &[name, firstBeat] : tracks) {
                    (void)firstBeat;
                    const bool nearOne = name == "q near.wav";
                    const std::vector<domain::Track> rows = rowsOf(name);
                    assert(rows.size() == 3);
                    for (std::size_t i = 0; i < rows.size(); ++i) {
                        const double hot = cueAt(rows[i], true);
                        std::cerr << "  " << name << " " << libraries[i] << ": hot cue " << onBeat[name] << " to " << hot
                                  << std::endl;
                        // The rekordbox side keeps whole ms.
                        assert(std::abs(hot - (onBeat[name] + (nearOne ? nearMove : 0.0))) < 1.5);
                        assert(!nearOne || hot - onBeat[name] >= 1.0);
                    }
                }
                const std::string log = logSince(logFrom);
                const auto lineOf = [&](const std::string &title) {
                    const auto at = log.find("track-reanalysis: analysed \"" + title + "\"");
                    assert(at != std::string::npos);
                    return log.substr(at, log.find('\n', at) - at);
                };
                const std::string nearLine = lineOf("q near");
                std::cerr << "  q near: ..." << nearLine.substr(nearLine.find("; its cue points"), 220) << std::endl;
                assert(nearLine.find("its cue points moved on their own, every move under 10 ms") != std::string::npos);
                assert(nearLine.find("moved Hot cue 1 from " + ReanalyseTrackChange::clockText(onBeat["q near.wav"]).toStdString())
                       != std::string::npos);
                assert(lineOf("q far").find("on their own") == std::string::npos);
                assert(lineOf("q far").find("moved Hot cue 1") == std::string::npos);
                std::cout << "case 16q (the threshold: a 5 ms track follows on its own and says so in the log, a 40 ms one "
                             "is asked; Apply to all at 50 and 0, kept for the next run) OK\n";
            }

            // Tracks imported into `playlist` and saved, each given hot cue 1 on
            // its ninth beat in all three libraries, then their audio on the
            // stick replaced by the same music with its first beat at the
            // given second (0.25 before) and analysed again. The review's ids
            // by name, and the cue's place before.
            struct ShiftedTrack
            {
                std::string name;
                int seconds = 0;
                double firstBeat = 0.25;
            };
            const auto shiftedTracks = [&](const std::vector<ShiftedTrack> &tracks, const QString &playlist) {
                QVariantList files;
                for (const ShiftedTrack &track : tracks) {
                    writeBeatChordWav(computer / track.name, track.seconds, 120.0, aMinor);
                    files.push_back(pathToQString(computer / track.name));
                }
                assert(offer(files, playlist, true));
                assert(controller.lastResult().value("staged").toInt() == static_cast<int>(tracks.size()));
                assert(saveNow().value("error").toString().isEmpty());
                std::map<std::string, std::pair<QString, double>> placed;
                for (const ShiftedTrack &track : tracks) {
                    const std::vector<domain::Track> rows = rowsOf(track.name);
                    const auto grid = infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer), rows[0].sourceId);
                    placed[track.name].second = std::round(grid[8].timeMs);
                    stageCue(QStringLiteral("rekordbox"), rows[0], placed[track.name].second, true, 1);
                    stageCue(QStringLiteral("engine"), rows[2], placed[track.name].second, true, 1);
                }
                assert(saveNow().value("written").toInt() == 2 * static_cast<int>(tracks.size()));
                for (const ShiftedTrack &track : tracks) {
                    writeBeatChordWav(onStick / track.name, track.seconds, 120.0, aMinor, track.firstBeat);
                }
                analyseAgainOn(playlist);
                for (const QVariant &entry : controller.cueReview()) {
                    const QVariantMap review = entry.toMap();
                    for (const ShiftedTrack &track : tracks) {
                        const std::string stem = track.name.substr(0, track.name.size() - 4);
                        if (review.value("title").toString().startsWith(QString::fromStdString(stem))) {
                            placed[track.name].first = review.value("id").toString();
                            std::cerr << "  " << stem << ": largest move " << review.value("largestMoveMs").toDouble()
                                      << " ms" << std::endl;
                        }
                    }
                }
                for (const ShiftedTrack &track : tracks) {
                    assert(!placed[track.name].first.isEmpty());
                }
                return placed;
            };
            const auto logLineOf = [](const std::string &log, const std::string &title) {
                const auto at = log.find("track-reanalysis: analysed \"" + title + "\"");
                assert(at != std::string::npos);
                return log.substr(at, log.find('\n', at) - at);
            };

            // 16r. The person's own switches. Two tracks as in 16q, about 5 ms
            //      and 40 ms, at the threshold of 10: the near one switched off
            //      by hand, the far one on. Apply to all leaves both as the
            //      person set them, at 50, 0 and 10, and says how many kept a
            //      choice the threshold would have turned; Move none and Move
            //      all reach them all the same, and are the person's choice
            //      too. While the save writes, every switch change is refused.
            //      Saved: the near track's cue exactly where it was in all
            //      three libraries and its log line without "on their own";
            //      the far one moved, by the person's choice.
            {
                assert(controller.cueFollowThresholdMs() == DefaultCueFollowThresholdMs);
                const auto placed = shiftedTracks({{"x near.wav", 71, 0.255}, {"x far.wav", 72, 0.29}}, QStringLiteral("Hand"));
                const QString nearId = placed.at("x near.wav").first;
                const QString farId = placed.at("x far.wav").first;
                assert(controller.movesCues(nearId) && !controller.movesCues(farId));
                assert(controller.setMoveCues(nearId, false) && controller.setMoveCues(farId, true));
                {
                    QSignalSpy choice(&controller, &TrackImportController::moveCuesChanged);
                    // At 50 the threshold would turn the near one on, at 0 the
                    // far one off, at 10 both.
                    assert(controller.applyCueThreshold(50) == 1);
                    assert(!controller.movesCues(nearId) && controller.movesCues(farId));
                    assert(controller.applyCueThreshold(0) == 1);
                    assert(!controller.movesCues(nearId) && controller.movesCues(farId));
                    assert(controller.applyCueThreshold(DefaultCueFollowThresholdMs) == 2);
                    assert(!controller.movesCues(nearId) && controller.movesCues(farId));
                    assert(choice.count() == 0);
                }
                assert(controller.setMoveCuesForAll(false));
                assert(!controller.movesCues(nearId) && !controller.movesCues(farId));
                assert(controller.setMoveCuesForAll(true));
                assert(controller.movesCues(nearId) && controller.movesCues(farId));
                // Move all was the person's: at 10 the far one stays on.
                assert(controller.applyCueThreshold(DefaultCueFollowThresholdMs) == 1);
                assert(controller.movesCues(nearId) && controller.movesCues(farId));
                assert(controller.setMoveCues(nearId, false));

                const std::vector<domain::Track> before = rowsOf("x near.wav");
                assert(before.size() == 3);
                // While the save writes (inside its first change, on the GUI
                // thread as the review would): every change refused, nothing
                // turned, the threshold kept.
                bool tried = false;
                bool refused = false;
                ReanalyseTrackChange::setStepHookForTesting([&](const std::string &step) {
                    if (tried || step.rfind("engine-grid:", 0) != 0) {
                        return;
                    }
                    tried = true;
                    QMetaObject::invokeMethod(
                        &controller,
                        [&] {
                            refused = controller.saveWriting() && !controller.setMoveCues(nearId, true)
                                      && !controller.setMoveCuesForAll(true) && controller.applyCueThreshold(50) == -1
                                      && !controller.movesCues(nearId) && controller.movesCues(farId)
                                      && controller.cueFollowThresholdMs() == DefaultCueFollowThresholdMs;
                        },
                        Qt::BlockingQueuedConnection);
                });
                const std::size_t logFrom = logSize();
                const QVariantMap saved = saveNow();
                ReanalyseTrackChange::setStepHookForTesting({});
                assert(tried && refused);
                assert(!controller.saveWriting());
                assert(saved.value("written").toInt() == 2);
                const char *libraries[] = {"DeviceLibrary", "OneLibrary", "Engine DJ"};
                const std::vector<domain::Track> after = rowsOf("x near.wav");
                assert(after.size() == 3);
                for (std::size_t i = 0; i < after.size(); ++i) {
                    std::cerr << "  x near " << libraries[i] << ": hot cue " << cueAt(before[i], true) << " to "
                              << cueAt(after[i], true) << std::endl;
                    assert(!cuesOf(before[i]).empty() && cuesOf(after[i]) == cuesOf(before[i]));
                }
                const std::vector<domain::Track> farOne = rowsOf("x far.wav");
                assert(farOne.size() == 3);
                for (const domain::Track &row : farOne) {
                    assert(std::abs(cueAt(row, true) - (placed.at("x far.wav").second + 40.0)) < 4.0);
                }
                const std::string log = logSince(logFrom);
                const std::string nearLine = logLineOf(log, "x near");
                assert(nearLine.find("on their own") == std::string::npos);
                assert(nearLine.find("moved Hot cue") == std::string::npos);
                const std::string farLine = logLineOf(log, "x far");
                assert(farLine.find("moved Hot cue 1") != std::string::npos);
                assert(farLine.find("on their own") == std::string::npos);
                std::cout << "case 16r (switches set by hand: Apply to all leaves them and counts them, Move all and Move "
                             "none reach them; refused while the save writes; a small track switched off keeps its cues "
                             "in all three libraries) OK\n";
            }

            // 16s. A track the threshold switched on, then Move all: the move is
            //      the person's, and the log does not say it moved on its own.
            {
                const auto placed = shiftedTracks({{"y near.wav", 73, 0.255}}, QStringLiteral("Mine"));
                const QString nearId = placed.at("y near.wav").first;
                assert(controller.movesCues(nearId));
                assert(controller.setMoveCuesForAll(true));
                const std::size_t logFrom = logSize();
                assert(saveNow().value("written").toInt() == 1);
                const std::string line = logLineOf(logSince(logFrom), "y near");
                std::cerr << "  y near: ..." << line.substr(line.find("; its cue points") == std::string::npos ? 0 : line.find("; its cue points"), 160)
                          << std::endl;
                assert(line.find("moved Hot cue 1") != std::string::npos);
                assert(line.find("on their own") == std::string::npos);
                std::cout << "case 16s (a track the threshold switched on, then Move all: moved, and not said to have "
                             "moved on its own) OK\n";
            }

            // 16t. Near the track's start rekordbox keeps whole ms and Engine
            //      samples, so a grid moving its first beat from 2.2 ms to the
            //      start meets each library's copy of a cue differently: an
            //      intro loop over four beats at 2 ms in rekordbox and 2.4 ms in
            //      Engine (one start held at 0, the other not), and a hot cue
            //      at 1 ms in rekordbox and 0.8 ms in Engine (one a move of
            //      1 ms, the other under the minimum). No analyser puts a beat
            //      that near the start of a test file, so the review's two
            //      grids are set by hand: 120 BPM from 2.2 ms, and from 0. The
            //      save refuses nothing, and the cues move in all three
            //      libraries.
            {
                writeBeatChordWav(computer / "z start.wav", 49, 120.0, aMinor);
                assert(offer(QVariantList{pathToQString(computer / "z start.wav")}, QStringLiteral("Start"), true));
                assert(saveNow().value("error").toString().isEmpty());
                std::vector<domain::Track> rows = rowsOf("z start.wav");
                const double first = 2.0;
                const double fourth = 2002.0;
                const auto stageLoop = [&](const QString &format, const domain::Track &row, double from, double to) {
                    const QString path = format == QLatin1String("engine") ? engine : pioneer;
                    assert(session->stage(std::make_unique<AddCueChange>(
                        format, path, QString::fromStdString(row.sourceId), from, QStringLiteral("hot"), 1,
                        QStringLiteral("#00FF00"), QStringLiteral("intro"), true, to, QStringLiteral("t"))));
                };
                stageLoop(QStringLiteral("rekordbox"), rows[0], first, fourth);
                stageLoop(QStringLiteral("engine"), rows[2], first + 0.4, fourth + 0.4);
                stageCue(QStringLiteral("rekordbox"), rows[0], 1.0, true, 2);
                stageCue(QStringLiteral("engine"), rows[2], 0.8, true, 2);
                assert(saveNow().value("written").toInt() == 4);
                const std::vector<domain::Track> before = rowsOf("z start.wav");
                const auto padOf = [](const domain::Track &row, int pad) {
                    for (const auto &cue : row.cues) {
                        if (cue.kind == domain::CuePoint::Kind::Hot && cue.hotCueNumber == pad) {
                            return cue;
                        }
                    }
                    assert(false && "the pad is set");
                    return domain::CuePoint{};
                };
                for (const domain::Track &row : before) {
                    std::cerr << "  z start " << row.format << ": loop " << padOf(row, 1).positionMs << " to "
                              << padOf(row, 1).loopEndMs << ", hot cue 2 at " << padOf(row, 2).positionMs << std::endl;
                }

                writeBeatChordWav(onStick / "z start.wav", 49, 120.0, aMinor, 0.29);
                analyseAgainOn(QStringLiteral("Start"));
                std::shared_ptr<ReanalyseTrackChange> change;
                for (const auto &pending : session->pendingChanges()) {
                    if (auto again = std::dynamic_pointer_cast<ReanalyseTrackChange>(pending);
                        again && again->subject().startsWith(QLatin1String("z start"))) {
                        change = again;
                    }
                }
                assert(change);
                ReanalyseTrackChange::CueReview review = change->cueReview();
                const double shift = -2.2;
                review.oldBeats.clear();
                review.newBeats.clear();
                for (int i = 0; i < 90; ++i) {
                    review.oldBeats.push_back(2.2 + i * 500.0);
                    review.newBeats.push_back(i * 500.0);
                }
                // The cues the review read from the stick are the ones placed.
                assert(review.cues.size() == 2);
                review.plan = application::planCueGridMoves(review.cues, review.oldBeats, review.newBeats);
                assert(review.plan.verdict == application::CueGridPlan::Verdict::Moves);
                change->setCueReview(review);
                change->setMoveCues(true);
                const std::size_t from = logSize();
                const QVariantMap summary = saveNow();
                const std::string log = logSince(from);
                assert(summary.value("written").toInt() == 1);
                assert(log.find("holds other cue points than the review showed") == std::string::npos
                       && "no library is taken for holding other cues");
                assert(!summary.value("notes").toString().contains(QLatin1String("were left where they are")));
                const std::vector<domain::Track> after = rowsOf("z start.wav");
                const char *libraries[] = {"DeviceLibrary", "OneLibrary", "Engine DJ"};
                for (std::size_t i = 0; i < after.size(); ++i) {
                    const domain::CuePoint loopWas = padOf(before[i], 1);
                    const domain::CuePoint loopNow = padOf(after[i], 1);
                    const domain::CuePoint hotNow = padOf(after[i], 2);
                    std::cerr << "  z start " << libraries[i] << ": loop " << loopNow.positionMs << " to " << loopNow.loopEndMs
                              << ", hot cue 2 at " << hotNow.positionMs << std::endl;
                    // The loop's start at the track's start, or 0.2 ms after it
                    // in Engine; its end on its beat, moved by the grid's amount
                    // (rekordbox's whole ms cut it by up to 1 ms more).
                    assert(loopNow.positionMs >= 0.0 && loopNow.positionMs < 0.5);
                    assert(loopNow.positionMs < loopWas.positionMs - 0.5 && "the loop moved");
                    assert(std::abs(loopNow.loopEndMs - (loopWas.loopEndMs + shift)) < 1.0 + 1e-6);
                    // Hot cue 2 at the start, within the millisecond rekordbox
                    // keeps, in every library.
                    assert(hotNow.positionMs >= 0.0 && hotNow.positionMs < 1.0);
                }
                assert(std::abs(padOf(after[0], 2).positionMs) < 1e-6 && "rekordbox's hot cue 2 moved to the start");
                std::cout << "case 16t (near the start, a loop held at 0 in one library and not in another, and a cue "
                             "moved in one and under a millisecond in another: the cues move in all three libraries) OK\n";
            }
        }
    }


    // 17. The review's strip on one timeline: an MP3's analysis is on the
    //     decoder's, 26 ms earlier than rekordbox's where grid and cues
    //     are. A kick the decoder hears at 2.000 s sits under the new
    //     grid's beat at 2.026 s in the strip, the cue moved onto it.
    if (runs(1)) {
        auto analysis = std::make_shared<ImportAnalysis>();
        analysis->waveform.sampleRateHz = 44100;
        analysis->waveform.sampleCount = 10 * 44100;
        analysis->waveform.entries.assign(1500, domain::WaveformEntry{});
        analysis->waveform.entries[300] = {1.0f, 1.0f, 1.0f, 1.0f};  // 2.000 s as decoded
        for (int i = 0; i < 20; ++i) {
            analysis->beats.push_back({i * 500.0, i % 4 + 1});
        }
        analysis->bpm = 120.0;
        ReanalyseTrackChange change(pathToUtf8(stick.root / "Contents" / "x.mp3"), "/Contents/x.mp3", pathToQString(stick.root),
                                    pioneer, QString(), {}, analysis, {}, QStringLiteral("x"), QString(), 1);
        ReanalyseTrackChange::CueReview review;
        const double offset = 26.0;
        for (int i = 0; i < 20; ++i) {
            review.oldBeats.push_back(i * 500.0);           // the old grid, on rekordbox's timeline
            review.newBeats.push_back(i * 500.0 + offset);  // the analysis's, moved onto it
        }
        domain::CuePoint cue;
        cue.kind = domain::CuePoint::Kind::Hot;
        cue.hotCueNumber = 3;
        cue.positionMs = 2000.0;
        review.cues = {cue};
        review.plan = application::planCueGridMoves(review.cues, review.oldBeats, review.newBeats);
        review.waveformOffsetMs = offset;
        change.setCueReview(review);
        assert(review.plan.moves.size() == 1 && std::abs(review.plan.moves[0].newMs - 2026.0) < 1e-6);
        const QVariantMap strip = change.reviewStrip(review.plan.moves[0]);
        const QVariantList columns = strip.value("columns").toList();
        int loudest = -1;
        for (int i = 0; i < columns.size(); ++i) {
            if (columns[i].toMap().value("low").toDouble() > 0.5) {
                loudest = i;
            }
        }
        assert(loudest >= 0);
        const double columnMs = 1000.0 / 150.0;
        const double kickInStrip = loudest * columnMs;
        const double newCue = strip.value("newCueMs").toDouble();
        std::cerr << "  strip: the kick at " << kickInStrip << " ms, the new cue at " << newCue << " ms, the old at "
                  << strip.value("oldCueMs").toDouble() << std::endl;
        assert(std::abs(kickInStrip - newCue) < columnMs);
        assert(std::abs(newCue - strip.value("oldCueMs").toDouble() - offset) < 1e-6);
        bool onBeat = false;
        for (const QVariant &beat : strip.value("newBeats").toList()) {
            onBeat = onBeat || std::abs(beat.toDouble() - newCue) < 1e-6;
        }
        assert(onBeat);
        std::cout << "case 17 (the strip of an MP3: waveform, grids and cues on rekordbox's timeline, the kick under "
                     "the new beat) OK\n";
    }

    // 17b. The strip of a cue whose window reaches past the end of the
    //      audio, as on a file trimmed shorter than the row that holds
    //      its cues (#306): the strip spans the whole window around the
    //      cue, the waveform's columns are in it and the rest of the
    //      window is empty columns, and every marker sits inside the
    //      strip at its place, so the picture shows the waveform there
    //      is and the cue where it is.
    if (runs(1)) {
        auto analysis = std::make_shared<ImportAnalysis>();
        analysis->waveform.sampleRateHz = 44100;
        analysis->waveform.sampleCount = 10 * 44100;
        analysis->waveform.entries.assign(1500, domain::WaveformEntry{0.8f, 0.4f, 0.1f, 0.9f});  // 10 s, loud
        for (int i = 0; i < 20; ++i) {
            analysis->beats.push_back({i * 500.0, i % 4 + 1});
        }
        analysis->bpm = 120.0;
        ReanalyseTrackChange change(pathToUtf8(stick.root / "Contents" / "x.mp3"), "/Contents/x.mp3", pathToQString(stick.root),
                                    pioneer, QString(), {}, analysis, {}, QStringLiteral("x"), QString(), 1);
        ReanalyseTrackChange::CueReview review;
        const double offset = 26.0;
        for (int i = 0; i < 20; ++i) {
            review.oldBeats.push_back(i * 500.0);           // the old grid, on rekordbox's timeline
            review.newBeats.push_back(i * 500.0 + offset);  // the analysis's, moved onto it
        }
        domain::CuePoint loop;
        loop.kind = domain::CuePoint::Kind::Hot;
        loop.hotCueNumber = 3;
        loop.isLoop = true;
        loop.positionMs = 9500.0;   // the old grid's last beat
        loop.loopEndMs = 11500.0;  // past the end of the 10 s audio
        review.cues = {loop};
        review.plan = application::planCueGridMoves(review.cues, review.oldBeats, review.newBeats);
        review.waveformOffsetMs = offset;
        change.setCueReview(review);
        assert(review.plan.moves.size() == 1 && review.plan.moves[0].isLoop);
        const QVariantMap strip = change.reviewStrip(review.plan.moves[0]);
        const double columnMs = 1000.0 / 150.0;
        const double span = strip.value("spanMs").toDouble();
        const QVariantList columns = strip.value("columns").toList();
        std::cerr << "  strip of the loop past the end: span " << span << " ms, " << columns.size() << " columns, old cue "
                  << strip.value("oldCueMs").toDouble() << ", new cue " << strip.value("newCueMs").toDouble()
                  << ", old end " << strip.value("oldEndMs").toDouble() << ", new end " << strip.value("newEndMs").toDouble()
                  << std::endl;
        // The window around the cue runs from 8.5 s to 12.5 s (two beats of
        // the 500 ms grid either side): the strip spans all of it, not
        // only the part the audio covers.
        assert(span > 3900.0 && span < 4200.0);
        assert(columns.size() > 500 && std::abs(columns.size() * columnMs - span) < columnMs);
        // Every marker is inside the strip at its place.
        for (const char *key : {"oldCueMs", "newCueMs", "oldEndMs", "newEndMs"}) {
            const double at = strip.value(key).toDouble();
            assert(at >= 0.0 && at <= span && key);
        }
        // The waveform's columns are there where the audio is (8.5 s to
        // 10.026 s of it), empty past its end: about 229 loud columns,
        // then more than 300 empty ones.
        int loud = 0;
        for (int i = 0; i < columns.size(); ++i) {
            if (columns[i].toMap().value("low").toDouble() > 0.5) {
                ++loud;
            }
        }
        std::cerr << "  loud columns " << loud << " of " << columns.size() << std::endl;
        assert(loud >= 220 && loud <= 235);
        assert(columns.size() - loud > 300);

        // A cue whose whole window is past the end of the audio (an
        // Engine-only loop of a row made for the longer file): the strip
        // still spans the window and holds the markers at their places,
        // instead of collapsing to no columns and no span.
        application::CueGridMove past;
        past.oldMs = 13000.0;
        past.newMs = 13026.0;
        const QVariantMap pastStrip = change.reviewStrip(past);
        const double pastSpan = pastStrip.value("spanMs").toDouble();
        const QVariantList pastColumns = pastStrip.value("columns").toList();
        std::cerr << "  strip of the cue past the end: span " << pastSpan << " ms, " << pastColumns.size()
                  << " columns, cue at " << pastStrip.value("oldCueMs").toDouble() << std::endl;
        assert(pastSpan > 2000.0 && pastSpan < 2100.0);
        assert(pastColumns.size() > 300 && std::abs(pastColumns.size() * columnMs - pastSpan) < columnMs);
        assert(pastStrip.value("oldCueMs").toDouble() >= 0.0 && pastStrip.value("oldCueMs").toDouble() <= pastSpan);
        assert(pastStrip.value("newCueMs").toDouble() >= 0.0 && pastStrip.value("newCueMs").toDouble() <= pastSpan);

        // A loop over the whole track: both its ends are in the strip.
        application::CueGridMove whole = review.plan.moves[0];
        whole.oldMs = 0.0;
        whole.newMs = offset;
        whole.oldEndMs = 10000.0;
        whole.newEndMs = 10000.0 + offset;
        const QVariantMap wholeStrip = change.reviewStrip(whole);
        assert(wholeStrip.value("oldCueMs").toDouble() >= 0.0
               && wholeStrip.value("newEndMs").toDouble() <= wholeStrip.value("spanMs").toDouble());

        // A loop end no track has (a damaged row): the strip is no longer
        // than the audio and two beats either side, with the loop's start
        // in it. 100 s past the end
        // first, so a strip without a bound fails here and not by using
        // up the memory.
        for (const double end : {110000.0, 1e12, -1e12, std::numeric_limits<double>::infinity(),
                                 std::numeric_limits<double>::quiet_NaN()}) {
            application::CueGridMove farOne = review.plan.moves[0];
            farOne.oldEndMs = end;
            farOne.newEndMs = end;
            const QVariantMap farStrip = change.reviewStrip(farOne);
            const double farSpan = farStrip.value("spanMs").toDouble();
            const qsizetype farColumns = farStrip.value("columns").toList().size();
            std::cerr << "  strip of the loop ending at " << end << ": span " << farSpan << " ms, " << farColumns
                      << " columns, cue at " << farStrip.value("oldCueMs").toDouble() << std::endl;
            assert(farColumns > 0 && farColumns <= 1500 + 4 + 2 * 150 + 2);  // audio, offset, beats
            assert(std::abs(farColumns * columnMs - farSpan) < columnMs);
            for (const char *key : {"oldCueMs", "newCueMs"}) {
                const double at = farStrip.value(key).toDouble();
                assert(at >= 0.0 && at <= farSpan && key);
            }
        }
        // Nor has a track a cue there: no strip.
        for (const double place : {1e300, std::numeric_limits<double>::quiet_NaN()}) {
            application::CueGridMove nowhere;
            nowhere.oldMs = place;
            nowhere.newMs = place;
            assert(change.reviewStrip(nowhere).isEmpty());
        }

        // A track without a waveform: no columns, so the view draws none,
        // and not a row of empty ones. The markers keep their places.
        auto unseen = std::make_shared<ImportAnalysis>(*analysis);
        unseen->waveform = {};
        ReanalyseTrackChange withoutWaveform(pathToUtf8(stick.root / "Contents" / "x.mp3"), "/Contents/x.mp3",
                                             pathToQString(stick.root), pioneer, QString(), {}, unseen, {},
                                             QStringLiteral("x"), QString(), 1);
        withoutWaveform.setCueReview(review);
        const QVariantMap bare = withoutWaveform.reviewStrip(review.plan.moves[0]);
        std::cerr << "  strip without a waveform: " << bare.value("columns").toList().size() << " columns" << std::endl;
        assert(bare.value("columns").toList().isEmpty());
        assert(bare.value("oldCueMs").toDouble() > 900.0
               && bare.value("oldEndMs").toDouble() < bare.value("spanMs").toDouble());
        std::cout << "case 17b (the strip past the end of the audio: the window spanned, the waveform's columns and the "
                     "markers at their places; no longer than the audio; no columns without a waveform) OK\n";
    }

    // 18. The analysis ledger (<stick>/Seabass/analysis.tsv.gz). An import
    //     records each track it analysed: the analyser's revisions, the
    //     tempo range, the file on the stick, and the grids the libraries
    //     hold afterwards, each fingerprint compared with the library's own.
    //     Analyse again updates the entry; a track it leaves alone gets
    //     none; a save that goes back, and Undo Last Save, leave the file as
    //     it was before; a damaged ledger is moved aside by the next save
    //     that records and a new one started, never written over, and one
    //     that cannot be read is left as it is, a warning on a save that
    //     landed, and so is one that can be read and not written; with
    //     either, Analyse again leaves a track alone it cannot tell. A grid
    //     that cannot be read back is "-", never a failed save; an import
    //     whose source was replaced after its analysis (another size, or
    //     a time more than 2 s from the one analysed) records nothing.
    //     Each entry holds the grid's confidence, whether it follows the
    //     tempo and the key's margin as the analyser reported them.
    if (runs(1)) {
        namespace local = infrastructure::local;
        const fs::path ledgerFile = infrastructure::paths::stickAnalysisLedger(stick.root);
        const fs::path onStick = stick.root / "Contents" / "UnknownArtist" / "track_import_controller_computer";
        const auto bytesOf = [](const fs::path &file) {
            std::ifstream in(file, std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(in)), {});
        };
        const auto readLedger = [&]() {
            std::string error;
            const local::AnalysisLedger ledger = local::readAnalysisLedger(stick.root, &error);
            if (!error.empty()) {
                std::cerr << "  ledger: " << error << std::endl;
            }
            assert(error.empty());
            return ledger;
        };
        const auto keyOf = [&](const std::string &name) {
            return application::normalizedPathKey("Contents/UnknownArtist/track_import_controller_computer/" + name);
        };
        const auto saveNow = [&]() {
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            if (!session->lastSummary().value("error").toString().isEmpty()) {
                std::cerr << "save: " << session->lastSummary().value("error").toString().toStdString() << "\n";
            }
            return session->lastSummary();
        };
        const auto undoNow = [&]() {
            finished.clear();
            session->undoLastSave();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
        };
        const auto analyseAgainOn = [&](const QString &playlist) {
            assert(controller.analyseAgain(pioneer, engine, playlist));
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
            assert(controller.errorMessage().isEmpty());
            return controller.lastReanalysis();
        };
        const auto rowOf = [](auto &&reader, const std::string &name) {
            for (const auto &track : reader.readAll()) {
                if (pathToUtf8(pathFromUtf8(track.filePath).filename()) == name) {
                    return track;
                }
            }
            assert(false && "the track is in the library");
            return domain::Track{};
        };
        const auto logText = [&]() { return bytesOf(stick.root / "Seabass" / "seabass.log"); };
        // The entry against the stick and the libraries as they are now.
        const auto checkEntry = [&](const std::string &name, const local::AnalysisLedgerEntry &entry,
                                    const std::string &analyserSettings = "-") {
            std::cerr << "  " << name << ": settings '" << entry.analyserSettings << "'" << std::endl;
            assert(entry.analyserSettings == analyserSettings);
            const fs::path file = onStick / name;
            const musicanalyze::Revisions revisions = musicanalyze::revisions();
            assert(entry.pathKey == keyOf(name));
            assert(entry.inputRevision == infrastructure::audio::AnalysisInputRevision);
            assert(entry.gridRevision == revisions.grid && entry.keyRevision == revisions.key
                   && entry.waveformRevision == revisions.waveform);
            assert(entry.libraryVersion == musicanalyze::version());
            QSettings settings = openSeabassSettings();
            const domain::TempoRange range = storedAnalysisGridOptions(settings).tempoRange.normalized();
            std::cerr << "  " << name << ": tempo " << entry.tempoMin << " to " << entry.tempoMax << ", key '" << entry.key
                      << "' written " << entry.keyWritten << std::endl;
            assert(entry.tempoMin == local::formatTempoBpm(range.lowestBpm)
                   && entry.tempoMax == local::formatTempoBpm(range.highestBpm));
            assert(entry.fileSize == fs::file_size(file));
            assert(entry.fileMtimeUnix == infrastructure::stick_backup::toUnixSeconds(fs::last_write_time(file)));
            const domain::Track pdb = rowOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)), name);
            const domain::Track engineRow = rowOf(infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()), name);
            assert(!pdb.analysisFile.empty());
            const std::string rekordboxNow = infrastructure::rekordbox::pqtzGridFingerprint(
                infrastructure::rekordbox::AnlzFile::readRaw(pathToUtf8(stick.root / pathFromUtf8(pdb.analysisFile.substr(1)))));
            const std::string engineNow =
                infrastructure::engine::LibdjinteropEngineCueWriter(stick.engineUtf8()).gridFingerprintOf(engineRow.sourceId);
            assert(!rekordboxNow.empty() && entry.rekordboxGrid == rekordboxNow);
            assert(!engineNow.empty() && entry.engineGrid == engineNow);
            assert(entry.keyWritten == (!entry.key.empty() && pdb.key == entry.key));
            assert(entry.analysedAtUnix > 0);
            // How sure the analyser was, as it reported it for this file:
            // the same file analysed again gives the same numbers.
            const auto heard = analyseForImport(pathToUtf8(file), application::CancellationToken{}, storedAnalysisGridOptions(settings));
            assert(heard && heard->provenance);
            std::cerr << "  " << name << ": grid confidence " << entry.gridConfidence << " (analyser "
                      << heard->confidence << "), follows tempo " << entry.gridFollowsTempo << ", key margin '"
                      << entry.keyMargin << "' (analyser " << heard->keyMargin << ")" << std::endl;
            assert(!heard->beats.empty() && "both ledger tracks have a grid");
            assert(!entry.gridConfidence.empty() && entry.gridConfidence == local::formatGridConfidence(heard->confidence));
            assert(entry.gridFollowsTempo == (heard->followsTempo ? "1" : "0"));
            assert(entry.key == heard->key);
            assert(entry.key.empty() ? entry.keyMargin.empty()
                                     : !entry.keyMargin.empty() && entry.keyMargin == local::formatKeyMargin(heard->keyMargin));
        };

        // 18a. The import. v one has a key to hear, and no tag naming one:
        //      the key goes into the rows and the entry says so.
        const std::vector<double> aMinor{110.0, 130.81, 164.81, 220.0, 261.63, 329.63};
        writeBeatChordWav(computer / "v one.wav", 37, 128.0, aMinor);
        writeBeatWav(computer / "v two.wav", 38, 128.0);
        assert(offer(QVariantList{pathToQString(computer / "v one.wav"), pathToQString(computer / "v two.wav")},
                     QStringLiteral("Ledger"), true));
        assert(controller.lastResult().value("withGrid").toInt() == 2);
        const local::AnalysisLedger beforeImport = readLedger();
        assert(beforeImport.count(keyOf("v one.wav")) == 0);
        assert(saveNow().value("error").toString().isEmpty());
        const local::AnalysisLedger imported = readLedger();
        assert(imported.size() == beforeImport.size() + 2);
        checkEntry("v one.wav", imported.at(keyOf("v one.wav")));
        checkEntry("v two.wav", imported.at(keyOf("v two.wav")));
        assert(!imported.at(keyOf("v one.wav")).key.empty() && imported.at(keyOf("v one.wav")).keyWritten
               && "a key heard and written is recorded as written");
        for (const auto &[key, entry] : beforeImport) {
            assert(imported.at(key) == entry && "the entries of other tracks stay as they were");
        }
        std::cout << "case 18a (an import records each track: revisions, tempo range, size and time, and the grids "
                     "the libraries hold) OK\n";

        // 18b. v two's entry taken out, then its file made longer and v one's
        //      replaced by other music of the same size: Analyse again
        //      stages v one alone. First in a save that goes back (an
        //      import blocked by a folder where its file is to go).
        {
            local::AnalysisLedger without = imported;
            without.erase(keyOf("v two.wav"));
            std::string error;
            assert(local::writeAnalysisLedger(stick.root, without, [](const std::string &) {}, &error));
        }
        const std::string ledgerBefore = bytesOf(ledgerFile);
        writeBeatWav(onStick / "v one.wav", 37, 140.0);
        writeBeatWav(onStick / "v two.wav", 41, 128.0);
        // With both settings on while it is analysed, and off again by the
        // time it is saved: the entry has the ones it was analysed with.
        {
            QSettings settings = openSeabassSettings();
            settings.setValue(QLatin1String(AnalysisPreferWholeBpmKey), true);
            settings.setValue(QLatin1String(AnalysisStaticGridsOnlyKey), true);
            settings.sync();
        }
        QVariantMap again = analyseAgainOn(QStringLiteral("Ledger"));
        {
            QSettings settings = openSeabassSettings();
            settings.remove(QLatin1String(AnalysisPreferWholeBpmKey));
            settings.remove(QLatin1String(AnalysisStaticGridsOnlyKey));
            settings.sync();
        }
        assert(again.value("analysed").toInt() == 1 && again.value("leftAlone").toInt() == 1);
        {
            writeBeatWav(computer / "w blocked.wav", 42, 120.0);
            ImportRequest request;
            request.offered = {pathToUtf8(computer / "w blocked.wav")};
            request.rekordboxPath = pioneer;
            request.enginePath = engine;
            request.date = "2026-11-26";
            const PreparedImport prepared = prepareTrackImport(request, application::CancellationToken{});
            assert(prepared.refusal.empty() && !prepared.staged.changes.empty());
            assert(session->stageAll(prepared.staged.changes));
            QStringList importIds;
            fs::path destination;
            for (const auto &staged : prepared.staged.changes) {
                importIds << staged->id();
                if (const auto import = std::dynamic_pointer_cast<ImportTrackChange>(staged)) {
                    destination = pathFromUtf8(import->destinationFile());
                }
            }
            assert(!destination.empty());
            fs::create_directories(destination);  // in the way
            const std::size_t logBefore = logText().size();
            const QVariantMap failed = saveNow();
            assert(!failed.value("error").toString().isEmpty());
            // Analyse again was applied before the import failed: its
            // entry was noted, and the ledger as it was is the save going
            // back, not a save that never got that far.
            assert(logText().substr(logBefore).find("track-reanalysis: analysed ") != std::string::npos
                   && "Analyse again was applied in the save that went back");
            assert(bytesOf(ledgerFile) == ledgerBefore && "a save that went back leaves the ledger as it was");
            fs::remove(destination);
            session->unstageAll(importIds);
        }
        std::cout << "case 18b (a save that goes back: the ledger as it was) OK\n";

        // 18c. Saved: v one's entry is the new analysis, v two has none.
        {
            const QVariantMap saved = saveNow();
            assert(saved.value("error").toString().isEmpty() && saved.value("written").toInt() == 1);
            const local::AnalysisLedger after = readLedger();
            assert(after.size() == imported.size() - 1);
            assert(after.count(keyOf("v two.wav")) == 0 && "a track left alone gets no entry");
            const local::AnalysisLedgerEntry &one = after.at(keyOf("v one.wav"));
            checkEntry("v one.wav", one, "ws");
            assert(one.rekordboxGrid != imported.at(keyOf("v one.wav")).rekordboxGrid);
            assert(one.engineGrid != imported.at(keyOf("v one.wav")).engineGrid);
            assert(one.analysedAtUnix >= imported.at(keyOf("v one.wav")).analysedAtUnix);
            std::cout << "case 18c (Analyse again: the entry is the new analysis, the track left alone has none) OK\n";
        }

        // 18d. Undo Last Save: the ledger as it was before that save.
        undoNow();
        assert(bytesOf(ledgerFile) == ledgerBefore && "Undo Last Save puts the old ledger back");
        std::cout << "case 18d (Undo Last Save puts the ledger back) OK\n";

        // 18e. A damaged ledger: Analyse again cannot tell Seabass's grid from
        //      rekordbox's and leaves the track alone, the ledger as it is;
        //      an import that records lands, the damaged ledger moved aside
        //      (never written over), a new one started, and the save's
        //      warning says so.
        {
            {
                std::ofstream out(ledgerFile, std::ios::binary | std::ios::trunc);
                out << "not a ledger at all";
            }
            again = analyseAgainOn(QStringLiteral("Ledger"));
            assert(again.value("analysed").toInt() == 1);
            std::size_t logBefore = logText().size();
            QVariantMap saved = saveNow();
            assert(saved.value("error").toString().isEmpty() && saved.value("written").toInt() == 0);
            assert(logText().substr(logBefore).find("the analysis ledger that would tell is damaged or cannot be read")
                   != std::string::npos);
            assert(bytesOf(ledgerFile) == "not a ledger at all" && "Analyse again leaves a damaged ledger alone");
            writeBeatWav(computer / "v four.wav", 33, 128.0);
            assert(offer(QVariantList{pathToQString(computer / "v four.wav")}, QStringLiteral("Ledger Four"), true));
            logBefore = logText().size();
            saved = saveNow();
            assert(saved.value("error").toString().isEmpty() && saved.value("written").toInt() >= 1);
            std::cerr << "  warning: " << saved.value("warning").toString().toStdString() << std::endl;
            assert(saved.value("warning").toString().contains(QLatin1String("was damaged, so Seabass moved it aside")));
            const local::AnalysisLedger replaced = readLedger();
            assert(replaced.size() == 1);
            // A new ledger, no track in it analysed with a setting on:
            // format 2, which does not hold them.
            checkEntry("v four.wav", replaced.at(keyOf("v four.wav")), "?");
            bool aside = false;
            for (const auto &entry : fs::directory_iterator(ledgerFile.parent_path())) {
                const std::string name = pathToUtf8(entry.path().filename());
                if (name.rfind(pathToUtf8(ledgerFile.filename()) + ".damaged-", 0) == 0) {
                    aside = bytesOf(entry.path()) == "not a ledger at all";
                }
            }
            assert(aside && "the damaged ledger is kept beside, as it was");
            assert(logText().substr(logBefore).find("moved aside as") != std::string::npos);
            std::cout << "case 18e (a damaged ledger: Analyse again leaves the track alone; a save that records moves "
                         "it aside and starts a new one, saying so) OK\n";
        }

        // 18f. A ledger that cannot be read (a folder where it belongs):
        //      Analyse again leaves the track alone; an import lands, the
        //      ledger left as it is, not replaced, and the save says so in
        //      plain words.
        {
            fs::remove(ledgerFile);
            fs::create_directories(ledgerFile / "in the way");
            again = analyseAgainOn(QStringLiteral("Ledger"));
            assert(again.value("analysed").toInt() >= 1);
            std::size_t logBefore = logText().size();
            QVariantMap saved = saveNow();
            assert(saved.value("error").toString().isEmpty() && saved.value("written").toInt() == 0);
            assert(logText().substr(logBefore).find("the analysis ledger that would tell is damaged or cannot be read")
                   != std::string::npos);
            writeBeatWav(computer / "v five.wav", 34, 128.0);
            assert(offer(QVariantList{pathToQString(computer / "v five.wav")}, QStringLiteral("Ledger Five"), true));
            logBefore = logText().size();
            saved = saveNow();
            const std::string logged = logText().substr(logBefore);
            assert(logged.find("track(s) not recorded, the ledger left as it is") != std::string::npos);
            assert(logged.find("moved aside") == std::string::npos && logged.find("not written") == std::string::npos);
            std::cerr << "  warning: " << saved.value("warning").toString().toStdString() << std::endl;
            assert(saved.value("error").toString().isEmpty() && saved.value("written").toInt() >= 1);
            assert(saved.value("warning").toString().contains(
                QLatin1String("Your changes are saved, but Seabass could not record which tracks it analysed")));
            assert(saved.value("warning").toString().contains(QLatin1String("Seabass's command line tool, seabass-cli, can move the record aside"))
                   && "the warning says what the person can do");
            assert(fs::is_directory(ledgerFile / "in the way"));
            fs::remove_all(ledgerFile);
            std::cout << "case 18f (a ledger that cannot be read: Analyse again leaves the track alone, the ledger left "
                         "as it is, the save lands with a warning) OK\n";
        }

        // 18g. Analyse again, the analysis file not readable when the grid
        //      is read back for the ledger: the save lands, the entry
        //      records no rekordbox grid, Engine's as always.
        {
            again = analyseAgainOn(QStringLiteral("Ledger"));
            assert(again.value("analysed").toInt() == 1);
            int asked = 0;
            setBeforeLedgerGridReadForTesting([&asked](const std::string &) {
                ++asked;
                throw std::runtime_error("in the way");
            });
            const std::size_t logBefore = logText().size();
            const QVariantMap saved = saveNow();
            setBeforeLedgerGridReadForTesting({});
            assert(asked > 0);
            assert(saved.value("error").toString().isEmpty() && saved.value("written").toInt() == 1);
            assert(logText().substr(logBefore).find("could not be read for the analysis ledger (in the way)")
                   != std::string::npos);
            // A copy: the ledger readLedger() returns is a temporary, and a
            // reference into it dangled (#201: on macOS the freed strings
            // read back empty, on Linux they still held their text).
            const local::AnalysisLedgerEntry one = readLedger().at(keyOf("v one.wav"));
            assert(one.rekordboxGrid.empty() && !one.engineGrid.empty());
            std::cout << "case 18g (a grid that cannot be read back for the ledger: \"-\", the save lands) OK\n";
        }

        // 18h. A ledger that can be read and not written: a folder where
        //      the atomic write puts its temporary file. The save lands
        //      with a warning that says what to do, and the ledger stays
        //      as it was.
        {
            again = analyseAgainOn(QStringLiteral("Ledger"));
            assert(again.value("analysed").toInt() == 1);
            const std::string before = bytesOf(ledgerFile);
            assert(!before.empty());
            fs::path temporary = ledgerFile;
            temporary += ".tmp-seabass-write";
            fs::create_directories(temporary / "in the way");
            const std::size_t logBefore = logText().size();
            const QVariantMap saved = saveNow();
            fs::remove_all(temporary);
            std::cerr << "  warning: " << saved.value("warning").toString().toStdString() << std::endl;
            assert(saved.value("error").toString().isEmpty() && saved.value("written").toInt() == 1);
            assert(logText().substr(logBefore).find("analysis ledger: not written") != std::string::npos);
            assert(saved.value("warning").toString().contains(
                QLatin1String("Your changes are saved, but Seabass could not record which tracks it analysed")));
            assert(saved.value("warning").toString().contains(QLatin1String("free space")));
            assert(bytesOf(ledgerFile) == before && "a ledger that could not be written stays as it was");
            std::cout << "case 18h (a ledger that can be read and not written: the save lands with a warning, the "
                         "ledger as it was) OK\n";
        }

        // 18i. An import whose source is replaced by a file of another size
        //      after its analysis: the file is copied, and nothing calls
        //      the analysis the copied file's (import_held_rows_test case 4:
        //      none of it is written).
        {
            writeBeatWav(computer / "x swapped.wav", 30, 128.0);
            assert(offer(QVariantList{pathToQString(computer / "x swapped.wav")}, QStringLiteral("Ledger"), false));
            writeBeatWav(computer / "x swapped.wav", 32, 128.0);
            const std::size_t logBefore = logText().size();
            const QVariantMap saved = saveNow();
            assert(saved.value("error").toString().isEmpty());
            assert(fs::file_size(onStick / "x swapped.wav") == fs::file_size(computer / "x swapped.wav"));
            assert(readLedger().count(keyOf("x swapped.wav")) == 0 && "an analysis of another file is not recorded");
            assert(logText().substr(logBefore).find("x swapped.wav is not recorded in the analysis ledger: the file copied")
                   != std::string::npos);
            std::cout << "case 18i (an import whose source was replaced after its analysis: no ledger entry) OK\n";
        }

        // 18j. Sources rewritten at the same size after their analysis: one
        //      modified 10 s later is not recorded, one 1 s later is (FAT
        //      keeps times in 2 s steps).
        {
            writeBeatWav(computer / "x touched.wav", 30, 126.0);
            writeBeatWav(computer / "x close.wav", 31, 126.0);
            assert(offer(QVariantList{pathToQString(computer / "x touched.wav"), pathToQString(computer / "x close.wav")},
                         QStringLiteral("Ledger"), false));
            const auto later = [&](const fs::path &file, int seconds) {
                fs::last_write_time(file, fs::last_write_time(file) + std::chrono::seconds(seconds));
            };
            later(computer / "x touched.wav", 10);
            later(computer / "x close.wav", 1);
            const std::size_t logBefore = logText().size();
            const QVariantMap saved = saveNow();
            assert(saved.value("error").toString().isEmpty());
            const local::AnalysisLedger after = readLedger();
            assert(after.count(keyOf("x touched.wav")) == 0 && "a source modified since its analysis is not recorded");
            assert(after.count(keyOf("x close.wav")) == 1 && "within 2 s it is the file analysed");
            assert(logText().substr(logBefore).find("x touched.wav is not recorded in the analysis ledger: the file "
                                                    "copied")
                   != std::string::npos);
            std::cout << "case 18j (a source rewritten at its size after its analysis: not recorded; within 2 s it "
                         "is) OK\n";
        }
    }

    // 19 to 22, on a stick of their own: the import's playlist changes
    // beside the playlist editor's, the possible duplicates asked for
    // when the start is refused, experimental features switched off, and
    // a controller that goes while a file is analysed.
    if (runs(1)) {
        const testing::EngineChangeStick fresh = testing::makeEngineChangeStick(fixture, "track_import_controller_fixes");
        testing::levelImportCounter(fresh);
        const QString freshPioneer = fresh.pioneerPath();
        const QString freshEngine = fresh.enginePath();
        LibraryEditSession *freshSession = registry->sessionFor(registry->libraryIdForPath(freshPioneer));
        assert(freshSession && freshSession != session);
        const fs::path in = computer / "fixes";
        const QStringList allThree{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")};
        TrackImportController fixes;
        fixes.setExperimentalEnabled(true);
        QSignalSpy fixesResults(&fixes, &TrackImportController::resultReady);
        const auto offerFresh = [&](const QVariantList &files, const QString &playlist, bool create) {
            const int before = fixesResults.count();
            if (!fixes.importFiles(freshPioneer, freshEngine, files, playlist, create)) {
                return false;
            }
            assert(waitFor(&fixes, &TrackImportController::busyChanged, [&] { return !fixes.busy(); }));
            return fixesResults.count() > before;
        };
        const auto saveFresh = [&]() {
            QSignalSpy done(freshSession, &LibraryEditSession::saveFinished);
            freshSession->save();
            assert(waitFor(freshSession, &LibraryEditSession::saveFinished, [&] { return !done.isEmpty(); }));
            return freshSession->lastSummary();
        };
        // Until `done`, with the events going: the worker's progress and
        // its end reach the controller through them.

        // 19. The import's CreatePlaylist and AddToPlaylist changes have
        //     ids of their own: the playlist editor's for the same playlist
        //     and file, staged after them, stand beside them rather than
        //     over them, and the save holds both: the playlist made once,
        //     each file in it once.
        writeWav(in / "f base.wav", 44100, 41);
        assert(offerFresh(QVariantList{pathToQString(in / "f base.wav")}, QString(), false));
        assert(fixes.stagedCount() == 1);
        assert(saveFresh().value("error").toString().isEmpty());
        const fs::path baseOnStick = fresh.root / "Contents" / "UnknownArtist" / "fixes" / "f base.wav";
        assert(fs::exists(baseOnStick));
        writeWav(in / "f one.wav", 44100, 42);
        assert(offerFresh(QVariantList{pathToQString(in / "f one.wav"), pathToQString(baseOnStick)},
                          QStringLiteral("Fresh"), true));
        assert(fixes.stagedCount() == 1 && fixes.lastResult().value("addedToPlaylist").toInt() == 1);
        // The playlist, the track, its entry, the entry of the stick's own.
        assert(freshSession->pendingCount() == 4);
        assert(freshSession->stage(std::make_unique<CreatePlaylistChange>(freshPioneer, freshEngine, "Fresh", allThree)));
        assert(freshSession->stage(std::make_unique<AddToPlaylistChange>(freshPioneer, freshEngine, "Fresh",
                                                                         pathToUtf8(baseOnStick),
                                                                         QStringLiteral("f base"), allThree)));
        assert(freshSession->pendingCount() == 6 && "the editor's changes are staged beside the import's");
        assert(fixes.stagedCount() == 1 && fixes.trackCountChange(QStringLiteral("Fresh")) == 2);
        const QVariantMap both = saveFresh();
        if (!both.value("error").toString().isEmpty()) {
            std::cerr << "save: " << both.value("error").toString().toStdString() << "\n";
        }
        assert(both.value("error").toString().isEmpty() && freshSession->pendingCount() == 0);
        const std::vector<std::string> freshOrder{"f one.wav", "f base.wav"};
        assert(playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(fresh.pioneer)), "Fresh") == freshOrder);
        assert(playlistOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(fresh.pioneer)), "Fresh") == freshOrder);
        assert(playlistOf(infrastructure::engine::LibdjinteropEngineReader(fresh.engineUtf8()), "Fresh") == freshOrder);
        // Taken back, the import takes its own changes and not the
        // editor's.
        writeWav(in / "f two.wav", 44100, 43);
        assert(offerFresh(QVariantList{pathToQString(in / "f two.wav")}, QStringLiteral("Fresh Two"), true));
        assert(freshSession->stage(std::make_unique<CreatePlaylistChange>(freshPioneer, freshEngine, "Fresh Two", allThree)));
        assert(freshSession->pendingCount() == 4);
        fixes.dropStaged();
        assert(freshSession->pendingCount() == 1 && freshSession->hasChange(CreatePlaylistChange::idFor("Fresh Two")));
        freshSession->discard();
        std::cout << "case 19 (the import's playlist changes and the editor's for the same playlist stand side by side) OK\n";

        // 20. The possible duplicates asked for while other edits wait:
        //     refused, and the batch staged from the offer stays.
        writeWav(in / "other" / "f one.wav", 44100, 44);  // the name and length of one on the stick
        writeWav(in / "f three.wav", 44100, 45);
        assert(offerFresh(QVariantList{pathToQString(in / "f three.wav"), pathToQString(in / "other" / "f one.wav")},
                          QStringLiteral("Fresh"), false));
        if (fixes.lastResult().value("possibleDuplicates").toInt() != 1) {
            for (const QVariant &line : fixes.lastResult().value("notImported").toList()) {
                std::cerr << line.toMap().value("name").toString().toStdString() << ": "
                          << line.toMap().value("why").toString().toStdString() << "\n";
            }
        }
        assert(fixes.stagedCount() == 1 && fixes.lastResult().value("possibleDuplicates").toInt() == 1);
        assert(freshSession->pendingCount() == 2);
        assert(freshSession->stage(std::make_unique<SkippingChange>()));
        assert(!fixes.importPossibleDuplicates());
        assert(fixes.errorMessage().contains(QLatin1String("Save or discard")));
        assert(fixes.stagedCount() == 1 && freshSession->pendingCount() == 3 && "the batch is as it was");
        freshSession->unstage(SkippingChange().id());
        assert(fixes.importPossibleDuplicates());
        assert(waitFor(&fixes, &TrackImportController::busyChanged, [&] { return !fixes.busy(); }));
        assert(fixes.errorMessage().isEmpty());
        assert(fixes.stagedCount() == 2 && freshSession->pendingCount() == 4 && "the batch again, with the duplicate");
        fixes.dropStaged();
        assert(freshSession->pendingCount() == 0);
        std::cout << "case 20 (possible duplicates refused while other edits wait: the batch stays) OK\n";

        // 21. Experimental features switched off: nothing new is staged,
        //     neither an offer nor Analyse again, nor an offer that was
        //     being prepared when they went off. What waits stays staged.
        writeWav(in / "f four.wav", 44100, 46);
        const QVariantList four{pathToQString(in / "f four.wav")};
        {
            // A controller no page has told: off.
            TrackImportController untold;
            assert(!untold.experimentalEnabled());
            assert(!untold.importFiles(freshPioneer, freshEngine, four, QStringLiteral("Fresh"), false));
            assert(untold.errorMessage().contains(QLatin1String("switched off")));
        }
        fixes.setExperimentalEnabled(false);
        assert(!fixes.importFiles(freshPioneer, freshEngine, four, QStringLiteral("Fresh"), false));
        assert(fixes.errorMessage().contains(QLatin1String("switched off")));
        assert(!fixes.analyseAgain(freshPioneer, freshEngine, QStringLiteral("Fresh")));
        assert(!fixes.busy() && freshSession->pendingCount() == 0);
        fixes.setExperimentalEnabled(true);
        auto held = std::make_shared<std::atomic<bool>>(true);
        auto entered = std::make_shared<std::atomic<bool>>(false);
        fixes.setAnalyserForTesting([held, entered](const std::string &, const application::CancellationToken &, std::string *) {
            entered->store(true);
            holdUntil("case 21's analysis", [&] { return !held->load(); });
            return std::shared_ptr<const ImportAnalysis>();
        });
        assert(fixes.importFiles(freshPioneer, freshEngine, four, QStringLiteral("Fresh"), false));
        assert(waitUntil([&] { return entered->load(); }));
        fixes.setExperimentalEnabled(false);
        held->store(false);
        assert(waitUntil([&] { return !fixes.busy(); }));
        assert(fixes.stagedCount() == 0 && freshSession->pendingCount() == 0 && "switched off meanwhile: not staged");
        assert(fixes.errorMessage().contains(QLatin1String("switched off")));
        fixes.setExperimentalEnabled(true);
        assert(offerFresh(four, QStringLiteral("Fresh"), false));
        assert(fixes.stagedCount() == 1 && freshSession->pendingCount() == 2);
        fixes.setExperimentalEnabled(false);
        assert(fixes.stagedCount() == 1 && freshSession->pendingCount() == 2 && "what waits stays staged");
        fixes.dropStaged();
        assert(freshSession->pendingCount() == 0 && "and can be taken back");
        fixes.setExperimentalEnabled(true);
        fixes.setAnalyserForTesting(nullptr);
        std::cout << "case 21 (experimental features off: nothing new is staged, what waits stays) OK\n";

        // 22. A controller that goes (Browse closed, the stick pulled)
        //     while a file is analysed does not wait for an analysis that
        //     does not look at its token: it is let go, and finishes
        //     alone, staging nothing.
        {
            auto release = std::make_shared<std::atomic<bool>>(false);
            auto started = std::make_shared<std::atomic<bool>>(false);
            auto finished = std::make_shared<std::atomic<bool>>(false);
            auto *closing = new TrackImportController;
            closing->setExperimentalEnabled(true);
            closing->setAnalyserForTesting([release, started, finished](const std::string &,
                                                                       const application::CancellationToken &, std::string *) {
                started->store(true);
                // Never asks the token: a decoder waiting for a file that
                // stopped answering. Held by the case, not for some seconds:
                // a controller that waits for it fails the case here, at the
                // hold's limit, and never by meeting it already over.
                holdUntil("case 22's analysis, which its controller must not wait for", [&] { return release->load(); });
                finished->store(true);
                return std::shared_ptr<const ImportAnalysis>();
            });
            writeWav(in / "f five.wav", 44100, 47);
            assert(closing->importFiles(freshPioneer, freshEngine, QVariantList{pathToQString(in / "f five.wav")},
                                        QStringLiteral("Fresh"), false));
            assert(waitUntil([&] { return started->load(); }));
            const auto before = std::chrono::steady_clock::now();
            delete closing;
            const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - before);
            std::cout << "  the controller went in " << took.count() << " ms" << std::endl;
            assert(took < std::chrono::milliseconds(1500) && "going away waits a moment, not for the analysis");
            assert(!finished->load() && "the worker was let go, not waited for");
            release->store(true);
            assert(waitUntil([&] { return finished->load(); }));
            assert(AsyncWorkers::instance().waitForAll(seabass::tests::HangLimit) && "and it ended alone");
            QCoreApplication::processEvents();
            assert(freshSession->pendingCount() == 0 && "nothing of it was staged");
        }
        std::cout << "case 22 (a controller going while a file is analysed is not held up by it) OK\n";
    }

    // 30, on a stick of its own: Own Recordings' import
    //     (importMakingPlaylistWhereMissing) joined by more files while it
    //     waits. The new files go before the waiting ones, at the batch's
    //     place; a place of their own is refused, the batch as it was. The
    //     rows shown before Save are what Save writes, in every library,
    //     the playlist made where it was missing and there once.
    if (runs(1)) {
        const testing::EngineChangeStick own = testing::makeEngineChangeStick(fixture, "track_import_controller_where_missing");
        testing::levelImportCounter(own);
        const QString ownPioneer = own.pioneerPath();
        const QString ownEngine = own.enginePath();
        LibraryEditSession *ownSession = registry->sessionFor(registry->libraryIdForPath(ownPioneer));
        assert(ownSession && ownSession != session);
        {
            const auto made = std::make_shared<CreatePlaylistChange>(
                ownPioneer, ownEngine, "Own Recordings", QStringList{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")});
            assert(testing::saveChanges({made}, ownPioneer, ownEngine).error.isEmpty());
        }
        const fs::path in = computer / "where missing";
        TrackImportController joins;
        joins.setExperimentalEnabled(true);
        QSignalSpy joinsResults(&joins, &TrackImportController::resultReady);
        const auto offerOwn = [&](const std::vector<std::string> &names, int atIndex) {
            QVariantList files;
            for (const std::string &name : names) {
                files << pathToQString(in / name);
            }
            const int before = joinsResults.count();
            if (!joins.importMakingPlaylistWhereMissing(ownPioneer, ownEngine, files, QStringLiteral("Own Recordings"),
                                                       atIndex)) {
                return false;
            }
            assert(waitFor(&joins, &TrackImportController::busyChanged, [&] { return !joins.busy(); }));
            return joinsResults.count() > before;
        };
        const auto saveOwn = [&]() {
            QSignalSpy done(ownSession, &LibraryEditSession::saveFinished);
            ownSession->save();
            assert(waitFor(ownSession, &LibraryEditSession::saveFinished, [&] { return !done.isEmpty(); }));
            return ownSession->lastSummary();
        };
        const auto shownRows = [&]() {
            std::vector<std::string> names;
            for (const QVariant &row : joins.stagedImport().value("rows").toList()) {
                names.push_back(pathToUtf8(pathFromUtf8(row.toMap().value("filePath").toString().toStdString()).filename()));
            }
            return names;
        };
        const auto shownPlace = [&]() { return joins.stagedImport().value("atIndex").toInt(); };
        const auto everywhere = [&](const std::vector<std::string> &expected) {
            for (const char *catalog : {"rekordbox", "onelibrary", "engine"}) {
                const PlaylistPathsRead paths = playlistPathsIn(catalog, pathToUtf8(std::string(catalog) == "engine" ? own.engine
                                                                                                  : own.pioneer));
                if (!paths.error.empty() || std::count(paths.paths.begin(), paths.paths.end(), "Own Recordings") != 1) {
                    std::cerr << "  " << catalog << " does not hold \"Own Recordings\" once (error \""
                              << paths.error << "\")\n";
                    return false;
                }
            }
            return playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(own.pioneer)), "Own Recordings") == expected
                && playlistOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(own.pioneer)), "Own Recordings") == expected
                && playlistOf(infrastructure::engine::LibdjinteropEngineReader(own.engineUtf8()), "Own Recordings") == expected;
        };
        for (int i = 1; i <= 7; ++i) {
            writeWav(in / ("o" + std::to_string(i) + ".wav"), 44100 / 2 * i, static_cast<std::int16_t>(70 + i));
        }
        // Three at the end: made in Engine, the only library without it.
        assert(offerOwn({"o1.wav", "o2.wav", "o3.wav"}, -1));
        assert(joins.stagedPlaylistIsNew() && "made where it is missing");
        assert(saveOwn().value("error").toString().isEmpty());
        assert(everywhere({"o1.wav", "o2.wav", "o3.wav"}));

        // One at the top; one more with no place of its own joins it there.
        assert(offerOwn({"o4.wav"}, 0));
        assert(!joins.stagedPlaylistIsNew() && "in every library now");
        assert(offerOwn({"o5.wav"}, -1));
        assert((shownRows() == std::vector<std::string>{"o5.wav", "o4.wav"}) && shownPlace() == 0);
        // One for the third place: refused, the batch where it was.
        const QString refused = [&] {
            joins.importMakingPlaylistWhereMissing(ownPioneer, ownEngine, QVariantList{pathToQString(in / "o6.wav")},
                                                   QStringLiteral("Own Recordings"), 2);
            return joins.errorMessage();
        }();
        if (refused.isEmpty() || joins.busy()) {
            std::cerr << "  a join at another place was taken\n";
            assert(false);
        }
        assert(refused.contains(QLatin1String("at place 1")) && refused.contains(QLatin1String("at place 3")));
        assert((shownRows() == std::vector<std::string>{"o5.wav", "o4.wav"}) && shownPlace() == 0);
        // At the batch's own place it joins, first.
        assert(offerOwn({"o6.wav"}, 0));
        const std::vector<std::string> shown = shownRows();
        assert((shown == std::vector<std::string>{"o6.wav", "o5.wav", "o4.wav"}) && shownPlace() == 0);
        assert(joins.errorMessage().isEmpty());
        // Saved as shown: the run at the top, the playlist's three after it.
        assert(saveOwn().value("error").toString().isEmpty());
        assert(everywhere({"o6.wav", "o5.wav", "o4.wav", "o1.wav", "o2.wav", "o3.wav"}));

        // A batch at the end, joined at the top: refused the other way too.
        assert(offerOwn({"o7.wav"}, -1));
        joins.importMakingPlaylistWhereMissing(ownPioneer, ownEngine, QVariantList{pathToQString(in / "o1.wav")},
                                               QStringLiteral("Own Recordings"), 0);
        assert(!joins.busy() && joins.errorMessage().contains(QLatin1String("at its end"))
               && joins.errorMessage().contains(QLatin1String("at place 1")));
        assert((shownRows() == std::vector<std::string>{"o7.wav"}));
        joins.dropStaged();
        assert(ownSession->pendingCount() == 0);
        std::cout << "case 30 (Own Recordings' import joined while it waits: the new files first at the batch's place, "
                     "another place refused; saved as shown, the playlist once in every library) OK\n";
    }

    // 23 to 27, on a stick of their own: what the track list shows of a
    // staged batch before Save (stagedImport) is the batch's changes as
    // the save will apply them, a row each, in their order; one row taken
    // back takes its unit and leaves the rest as they will be saved; and
    // the rows follow the save, a failed save and a discard.
    if (runs(1)) {
        const testing::EngineChangeStick rowsStick = testing::makeEngineChangeStick(fixture, "track_import_controller_rows");
        testing::levelImportCounter(rowsStick);
        const QString rowsPioneer = rowsStick.pioneerPath();
        const QString rowsEngine = rowsStick.enginePath();
        LibraryEditSession *rowsSession = registry->sessionFor(registry->libraryIdForPath(rowsPioneer));
        assert(rowsSession && rowsSession != session);
        const fs::path in = computer / "rows";
        TrackImportController shown;
        shown.setExperimentalEnabled(true);
        QSignalSpy shownResults(&shown, &TrackImportController::resultReady);
        // The one bar of each run, as the strip shows it.
        std::vector<double> bar;
        QObject::connect(&shown, &TrackImportController::progressChanged, [&] {
            if (shown.busy()) {
                bar.push_back(shown.progressFraction());
            }
        });
        const auto barWentWell = [&]() {
            for (std::size_t i = 1; i < bar.size(); ++i) {
                if (bar[i] < bar[i - 1]) {
                    std::cerr << "  the bar went back from " << bar[i - 1] << " to " << bar[i] << "\n";
                    return false;
                }
            }
            const auto ends = std::count_if(bar.begin(), bar.end(), [](double at) { return at >= 1.0; });
            return bar.size() > 3 && bar.back() == 1.0 && ends == 1;
        };
        const auto offerRows = [&](const QVariantList &files, const QString &playlist, bool create, int atIndex = -1) {
            const int before = shownResults.count();
            bar.clear();
            if (!shown.importFiles(rowsPioneer, rowsEngine, files, playlist, create, atIndex)) {
                return false;
            }
            assert(waitFor(&shown, &TrackImportController::busyChanged, [&] { return !shown.busy(); }));
            if (!shown.errorMessage().isEmpty()) {
                std::cerr << "  " << shown.errorMessage().toStdString() << "\n";
            }
            return shownResults.count() > before;
        };
        const auto saveRows = [&]() {
            QSignalSpy done(rowsSession, &LibraryEditSession::saveFinished);
            rowsSession->save();
            assert(waitFor(rowsSession, &LibraryEditSession::saveFinished, [&] { return !done.isEmpty(); }));
            return rowsSession->lastSummary();
        };
        const auto rowsOf = [&](const char *which) { return shown.stagedImport().value(QLatin1String(which)).toList(); };
        const auto idsOf = [](const QVariantList &rows) {
            QStringList ids;
            for (const QVariant &row : rows) {
                ids << row.toMap().value("changeId").toString();
            }
            return ids;
        };
        const auto nameOfRow = [](const QVariant &row) {
            return pathToUtf8(pathFromUtf8(row.toMap().value("filePath").toString().toStdString()).filename());
        };
        // The rows against the session's changes of the batch: one per
        // playlist entry (or per import, into no playlist), in the save's
        // order, each with what its change will write.
        const auto rowsMatchTheChanges = [&]() {
            const QVariantList rows = rowsOf("rows");
            std::map<std::string, std::shared_ptr<ImportTrackChange>> imports;
            std::vector<std::shared_ptr<PendingChange>> order;
            bool entries = false;
            int placeAt = -1;
            for (const auto &change : rowsSession->pendingChanges()) {
                if (const auto import = std::dynamic_pointer_cast<ImportTrackChange>(change)) {
                    imports[import->destinationFile()] = import;
                }
            }
            for (const auto &change : rowsSession->pendingChanges()) {
                if (const auto entry = std::dynamic_pointer_cast<AddToPlaylistChange>(change)) {
                    entries = true;
                    order.push_back(entry);
                } else if (const auto place = std::dynamic_pointer_cast<PlaceInPlaylistChange>(change)) {
                    placeAt = place->toIndex();
                }
            }
            if (!entries) {
                for (const auto &change : rowsSession->pendingChanges()) {
                    if (std::dynamic_pointer_cast<ImportTrackChange>(change)) {
                        order.push_back(change);
                    }
                }
            }
            if (static_cast<std::size_t>(rows.size()) != order.size()
                || shown.stagedImport().value("atIndex").toInt() != placeAt) {
                return false;
            }
            for (std::size_t i = 0; i < order.size(); ++i) {
                const QVariantMap row = rows[static_cast<qsizetype>(i)].toMap();
                std::shared_ptr<ImportTrackChange> import = std::dynamic_pointer_cast<ImportTrackChange>(order[i]);
                if (const auto entry = std::dynamic_pointer_cast<AddToPlaylistChange>(order[i])) {
                    const auto it = imports.find(entry->filePath());
                    if (it == imports.end()) {
                        // A track of the stick's.
                        if (!row.value("existing").toBool() || row.value("changeId").toString() != entry->id()
                            || row.value("filePath").toString().toStdString() != entry->filePath()) {
                            return false;
                        }
                        continue;
                    }
                    import = it->second;
                }
                const domain::ImportedTrack &track = import->track();
                if (row.value("existing").toBool() || row.value("changeId").toString() != import->id()
                    || row.value("filePath").toString().toStdString() != import->destinationFile()
                    || row.value("title").toString().toStdString() != track.title
                    || row.value("artist").toString().toStdString() != track.artist
                    || row.value("album").toString().toStdString() != track.album
                    || row.value("genre").toString().toStdString() != track.genre
                    || row.value("durationSeconds").toDouble() != track.durationSeconds
                    || row.value("bpm").toDouble() != track.bpm
                    || row.value("key").toString().toStdString() != track.key) {
                    return false;
                }
            }
            return true;
        };

        // 23. Into no playlist: the new track's row, and "All tracks"
        //     grows by it. Saved, the row is landed until the page reads
        //     the stick again.
        writeWav(in / "r base.wav", 44100, 61);
        assert(offerRows(QVariantList{pathToQString(in / "r base.wav")}, QString(), false));
        assert(rowsOf("rows").size() == 1 && rowsMatchTheChanges());
        assert(shown.stagedImport().value("playlist").toString().isEmpty());
        assert(shown.trackCountChange(QString()) == 1);
        const QVariant baseRow = rowsOf("rows")[0];
        assert(saveRows().value("error").toString().isEmpty());
        assert(rowsOf("rows").isEmpty() && shown.trackCountChange(QString()) == 0);
        assert(rowsOf("landed") == QVariantList{baseRow} && "the saved row is landed, as it was");
        const fs::path baseOnStick = pathFromUtf8(baseRow.toMap().value("filePath").toString().toStdString());
        assert(fs::exists(baseOnStick) && "the row said where the save puts the file");
        std::cout << "case 23 (a track into no playlist: its row is its change, and landed once saved) OK\n";

        // 24. Into a new playlist: a row per entry in the save's order,
        //     with the tags and what the analysis found, the cover of the
        //     one that has one.
        {
            QImage drawn(120, 120, QImage::Format_RGB32);
            drawn.fill(QColor(30, 160, 200));
            QByteArray png;
            QBuffer buffer(&png);
            buffer.open(QIODevice::WriteOnly);
            assert(drawn.save(&buffer, "PNG"));
            writeWavWithCover(in / "r one.wav", 44100, 62, png.toStdString());
        }
        writeBeatWav(in / "r two.wav", 8, 124.0);
        appendId3Frame(in / "r two.wav", "TCON", std::string(1, '\0') + "Techno");
        writeChordWav(in / "r three.wav", 6);
        shown.setAnalyserForTesting(nullptr);
        assert(offerRows(QVariantList{pathToQString(in / "r one.wav"), pathToQString(in / "r two.wav"),
                                      pathToQString(in / "r three.wav")},
                         QStringLiteral("Rows"), true));
        assert(rowsMatchTheChanges());
        assert(barWentWell() && "one bar from the drop to the staging, never back, at the end once");
        QVariantList rows = rowsOf("rows");
        {
            // The genre in the file's tag is on the pending row.
            int withGenre = 0;
            for (const QVariant &candidate : rows) {
                withGenre += candidate.toMap().value("genre").toString() == QStringLiteral("Techno") ? 1 : 0;
            }
            assert(withGenre == 1 && "the tagged file's pending row shows its genre");
        }
        assert(rows.size() == 3 && shown.stagedImport().value("isNew").toBool());
        assert(shown.stagedImport().value("playlist").toString() == QLatin1String("Rows"));
        assert(nameOfRow(rows[0]) == "r one.wav" && nameOfRow(rows[1]) == "r two.wav" && nameOfRow(rows[2]) == "r three.wav");
        assert(rows[1].toMap().value("bpm").toDouble() > 100.0 && "the analysis's tempo, the file has no tag");
        std::cerr << "  r two: " << rows[1].toMap().value("bpm").toDouble() << " BPM; r three: key "
                  << rows[2].toMap().value("key").toString().toStdString() << std::endl;
        {
            // The cover as a file of the app's cache folder, for the list
            // to draw as it draws the stick's (case 28).
            const QString cover = rows[0].toMap().value("artworkPath").toString();
            const QImage picture(cover);
            assert(picture.width() == 80 && picture.height() == 80 && "the small square the libraries keep");
            assert(rows[1].toMap().value("artworkPath").toString().isEmpty());
        }
        assert(shown.trackCountChange(QStringLiteral("Rows")) == 3 && shown.trackCountChange(QString()) == 3);
        assert(rowsOf("landed").isEmpty() && "a new batch: what landed before is the scan's");
        const QVariantList newRows = rows;
        const QVariantMap saved = saveRows();
        assert(saved.value("error").toString().isEmpty());
        assert(rowsOf("rows").isEmpty() && rowsOf("landed") == newRows);
        {
            const std::vector<std::string> expected{"r one.wav", "r two.wav", "r three.wav"};
            assert(playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(rowsStick.pioneer)), "Rows") == expected);
            // The tempo the row showed is the one the libraries have.
            for (const auto &track : infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(rowsStick.pioneer)).readAll()) {
                if (pathToUtf8(pathFromUtf8(track.filePath).filename()) == "r two.wav") {
                    assert(std::abs(track.bpm - newRows[1].toMap().value("bpm").toDouble()) < 0.01);
                }
            }
        }
        // Analyse again on one bar as well, and its refusals are its own.
        bar.clear();
        assert(shown.analyseAgain(rowsPioneer, rowsEngine, QStringLiteral("Rows")));
        assert(!shown.analyseAgain(rowsPioneer, rowsEngine, QStringLiteral("Rows")));
        assert(shown.errorSource() == QLatin1String("reanalysis") && !shown.errorMessage().isEmpty());
        assert(!shown.importFiles(rowsPioneer, rowsEngine, QVariantList{pathToQString(in / "r one.wav")}, QString(), false));
        assert(shown.errorSource() == QLatin1String("import"));
        assert(waitFor(&shown, &TrackImportController::busyChanged, [&] { return !shown.busy(); }));
        assert(barWentWell() && "Analyse again: one bar too");
        assert(shown.reanalysisCount(QStringLiteral("Rows")) > 0);
        shown.dropReanalysis(QStringLiteral("Rows"));
        assert(rowsSession->pendingCount() == 0);
        std::cout << "case 24 (a batch's rows: its entries in order, tags, analysis and cover; saved as shown; one bar) OK\n";

        // 25. Into that playlist at its second place, with a track of the
        //     stick's: a row each, the run's place. "Don't import" for one
        //     takes it and its entry, the run moves without it; for the
        //     stick's track, its entry. More files joined later do not
        //     bring them back.
        writeWav(in / "r four.wav", 44100, 63);
        writeWav(in / "r five.wav", 44100, 64);
        writeWav(in / "r six.wav", 44100, 65);
        assert(offerRows(QVariantList{pathToQString(in / "r four.wav"), pathToQString(in / "r five.wav"),
                                      pathToQString(baseOnStick), pathToQString(in / "r six.wav")},
                         QStringLiteral("Rows"), false, 1));
        assert(rowsMatchTheChanges());
        rows = rowsOf("rows");
        assert(rows.size() == 4 && shown.stagedImport().value("atIndex").toInt() == 1);
        assert(rows[2].toMap().value("existing").toBool() && nameOfRow(rows[2]) == "r base.wav");
        assert(shown.trackCountChange(QStringLiteral("Rows")) == 4 && shown.trackCountChange(QString()) == 3);
        const QString fiveId = rows[1].toMap().value("changeId").toString();
        const std::string fiveFile = rows[1].toMap().value("filePath").toString().toStdString();
        const QString baseEntryId = rows[2].toMap().value("changeId").toString();
        assert(!shown.dropStagedTrack(QStringLiteral("addcue:import-track:/no/such.wav")));
        assert(shown.dropStagedTrack(fiveId));
        assert(!rowsSession->hasChange(fiveId) && "its import goes");
        assert(!rowsSession->hasChange(AddToPlaylistChange::idFor("Rows", fiveFile))
               && !rowsSession->hasChange(QStringLiteral("addcue:import:") + AddToPlaylistChange::idFor("Rows", fiveFile).mid(7))
               && "and its entry");
        for (const auto &change : rowsSession->pendingChanges()) {
            if (const auto entry = std::dynamic_pointer_cast<AddToPlaylistChange>(change)) {
                assert(entry->filePath() != fiveFile && "no entry of it is left");
            }
            if (const auto place = std::dynamic_pointer_cast<PlaceInPlaylistChange>(change)) {
                assert(place->files().size() == 3 && std::find(place->files().begin(), place->files().end(), fiveFile)
                                                         == place->files().end());
            }
        }
        assert(rowsMatchTheChanges() && rowsOf("rows").size() == 3);
        assert(shown.trackCountChange(QStringLiteral("Rows")) == 3 && shown.stagedCount() == 2);
        assert(shown.dropStagedTrack(baseEntryId));
        assert(!rowsSession->hasChange(baseEntryId) && rowsMatchTheChanges() && rowsOf("rows").size() == 2);
        assert(shown.trackCountChange(QStringLiteral("Rows")) == 2);
        writeWav(in / "r seven.wav", 44100, 66);
        assert(offerRows(QVariantList{pathToQString(in / "r seven.wav")}, QStringLiteral("Rows"), false));
        assert(rowsMatchTheChanges());
        rows = rowsOf("rows");
        assert(rows.size() == 3 && nameOfRow(rows[0]) == "r four.wav" && nameOfRow(rows[1]) == "r six.wav"
               && nameOfRow(rows[2]) == "r seven.wav" && "what was taken back stays out of the joined batch");
        assert(shown.stagedImport().value("atIndex").toInt() == 1);
        std::cout << "case 25 (one row taken back: its unit goes, the run moves without it, and it stays out) OK\n";

        // 26. A save that fails goes back whole: the rows are staged again
        //     as they were. Saved, the playlist is in the order shown.
        const QVariantList beforeFailing = rowsOf("rows");
        const fs::path blocked = pathFromUtf8(beforeFailing[0].toMap().value("filePath").toString().toStdString());
        fs::create_directories(blocked);  // in the way of the copy
        const QVariantMap failed = saveRows();
        assert(!failed.value("error").toString().isEmpty());
        assert(rowsOf("rows") == beforeFailing && rowsOf("landed").isEmpty() && rowsMatchTheChanges());
        assert(shown.trackCountChange(QStringLiteral("Rows")) == 3);
        fs::remove(blocked);
        assert(saveRows().value("error").toString().isEmpty());
        assert(rowsOf("rows").isEmpty() && rowsOf("landed") == beforeFailing);
        {
            const std::vector<std::string> expected{"r one.wav", "r four.wav", "r six.wav", "r seven.wav", "r two.wav",
                                                    "r three.wav"};
            assert(playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(rowsStick.pioneer)), "Rows") == expected);
            assert(playlistOf(infrastructure::engine::LibdjinteropEngineReader(rowsStick.engineUtf8()), "Rows") == expected);
        }
        std::cout << "case 26 (a failed save: the rows staged again; saved, the playlist as the rows put it) OK\n";

        // 27. A discard takes the rows away, landed ones too. In a new
        //     playlist the first track taken back hands the playlist on to
        //     the next; the last takes the batch back whole, the playlist
        //     too.
        writeWav(in / "r eight.wav", 44100, 67);
        assert(offerRows(QVariantList{pathToQString(in / "r eight.wav")}, QStringLiteral("Rows"), false));
        assert(rowsOf("rows").size() == 1 && rowsOf("landed").isEmpty());
        rowsSession->discard();
        assert(rowsOf("rows").isEmpty() && rowsOf("landed").isEmpty() && shown.trackCountChange(QStringLiteral("Rows")) == 0);
        writeWav(in / "r nine.wav", 44100, 68);
        writeWav(in / "r ten.wav", 44100, 69);
        assert(offerRows(QVariantList{pathToQString(in / "r nine.wav"), pathToQString(in / "r ten.wav")},
                         QStringLiteral("Rows Two"), true));
        rows = rowsOf("rows");
        assert(rows.size() == 2 && rowsMatchTheChanges());
        const auto made = [&]() -> std::shared_ptr<CreatePlaylistChange> {
            for (const auto &change : rowsSession->pendingChanges()) {
                if (auto create = std::dynamic_pointer_cast<CreatePlaylistChange>(change)) {
                    return create;
                }
            }
            return nullptr;
        };
        const QString tenKey =
            ImportTrackChange::unitKeyFor("/" + pathToGenericUtf8(fs::relative(
                                                    pathFromUtf8(rows[1].toMap().value("filePath").toString().toStdString()),
                                                    rowsStick.root)));
        assert(made() && !made()->unitKeys().contains(tenKey));
        assert(shown.dropStagedTrack(rows[0].toMap().value("changeId").toString()));
        assert(made() && made()->unitKeys().contains(tenKey) && "the playlist goes with the next import now");
        assert(rowsSession->pendingCount() == 3 && rowsMatchTheChanges());
        assert(shown.dropStagedTrack(rows[1].toMap().value("changeId").toString()));
        assert(rowsSession->pendingCount() == 0 && !made() && "the last row takes the batch back, the playlist too");
        assert(rowsOf("rows").isEmpty() && shown.stagedPlaylist().isEmpty());
        std::cout << "case 27 (a discard takes the rows; the first and the last of a new playlist's batch taken back) OK\n";

        // 27a. Several at once (#564): one step, and what stays is as after
        //      taking them one by one.
        {
            const std::vector<std::string> names{"s one.wav", "s two.wav", "s three.wav", "s four.wav"};
            QVariantList files;
            for (std::size_t i = 0; i < names.size(); ++i) {
                writeWav(in / names[i], 44100, static_cast<std::int16_t>(200 + i));
                files << pathToQString(in / names[i]);
            }
            files.insert(1, pathToQString(baseOnStick));
            assert(offerRows(files, QStringLiteral("Rows Three"), true));
            rows = rowsOf("rows");
            assert(rows.size() == 5 && nameOfRow(rows[1]) == "r base.wav" && rowsMatchTheChanges());
            const auto keyOf = [&](const QVariant &row) {
                return ImportTrackChange::unitKeyFor(
                    "/" + pathToGenericUtf8(fs::relative(
                              pathFromUtf8(row.toMap().value("filePath").toString().toStdString()), rowsStick.root)));
            };
            const QString threeKey = keyOf(rows[3]);
            const QStringList ids = idsOf(rows);
            QSignalSpy told(rowsSession, &LibraryEditSession::pendingChanged);
            QSignalSpy refreshed(&shown, &TrackImportController::stagedImportChanged);
            assert(!dropSeveral(shown, {QStringLiteral("addcue:import-track:/no/such.wav")}));
            assert(dropSeveral(shown, {ids[0], ids[1], ids[2], QStringLiteral("addcue:import-track:/no/such.wav")}));
            assert(told.count() == 1 && refreshed.count() == 1 && "in one step");
            assert(rowsMatchTheChanges());
            rows = rowsOf("rows");
            assert(rows.size() == 2 && nameOfRow(rows[0]) == "s three.wav" && nameOfRow(rows[1]) == "s four.wav");
            assert(made() && made()->unitKeys().contains(threeKey) && "the playlist goes with the next import now");
            // More that joins does not bring them back.
            writeWav(in / "s five.wav", 44100, 210);
            assert(offerRows(QVariantList{pathToQString(in / "s five.wav")}, QStringLiteral("Rows Three"), false));
            rows = rowsOf("rows");
            assert(rows.size() == 3 && nameOfRow(rows[0]) == "s three.wav" && nameOfRow(rows[2]) == "s five.wav");
            // All that is left: the batch whole, the playlist too.
            told.clear();
            assert(dropSeveral(shown, idsOf(rows)));
            assert(rowsSession->pendingCount() == 0 && told.count() == 1 && rowsOf("rows").isEmpty()
                   && shown.stagedPlaylist().isEmpty());
            // At a place of its own, the run moves without them.
            files.clear();
            for (int i = 0; i < 4; ++i) {
                const fs::path file = in / ("placed " + std::to_string(i) + ".wav");
                writeWav(file, 44100, static_cast<std::int16_t>(230 + i));
                files << pathToQString(file);
            }
            assert(offerRows(files, QStringLiteral("Rows"), false, 1));
            const QStringList placed = idsOf(rowsOf("rows"));
            assert(placed.size() == 4 && dropSeveral(shown, {placed[0], placed[2]}));
            bool moves = false;
            for (const auto &change : rowsSession->pendingChanges()) {
                if (const auto place = std::dynamic_pointer_cast<PlaceInPlaylistChange>(change)) {
                    moves = place->files().size() == 2;
                }
            }
            assert(moves && rowsMatchTheChanges() && rowsOf("rows").size() == 2);
            shown.dropStaged();
            assert(rowsSession->pendingCount() == 0);
        }
        std::cout << "case 27a (several rows taken back at once: one step, the rest as one by one) OK\n";

        // 27b. And many of them do not hold up the window: once each, as
        //      the import before is what takes long. Three times the tracks
        //      take about three times as long, nine times where each looks
        //      at all the others. Under a second nobody waits.
        {
            shown.setAnalyserForTesting(
                [](const std::string &, const application::CancellationToken &, std::string *) {
                    return std::shared_ptr<const ImportAnalysis>();
                });
            const auto dropAllButOne = [&](int count) {
                QVariantList files;
                for (int i = 0; i < count; ++i) {
                    const fs::path file = in / "many" / ("many " + std::to_string(i) + ".wav");
                    writeWav(file, 11025, static_cast<std::int16_t>(count + i));
                    files << pathToQString(file);
                }
                if (!offerRows(files, QStringLiteral("Rows"), false) || shown.stagedCount() != count) {
                    std::cerr << "case 27b: " << shown.stagedCount() << " of " << count << " staged\n";
                    assert(false);
                }
                const QStringList ids = idsOf(rowsOf("rows"));
                QSignalSpy told(rowsSession, &LibraryEditSession::pendingChanged);
                const auto start = std::chrono::steady_clock::now();
                const bool dropped = dropSeveral(shown, ids.mid(1));
                const double took =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                assert(dropped && told.count() == 1);
                assert(shown.stagedCount() == 1 && rowsOf("rows").size() == 1);
                shown.dropStaged();
                assert(rowsSession->pendingCount() == 0);
                fs::remove_all(in / "many");
                return took;
            };
            const double few = dropAllButOne(500);
            const double many = dropAllButOne(1500);
            std::cout << "case 27b: 500 rows taken back in " << few << " ms, 1500 in " << many << " ms\n";
            if (many > 10000 || (many > 1000 && many > 6 * few)) {
                std::cerr << "case 27b: taking rows back grows faster than their number\n";
                assert(false);
            }
            shown.setAnalyserForTesting(nullptr);
        }
        std::cout << "case 27b (many rows taken back at once) OK\n";
    }

    // 28 and 29, on a stick of their own: the covers of a batch's rows are
    // small files of the app's cache folder, there while a row shows them
    // and no longer; and the one bar of an import is busy until the run
    // is planned, then moves while the covers are read after the check.
    if (runs(1)) {
        const testing::EngineChangeStick coverStick =
            testing::makeEngineChangeStick(fixture, "track_import_controller_covers");
        testing::levelImportCounter(coverStick);
        const QString coverPioneer = coverStick.pioneerPath();
        const QString coverEngine = coverStick.enginePath();
        LibraryEditSession *coverSession = registry->sessionFor(registry->libraryIdForPath(coverPioneer));
        assert(coverSession && coverSession != session);
        const fs::path in = computer / "covers";
        QByteArray png;
        {
            QImage drawn(120, 120, QImage::Format_RGB32);
            drawn.fill(QColor(200, 60, 30));
            QBuffer buffer(&png);
            buffer.open(QIODevice::WriteOnly);
            assert(drawn.save(&buffer, "PNG"));
        }
        QVariantList files;
        for (int i = 0; i < 4; ++i) {
            const fs::path file = in / ("cover " + std::to_string(i) + ".wav");
            writeWavWithCover(file, 44100, static_cast<std::int16_t>(80 + i), png.toStdString());
            files << pathToQString(file);
        }
        TrackImportController covered;
        covered.setExperimentalEnabled(true);
        // No analysis: nothing here is about it, and a stand-in is quick.
        covered.setAnalyserForTesting(
            [](const std::string &, const application::CancellationToken &, std::string *) {
                return std::shared_ptr<const ImportAnalysis>();
            });
        struct Move
        {
            QString step;
            int done;
            int total;
            double fraction;
            bool planned;
        };
        std::vector<Move> moves;
        QObject::connect(&covered, &TrackImportController::progressChanged, [&] {
            if (covered.busy()) {
                moves.push_back({covered.progressStep(), covered.progressDone(), covered.progressTotal(),
                                 covered.progressFraction(), covered.progressPlanned()});
            }
        });
        QSignalSpy coveredResults(&covered, &TrackImportController::resultReady);
        assert(covered.importFiles(coverPioneer, coverEngine, files, QString(), false));
        assert(waitFor(&covered, &TrackImportController::busyChanged, [&] { return !covered.busy(); }));
        assert(coveredResults.count() == 1 && covered.stagedCount() == 4);

        // 28. The covers: a file each (one picture, so one file), in the
        //     cache folder; the rows name them. Saved, kept while the rows
        //     wait for the read; released, gone.
        const QVariantList rows = covered.stagedImport().value("rows").toList();
        assert(rows.size() == 4);
        // The test's SEABASS_HOME is the app's home: its cache folder.
        const QString cacheFolder = pathToQString(infrastructure::paths::localRoot() / "cache");
        const QString cover = rows[0].toMap().value("artworkPath").toString();
        assert(cover.startsWith(cacheFolder + QLatin1String("/import-covers/")) && cover.endsWith(QLatin1String(".jpg")));
        assert(QFile::exists(cover) && QImage(cover).width() == 80);
        for (const QVariant &row : rows) {
            assert(row.toMap().value("artworkPath").toString() == cover && "the same picture is one file");
        }
        const int revision = covered.stagedImport().value("revision").toInt();
        {
            QSignalSpy done(coverSession, &LibraryEditSession::saveFinished);
            coverSession->save();
            assert(waitFor(coverSession, &LibraryEditSession::saveFinished, [&] { return !done.isEmpty(); }));
            assert(coverSession->lastSummary().value("error").toString().isEmpty());
        }
        assert(covered.stagedImport().value("landed").toList().size() == 4);
        assert(covered.stagedImport().value("revision").toInt() != revision && "another revision for another list");
        assert(QFile::exists(cover) && "the rows that wait for the read still show it");
        covered.releaseLanded();
        assert(covered.stagedImport().value("landed").toList().isEmpty());
        assert(!QFile::exists(cover) && "read again: the stick has the covers, the copy goes");
        std::cout << "case 28 (a batch's covers are files of the cache folder, kept while rows show them) OK\n";

        // 29. The bar: busy (no plan, no share) while the stick is read and
        //     the folders walked, then planned to the end; the covers read
        //     after the check move it, a cover a step.
        assert(!moves.empty() && !moves.front().planned && moves.front().fraction == 0.0);
        const auto firstPlanned = std::find_if(moves.begin(), moves.end(), [](const Move &m) { return m.planned; });
        assert(firstPlanned != moves.end() && firstPlanned != moves.begin());
        assert(std::all_of(moves.begin(), firstPlanned, [](const Move &m) { return m.fraction == 0.0; })
               && "no share before the plan");
        assert(std::all_of(firstPlanned, moves.end(), [](const Move &m) { return m.planned; }) && "planned stays");
        std::vector<double> covering;
        for (const Move &m : moves) {
            if (m.step == QLatin1String("check") && m.total == 4) {
                covering.push_back(m.fraction);
            }
        }
        for (const double at : covering) {
            std::cerr << "  reading covers: " << at << "\n";
        }
        assert(covering.size() >= 4 && "a move a cover");
        for (std::size_t i = 1; i < covering.size(); ++i) {
            assert(covering[i] > covering[i - 1] && "each cover read moves the bar");
        }
        assert(covering.back() < 1.0 && moves.back().fraction == 1.0);
        std::cout << "case 29 (one bar: busy until planned, moved by the covers read after the check) OK\n";

        // 29b. Cancel on a background copy, against the real session. The
        //      save loop checks a cancel between units and commits the
        //      units that finished (a cancel is not a failure: nothing is
        //      rolled back). So each track is either on the stick and no
        //      longer pending, or not on the stick and still pending; the
        //      summary says cancelled, of the background copy.
        {
            assert(session->pendingCount() == 0);
            const fs::path halted = computer / "Halted";
            writeWav(halted / "h one.wav", 44100, 51);
            writeWav(halted / "h two.wav", 44100, 52);
            writeWav(halted / "h three.wav", 44100, 53);
            assert(offer(QVariantList{pathToQString(halted)}, QStringLiteral("Halted"), true));
            assert(controller.stagedCount() == 3 && controller.savesInBackground());
            std::atomic<bool> entered{false};
            std::atomic<bool> releaseSave{false};
            std::atomic<bool> heldOnce{false};
            formatWriteSessionObserverForTesting() = [&](const std::string &, int) {
                if (heldOnce.exchange(true)) {
                    return;
                }
                entered.store(true);
                holdUntil("case 29b's copy", [&] { return releaseSave.load(); });
            };
            finished.clear();
            session->saveInBackground();
            assert(controller.copying());
            assert(waitUntil([&] { return entered.load(); }) && "the save opened a format session");
            controller.cancelCopy();
            releaseSave.store(true);
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            formatWriteSessionObserverForTesting() = {};
            const QVariantMap summary = session->lastSummary();
            std::cerr << "  cancelled copy: written " << summary.value("written").toInt() << " of "
                      << summary.value("total").toInt() << ", error '" << summary.value("error").toString().toStdString()
                      << "'" << std::endl;
            assert(summary.value("cancelled").toBool() && "the summary says the copy was cancelled");
            assert(summary.value("passive").toBool());
            assert(!controller.copying());
            int stillPending = 0;
            for (const auto &change : session->pendingChanges()) {
                if (std::dynamic_pointer_cast<ImportTrackChange>(change)) {
                    ++stillPending;
                }
            }
            int onStick = 0;
            std::vector<std::string> landed;
            for (const char *name : {"h one.wav", "h two.wav", "h three.wav"}) {
                if (fs::exists(stick.root / "Contents" / "UnknownArtist" / "Halted" / name)) {
                    ++onStick;
                    landed.emplace_back(name);
                }
            }
            std::cerr << "  on the stick " << onStick << ", still pending " << stillPending << std::endl;
            assert(onStick + stillPending == 3 && "each track landed or still waits, none half");
            assert(onStick < 3 && "the cancel stopped the copy before the last track");
            // What landed has its rows and its places in the playlist, in
            // all three libraries; what waits waits with its place in it.
            const auto inRekordbox =
                playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)), "Halted");
            const auto inOneLibrary =
                playlistOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)), "Halted");
            const auto inEngine = playlistOf(infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()), "Halted");
            std::cerr << "  in the playlist: rekordbox " << inRekordbox.size() << ", OneLibrary " << inOneLibrary.size()
                      << ", Engine " << inEngine.size() << "; pending:";
            for (const auto &change : session->pendingChanges()) {
                std::cerr << " " << change->id().toStdString();
            }
            std::cerr << std::endl;
            assert(inRekordbox == landed && inOneLibrary == landed && inEngine == landed
                   && "the tracks that landed are in the playlist, in order, in all three libraries");
            for (const auto &change : session->pendingChanges()) {
                if (const auto import = std::dynamic_pointer_cast<ImportTrackChange>(change)) {
                    const std::string file = pathToUtf8(pathFromUtf8(import->destinationFile()).filename());
                    // Staged by the import, its playlist entry is wrapped
                    // with its cues: known by its id (the playlist, \x1f,
                    // the file on the stick).
                    bool placed = false;
                    for (const auto &other : session->pendingChanges()) {
                        // The id carries the file on the stick in native
                        // separators, backslashes on Windows: fold them before
                        // comparing the tail.
                        std::string id = other->id().toStdString();
                        std::replace(id.begin(), id.end(), '\\', '/');
                        const std::string tail = "/" + file;
                        placed = placed
                                 || (id.find("add-to-playlist:Halted\x1f") != std::string::npos && id.size() > tail.size()
                                     && id.compare(id.size() - tail.size(), tail.size(), tail) == 0);
                    }
                    std::cerr << "  waits: " << file << (placed ? " with" : " without") << " its place" << std::endl;
                    assert(placed && "a track that waits keeps its place in the playlist with it");
                }
            }
            session->discard();
            assert(session->pendingCount() == 0);
            std::cout << "case 29b (cancel on a background copy: the tracks that landed stay, the rest wait, none "
                         "half copied; the summary says cancelled) OK\n";
        }

        // 29c. The queue: a folder offered while a background copy writes
        //      waits for it, in order, instead of being refused. The
        //      person may take one out of the queue before its turn. The
        //      head is prepared once the copy has landed whole and nothing
        //      else waits; staged, it waits for Save as any import does.
        //      A cancelled copy stops the queue, says what is left, and
        //      starts it again only when asked and the stick is free.
        {
            assert(session->pendingCount() == 0 && controller.queue().isEmpty());
            const auto hold = [&](std::atomic<bool> &entered, std::atomic<bool> &release, std::atomic<bool> &once) {
                formatWriteSessionObserverForTesting() = [&](const std::string &, int) {
                    if (once.exchange(true)) {
                        return;
                    }
                    entered.store(true);
                    holdUntil("case 29c's copy", [&] { return release.load(); });
                };
            };
            const auto waitEntered = [&](std::atomic<bool> &entered) {
                return waitUntil([&] { return entered.load(); });
            };
            const auto folder = [&](const char *name, std::int16_t mark) {
                const fs::path at = computer / name;
                writeWav(at / (std::string(name) + " a.wav"), 44100, mark);
                writeWav(at / (std::string(name) + " b.wav"), 44100, static_cast<std::int16_t>(mark + 1));
                return pathToQString(at);
            };
            const auto names = [&]() {
                QStringList out;
                for (const QVariant &entry : controller.queue()) {
                    out << entry.toMap().value("name").toString();
                }
                return out.join(QLatin1String(", "));
            };
            const QString q1 = folder("Queue one", 61);
            const QString q2 = folder("Queue two", 63);
            const QString q3 = folder("Queue three", 65);
            assert(offer(QVariantList{q1}, QStringLiteral("Queued"), true));
            assert(controller.stagedCount() == 2 && controller.savesInBackground());
            std::atomic<bool> entered{false};
            std::atomic<bool> release{false};
            std::atomic<bool> once{false};
            hold(entered, release, once);
            finished.clear();
            session->saveInBackground();
            assert(controller.copying() && waitEntered(entered));
            // Offered while it copies: taken, not refused, and nothing is
            // read yet.
            assert(controller.importFiles(pioneer, engine, QVariantList{q2}, QStringLiteral("Queued"), false));
            assert(controller.importFiles(pioneer, engine, QVariantList{q3}, QStringLiteral("Queued"), false));
            std::cerr << "  queued: " << names().toStdString() << " (error '"
                      << controller.errorMessage().toStdString() << "')" << std::endl;
            assert(controller.errorMessage().isEmpty() && "a folder offered during a copy is queued, not refused");
            assert(!controller.busy() && "the queue waits for the copy: one writer, nothing read meanwhile");
            assert(names() == QLatin1String("Queue two, Queue three"));
            // Taken out before its turn.
            assert(controller.dropQueued(controller.queue().at(1).toMap().value("id").toInt()));
            assert(names() == QLatin1String("Queue two"));
            release.store(true);
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            formatWriteSessionObserverForTesting() = {};
            assert(session->lastSummary().value("error").toString().isEmpty());
            // The copy landed: the head is prepared and staged, the queue
            // is empty.
            const int before = results.count();
            assert(waitFor(&controller, &TrackImportController::resultReady, [&] { return results.count() > before; }));
            assert(!controller.busy() && controller.queue().isEmpty() && !controller.queuePaused());
            std::cerr << "  head staged: " << controller.stagedCount() << " tracks, error '"
                      << controller.errorMessage().toStdString() << "'" << std::endl;
            assert(controller.stagedCount() == 2 && "the queued folder was imported after the copy");
            for (const char *name : {"Queue one a.wav", "Queue one b.wav"}) {
                assert(fs::exists(stick.root / "Contents" / "UnknownArtist" / "Queue one" / name));
            }

            // A cancel stops the queue: what waits stays, said by name.
            const QString q4 = folder("Queue four", 67);
            const QString q5 = folder("Queue five", 69);
            std::atomic<bool> entered2{false};
            std::atomic<bool> release2{false};
            std::atomic<bool> once2{false};
            hold(entered2, release2, once2);
            finished.clear();
            session->saveInBackground();
            assert(controller.copying() && waitEntered(entered2));
            assert(controller.importFiles(pioneer, engine, QVariantList{q4}, QStringLiteral("Queued"), false));
            assert(controller.importFiles(pioneer, engine, QVariantList{q5}, QStringLiteral("Queued"), false));
            controller.cancelCopy();
            release2.store(true);
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            formatWriteSessionObserverForTesting() = {};
            QCoreApplication::processEvents();
            std::cerr << "  stopped: paused " << controller.queuePaused() << ", busy " << controller.busy()
                      << ", said '" << controller.errorMessage().toStdString() << "'" << std::endl;
            assert(session->lastSummary().value("cancelled").toBool());
            assert(controller.queuePaused() && !controller.busy() && "a cancelled copy stops the queue");
            assert(names() == QLatin1String("Queue four, Queue five"));
            assert(controller.errorMessage().contains(QLatin1String("Still waiting: Queue four, Queue five."))
                   && "what was left is said by name");
            // Started again by hand, it still waits while the cancelled
            // copy's tracks wait for Save; taken back, the head goes.
            controller.resumeQueue();
            QCoreApplication::processEvents();
            assert(!controller.queuePaused());
            assert(!controller.busy() && "nothing is read while another batch waits for Save");
            assert(controller.dropQueued(controller.queue().at(1).toMap().value("id").toInt()));
            const int before2 = results.count();
            session->discard();
            assert(waitFor(&controller, &TrackImportController::resultReady, [&] { return results.count() > before2; }));
            assert(controller.queue().isEmpty() && controller.stagedCount() == 2);
            session->discard();
            assert(session->pendingCount() == 0 && controller.queue().isEmpty());
            std::cout << "case 29c (the queue: offered during a copy waits in order, may be dropped, runs after "
                         "the copy; a cancel stops it and says what is left) OK\n";
        }

        const auto queueNames = [&]() {
            QStringList out;
            for (const QVariant &entry : controller.queue()) {
                out << entry.toMap().value("name").toString();
            }
            return out.join(QLatin1String(", "));
        };
        // Time for the queue to move on, if it would.
        const auto settle = [&]() {
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
            while (std::chrono::steady_clock::now() < until) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            }
        };

        // 29d. An offer that leaves something to answer holds the queue:
        //      possible duplicates, files left out, nothing staged. The
        //      next offer's result would take its place, and its choice
        //      with it. Closed, the queue goes on.
        {
            assert(session->pendingCount() == 0 && controller.queue().isEmpty());
            // On the stick since 29c by name and length, not by content:
            // possible duplicates.
            const fs::path again = computer / "Again";
            writeWav(again / "Queue one a.wav", 44100, 81);
            writeWav(again / "Queue one b.wav", 44100, 82);
            const fs::path later = computer / "Later";
            writeWav(later / "Later a.wav", 44100, 83);
            writeWav(later / "Later b.wav", 44100, 84);
            const int before = results.count();
            assert(controller.importFiles(pioneer, engine, QVariantList{pathToQString(again)}, QStringLiteral("Again"),
                                          true));
            assert(controller.busy());
            assert(controller.importFiles(pioneer, engine, QVariantList{pathToQString(later)}, QStringLiteral("Later"),
                                          true));
            assert(queueNames() == QLatin1String("Later") && controller.errorMessage().isEmpty());
            assert(EditSessionRegistry::instance()->queuedImports() == 1 && "the quit guard counts it");
            assert(waitFor(&controller, &TrackImportController::resultReady, [&] { return results.count() > before; }));
            settle();
            std::cerr << "  all duplicates: staged " << controller.lastResult().value("staged").toInt()
                      << ", possible duplicates " << controller.lastResult().value("possibleDuplicates").toInt()
                      << ", busy " << controller.busy() << ", queue '" << queueNames().toStdString() << "', error '"
                      << controller.errorMessage().toStdString() << "'" << std::endl;
            assert(controller.lastResult().value("possibleDuplicates").toInt() == 2 && controller.stagedCount() == 0);
            assert(!controller.busy() && queueNames() == QLatin1String("Later") && controller.queueWaitsForResult()
                   && "the offer with duplicates is still open: the next one waits");
            // Its choice still stands.
            assert(controller.importPossibleDuplicates());
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
            assert(controller.errorMessage().isEmpty() && controller.stagedCount() == 2);
            settle();
            assert(queueNames() == QLatin1String("Later") && "it waits while that batch waits for Save");
            const int before2 = results.count();
            session->discard();
            assert(waitFor(&controller, &TrackImportController::resultReady, [&] { return results.count() > before2; }));
            assert(controller.queue().isEmpty() && controller.stagedCount() == 2);
            assert(EditSessionRegistry::instance()->queuedImports() == 0);
            session->discard();

            // A file left out, nothing staged: held until the result is
            // closed, however it was closed.
            const fs::path last = computer / "Last";
            writeWav(last / "Last a.wav", 44100, 85);
            writeWav(last / "Last b.wav", 44100, 86);
            const int before3 = results.count();
            assert(controller.importFiles(pioneer, engine, QVariantList{pathToQString(computer / "notes.txt")},
                                          QStringLiteral("Last"), true));
            assert(controller.importFiles(pioneer, engine, QVariantList{pathToQString(last)}, QStringLiteral("Last"),
                                          true));
            assert(waitFor(&controller, &TrackImportController::resultReady, [&] { return results.count() > before3; }));
            settle();
            assert(controller.lastResult().value("notImported").toList().size() == 1 && controller.stagedCount() == 0);
            assert(!controller.busy() && queueNames() == QLatin1String("Last") && controller.queueWaitsForResult()
                   && "the files left out are still said: the next one waits");
            const int before4 = results.count();
            controller.resultClosed();
            assert(!controller.queueWaitsForResult());
            assert(waitFor(&controller, &TrackImportController::resultReady, [&] { return results.count() > before4; }));
            assert(controller.queue().isEmpty() && controller.stagedCount() == 2);
            session->discard();
            assert(session->pendingCount() == 0);
            std::cout << "case 29d (an offer with possible duplicates or files left out holds the queue until its "
                         "result is closed; its choice still stands) OK\n";
        }

        // 29e. A save that starts while the queue's head reads the stick:
        //      the head goes back to the front, and nothing is said. Being
        //      told to offer the files again would have them offered twice.
        {
            assert(session->pendingCount() == 0 && controller.queue().isEmpty());
            const fs::path first = computer / "Met first";
            writeWav(first / "Met first a.wav", 44100, 91);
            writeWav(first / "Met first b.wav", 44100, 92);
            const fs::path met = computer / "Met reading";
            writeWav(met / "Met reading a.wav", 44100, 93);
            writeWav(met / "Met reading b.wav", 44100, 94);
            assert(offer(QVariantList{pathToQString(first)}, QStringLiteral("Met"), true));
            assert(controller.stagedCount() == 2 && controller.savesInBackground());
            std::atomic<bool> copying{false};
            std::atomic<bool> copyGoesOn{false};
            std::atomic<bool> heldOnce{false};
            formatWriteSessionObserverForTesting() = [&](const std::string &, int) {
                if (heldOnce.exchange(true)) {
                    return;
                }
                copying.store(true);
                holdUntil("case 29e's copy", [&] { return copyGoesOn.load(); });
            };
            finished.clear();
            session->saveInBackground();
            assert(waitUntil([&] { return copying.load(); }) && "the copy to the stick started");
            assert(controller.importFiles(pioneer, engine, QVariantList{pathToQString(met)}, QStringLiteral("Met"), false));
            assert(queueNames() == QLatin1String("Met reading"));
            // The head's read of the stick is held, before any analysis.
            std::atomic<bool> reading{false};
            std::atomic<bool> readGoesOn{false};
            LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
            infrastructure::StickReadSnapshots::instance().forget();
            infrastructure::StickReadSnapshots::copyHookForTesting() = [&reading, &readGoesOn]() {
                reading.store(true);
                holdUntil("case 29e's read of the stick", [&] { return readGoesOn.load(); });
            };
            // On Windows a save waits for a read the user asked for (#271,
            // readsHoldUpWrites()), and this read is held until the save is
            // under way: the two would wait for each other. The case is about
            // what the queue does when they meet, so that is set as it is
            // elsewhere (29i and 29j do the same). Before the head reads: a
            // read that has begun is waited for whatever is set later.
            const bool readsHeldUpWrites = seabass::application::PrefetchRegistry::readsHoldUpWrites();
            seabass::application::PrefetchRegistry::setReadsHoldUpWritesForTesting(false);
            copyGoesOn.store(true);
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            formatWriteSessionObserverForTesting() = {};
            assert(session->lastSummary().value("error").toString().isEmpty());
            assert(waitUntil([&] { return reading.load(); }) && "the head reads the stick");
            assert(controller.busy() && controller.queue().isEmpty() && "the head reads the stick");
            assert(controller.progressStep() != QLatin1String("analysis"));
            // Everything said from here on.
            QStringList said;
            const auto listening = QObject::connect(&controller, &TrackImportController::errorMessageChanged, [&] {
                if (!controller.errorMessage().isEmpty()) {
                    said << controller.errorMessage();
                }
            });
            auto saveEntered = std::make_shared<std::atomic<bool>>(false);
            auto saveGoesOn = std::make_shared<std::atomic<bool>>(false);
            finished.clear();
            assert(session->stageAll({std::make_shared<HoldingChange>(saveEntered, saveGoesOn, false)}));
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return saveEntered->load(); }));
            assert(session->writing());
            readGoesOn.store(true);
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
            infrastructure::StickReadSnapshots::copyHookForTesting() = nullptr;
            QCoreApplication::processEvents();
            std::cerr << "  save met the head: queue '" << queueNames().toStdString() << "', paused "
                      << controller.queuePaused() << ", said '" << said.join(QLatin1String(" | ")).toStdString()
                      << "'" << std::endl;
            assert(said.isEmpty() && controller.errorMessage().isEmpty() && "nothing said: the offer goes again");
            assert(queueNames() == QLatin1String("Met reading") && !controller.queuePaused()
                   && "back at the front of the queue");
            assert(controller.stagedCount() == 0);
            const int before = results.count();
            saveGoesOn->store(true);
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            assert(session->lastSummary().value("error").toString().isEmpty());
            assert(waitFor(&controller, &TrackImportController::resultReady, [&] { return results.count() > before; }));
            seabass::application::PrefetchRegistry::setReadsHoldUpWritesForTesting(readsHeldUpWrites);
            QObject::disconnect(listening);
            assert(controller.queue().isEmpty() && controller.stagedCount() == 2 && controller.errorMessage().isEmpty());
            session->discard();
            session->unstageAll({QStringLiteral("addcue:test-hold")});
            assert(session->pendingCount() == 0);
            std::cout << "case 29e (a save while the queue's head reads the stick: the head goes back to the front, "
                         "nothing said, and runs after the save) OK\n";
        }

        // 29f. The queue does not go without a word: a pulled stick takes
        //      its queue along and says what it was; a stopped queue taken
        //      out to the last offer says nothing more.
        {
            assert(session->pendingCount() == 0 && controller.queue().isEmpty());
            const fs::path running = computer / "Pulled running";
            writeWav(running / "Pulled running a.wav", 44100, 95);
            const fs::path waiting = computer / "Pulled waiting";
            writeWav(waiting / "Pulled waiting a.wav", 44100, 96);
            assert(controller.importFiles(pioneer, engine, QVariantList{pathToQString(running)}, QStringLiteral("Pulled"),
                                          true));
            assert(controller.importFiles(pioneer, engine, QVariantList{pathToQString(waiting)}, QStringLiteral("Pulled"),
                                          true));
            assert(queueNames() == QLatin1String("Pulled waiting"));
            const QString strength = session->stickIdentityStrength();
            session->setStickPresent(false, strength);
            std::cerr << "  pulled: queue '" << queueNames().toStdString() << "', said '"
                      << controller.errorMessage().toStdString() << "'" << std::endl;
            assert(controller.queue().isEmpty() && EditSessionRegistry::instance()->queuedImports() == 0);
            assert(controller.errorMessage().startsWith(session->stickName() + QLatin1String(" was removed."))
                   && controller.errorMessage().contains(QLatin1String("not imported: Pulled waiting."))
                   && "what the pulled stick took along is said by name");
            assert(controller.errorMessage().endsWith(QLatin1String("Plug ") + session->stickName()
                                                      + QLatin1String(" back in, then offer them again to import them."))
                   && "the next step starts with the stick");
            session->setStickPresent(true, strength);
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
            session->discard();

            // Stopped, then taken out one by one: the stop text names
            // only what still waits, and goes with the last.
            const fs::path third = computer / "Pulled third";
            writeWav(third / "Pulled third a.wav", 44100, 97);
            assert(controller.importFiles(pioneer, engine, QVariantList{pathToQString(running)}, QStringLiteral("Pulled"),
                                          true));
            assert(controller.importFiles(pioneer, engine, QVariantList{pathToQString(waiting)}, QStringLiteral("Pulled"),
                                          true));
            assert(controller.importFiles(pioneer, engine, QVariantList{pathToQString(third)}, QStringLiteral("Pulled"),
                                          true));
            controller.cancel();
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
            QCoreApplication::processEvents();
            assert(controller.queuePaused()
                   && controller.errorMessage().contains(QLatin1String("Still waiting: Pulled waiting, Pulled third.")));
            assert(controller.errorMessage().contains(
                QLatin1String("Press Start again in the import panel, or take any of them out with Don't import.")));
            assert(controller.dropQueued(controller.queue().at(0).toMap().value("id").toInt()));
            std::cerr << "  one taken out: said '" << controller.errorMessage().toStdString() << "'" << std::endl;
            assert(controller.queuePaused() && queueNames() == QLatin1String("Pulled third"));
            assert(controller.errorMessage().contains(QLatin1String("Still waiting: Pulled third."))
                   && !controller.errorMessage().contains(QLatin1String("Pulled waiting"))
                   && "the one taken out is no longer said to wait");
            assert(controller.dropQueued(controller.queue().at(0).toMap().value("id").toInt()));
            assert(controller.queue().isEmpty() && !controller.queuePaused());
            assert(controller.errorMessage().isEmpty() && "nothing waits, so nothing is said to wait");
            session->discard();
            assert(session->pendingCount() == 0);
            std::cout << "case 29f (a pulled stick drops its queue and says so; a stopped queue emptied by hand "
                         "says nothing more) OK\n";
        }

        // 29g. An offer while the last one's result is still open waits
        //      for it, even with nothing else in the queue: started at
        //      once, its result would take the open one's place.
        {
            assert(session->pendingCount() == 0 && controller.queue().isEmpty());
            const fs::path direct = computer / "Direct";
            writeWav(direct / "Direct a.wav", 44100, 98);
            const int before = results.count();
            assert(controller.importFiles(pioneer, engine, QVariantList{pathToQString(computer / "notes.txt")},
                                          QStringLiteral("Direct"), true));
            assert(waitFor(&controller, &TrackImportController::resultReady, [&] { return results.count() > before; }));
            settle();
            assert(controller.lastResult().value("notImported").toList().size() == 1 && controller.stagedCount() == 0);
            assert(!controller.busy() && controller.queue().isEmpty());
            assert(controller.importFiles(pioneer, engine, QVariantList{pathToQString(direct)}, QStringLiteral("Direct"),
                                          true));
            std::cerr << "  offered with a result open: busy " << controller.busy() << ", queue '"
                      << queueNames().toStdString() << "'" << std::endl;
            assert(!controller.busy() && queueNames() == QLatin1String("Direct") && controller.queueWaitsForResult()
                   && "the open result is not replaced: the offer waits");
            assert(controller.lastResult().value("notImported").toList().size() == 1);
            const int before2 = results.count();
            controller.resultClosed();
            assert(waitFor(&controller, &TrackImportController::resultReady, [&] { return results.count() > before2; }));
            assert(controller.queue().isEmpty() && controller.stagedCount() == 1);
            session->discard();
            assert(session->pendingCount() == 0);
            std::cout << "case 29g (an offer while a result is open waits for it, the queue empty or not) OK\n";
        }

        // 29h. A quit that waits for its save starts nothing from the
        //      queue: the next offer would stage behind the quit summary.
        //      The quit given up, the queue goes on.
        {
            assert(session->pendingCount() == 0 && controller.queue().isEmpty());
            const fs::path first = computer / "Quit first";
            writeWav(first / "Quit first a.wav", 44100, 99);
            const fs::path waits = computer / "Quit waits";
            writeWav(waits / "Quit waits a.wav", 44100, 100);
            assert(offer(QVariantList{pathToQString(first)}, QStringLiteral("Quit"), true));
            assert(controller.stagedCount() == 1 && controller.savesInBackground());
            std::atomic<bool> copying{false};
            std::atomic<bool> copyGoesOn{false};
            std::atomic<bool> heldOnce{false};
            formatWriteSessionObserverForTesting() = [&](const std::string &, int) {
                if (heldOnce.exchange(true)) {
                    return;
                }
                copying.store(true);
                holdUntil("case 29h's copy", [&] { return copyGoesOn.load(); });
            };
            finished.clear();
            session->saveInBackground();
            assert(waitUntil([&] { return copying.load(); }) && "the copy to the stick started");
            assert(controller.importFiles(pioneer, engine, QVariantList{pathToQString(waits)}, QStringLiteral("Quit"),
                                          false));
            assert(queueNames() == QLatin1String("Quit waits"));
            EditSessionRegistry::instance()->setQuitAfterSave(true);
            copyGoesOn.store(true);
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            formatWriteSessionObserverForTesting() = {};
            assert(session->lastSummary().value("error").toString().isEmpty());
            settle();
            std::cerr << "  saved under a quit: busy " << controller.busy() << ", queue '" << queueNames().toStdString()
                      << "'" << std::endl;
            assert(!controller.busy() && queueNames() == QLatin1String("Quit waits")
                   && "a quit waiting for its save starts nothing new");
            // The quit summary accepted (Main.qml): the flag goes, what is
            // left is discarded and the window quits. Nothing starts on the
            // way out.
            const int before = results.count();
            EditSessionRegistry::instance()->setQuitAfterSave(false);
            EditSessionRegistry::instance()->discardAll();
            EditSessionRegistry::instance()->setQuitting(true);
            settle();
            std::cerr << "  quitting: busy " << controller.busy() << ", queue '" << queueNames().toStdString() << "'"
                      << std::endl;
            assert(!controller.busy() && results.count() == before && queueNames() == QLatin1String("Quit waits")
                   && "a window on its way out starts nothing from the queue");
            EditSessionRegistry::instance()->setQuitting(false);
            assert(controller.dropQueued(controller.queue().at(0).toMap().value("id").toInt()));
            assert(controller.queue().isEmpty() && session->pendingCount() == 0);
            std::cout << "case 29h (a quit, waiting for its save or on its way out, starts nothing from the "
                         "queue) OK\n";
        }

        // The queue's head held reading the stick: an open result holds
        // `heads` in the queue, closed, the first is read and held there.
        // With `readFails`, the read fails once it goes on, as a pulled
        // stick's does.
        const auto headHeldReading = [&](const QStringList &heads, std::atomic<bool> &readGoesOn,
                                         bool readFails = false) {
            assert(session->pendingCount() == 0 && controller.queue().isEmpty());
            const int before = results.count();
            assert(controller.importFiles(pioneer, engine, QVariantList{pathToQString(computer / "notes.txt")},
                                          QStringLiteral("Held"), true));
            assert(waitFor(&controller, &TrackImportController::resultReady, [&] { return results.count() > before; }));
            for (const QString &head : heads) {
                const fs::path at = computer / head.toStdString();
                writeWav(at / (head.toStdString() + " a.wav"), 44100, 101);
                assert(controller.importFiles(pioneer, engine, QVariantList{pathToQString(at)}, QStringLiteral("Held"),
                                              true));
            }
            assert(queueNames() == heads.join(QLatin1String(", ")) && !controller.busy());
            LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
            infrastructure::StickReadSnapshots::instance().forget();
            auto reading = std::make_shared<std::atomic<bool>>(false);
            infrastructure::StickReadSnapshots::copyHookForTesting() = [reading, &readGoesOn, readFails]() {
                reading->store(true);
                holdUntil("the read of the queue's head", [&] { return readGoesOn.load(); });
                if (readFails) {
                    throw std::runtime_error("the stick is gone");
                }
            };
            controller.resultClosed();
            assert(waitUntil([&] { return reading->load(); }) && "the queue's head reads the stick");
            assert(controller.busy() && controller.progressStep() != QLatin1String("analysis"));
        };

        // On Windows a save waits for a read the user asked for (#271,
        // readsHoldUpWrites()), so it would not meet the read held in 29i
        // and 29j, only start once the hold runs out. They are about what
        // is said when the two meet, so it is set as it is elsewhere.
        const bool readsHeldUpWrites = seabass::application::PrefetchRegistry::readsHoldUpWrites();
        seabass::application::PrefetchRegistry::setReadsHoldUpWritesForTesting(false);

        // 29i. A queue dropped while the head goes back into it quietly
        //      (a save met its read) is still said by name: nothing that
        //      waited goes without a word.
        {
            std::atomic<bool> readGoesOn{false};
            headHeldReading({QStringLiteral("Quiet head"), QStringLiteral("Quiet next")}, readGoesOn);
            assert(queueNames() == QLatin1String("Quiet next"));
            QStringList said;
            bool switchedOff = false;
            const auto listening = QObject::connect(&controller, &TrackImportController::errorMessageChanged, [&] {
                if (!controller.errorMessage().isEmpty()) {
                    said << controller.errorMessage();
                }
            });
            // Switched off while the head's staging is quiet: its busy
            // ends inside it.
            const auto switching = QObject::connect(&controller, &TrackImportController::busyChanged, [&] {
                if (!controller.busy() && !switchedOff) {
                    switchedOff = true;
                    controller.setExperimentalEnabled(false);
                }
            });
            auto saveEntered = std::make_shared<std::atomic<bool>>(false);
            auto saveGoesOn = std::make_shared<std::atomic<bool>>(false);
            finished.clear();
            assert(session->stageAll({std::make_shared<HoldingChange>(saveEntered, saveGoesOn, false)}));
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return saveEntered->load(); }));
            readGoesOn.store(true);
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
            infrastructure::StickReadSnapshots::copyHookForTesting() = nullptr;
            saveGoesOn->store(true);
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            settle();
            QObject::disconnect(listening);
            QObject::disconnect(switching);
            std::cerr << "  switched off in a quiet staging: said '" << said.join(QLatin1String(" | ")).toStdString()
                      << "'" << std::endl;
            assert(switchedOff);
            assert(controller.errorMessage().startsWith(
                       QLatin1String("Importing tracks was switched off in Preferences."))
                   && controller.errorMessage().contains(QLatin1String("not imported: Quiet head, Quiet next."))
                   && "the head and the queue it would go back into, said once, by name");
            assert(controller.queue().isEmpty() && !controller.queuePaused() && "the head does not go back");
            controller.setExperimentalEnabled(true);
            session->unstageAll({QStringLiteral("addcue:test-hold")});
            session->discard();
            assert(session->pendingCount() == 0);
            std::cout << "case 29i (a queue dropped during a quiet staging is still said by name) OK\n";
        }

        // 29j. A save that met the head's read and then failed: the head
        //      goes back into the queue, and the queue stops there with a
        //      word, as it would had anything else waited.
        {
            std::atomic<bool> readGoesOn{false};
            headHeldReading({QStringLiteral("Failed head")}, readGoesOn);
            assert(controller.queue().isEmpty());
            auto saveEntered = std::make_shared<std::atomic<bool>>(false);
            auto saveGoesOn = std::make_shared<std::atomic<bool>>(true);
            finished.clear();
            assert(session->stageAll({std::make_shared<HoldingChange>(saveEntered, saveGoesOn, true)}));
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            assert(!session->lastSummary().value("error").toString().isEmpty()
                   || session->lastSummary().value("rolledBack").toBool());
            assert(controller.busy() && "the head still reads");
            readGoesOn.store(true);
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
            infrastructure::StickReadSnapshots::copyHookForTesting() = nullptr;
            settle();
            std::cerr << "  failed save met the head: queue '" << queueNames().toStdString() << "', paused "
                      << controller.queuePaused() << ", said '" << controller.errorMessage().toStdString() << "'"
                      << std::endl;
            assert(queueNames() == QLatin1String("Failed head") && controller.queuePaused()
                   && "back in the queue, which stopped");
            assert(controller.errorMessage().contains(QLatin1String("Still waiting: Failed head."))
                   && "the stop is said, the head by name");
            assert(controller.dropQueued(controller.queue().at(0).toMap().value("id").toInt()));
            assert(controller.queue().isEmpty() && !controller.queuePaused() && controller.errorMessage().isEmpty());
            session->unstageAll({QStringLiteral("addcue:test-hold")});
            session->discard();
            assert(session->pendingCount() == 0);
            std::cout << "case 29j (a failed save that met the head's read stops the queue it went back into) OK\n";
        }

        seabass::application::PrefetchRegistry::setReadsHoldUpWritesForTesting(readsHeldUpWrites);

        // 29k. A drop under the open result of a batch waiting for Save,
        //      into the same playlist: no wait, the two join, and the
        //      joined result is told in the open one's place, the file
        //      left out by the first still named.
        {
            assert(session->pendingCount() == 0 && controller.queue().isEmpty());
            // Files new to the stick: an earlier case's save may hold the
            // Crate's.
            writeWav(computer / "Joins" / "joins one.wav", 44100, 71);
            writeWav(computer / "Joins" / "joins two.wav", 2 * 44100, 72);
            const QVariantList joins{QUrl::fromLocalFile(pathToQString(computer / "Joins")),
                                     QUrl::fromLocalFile(pathToQString(computer / "notes.txt"))};
            assert(offer(joins, QStringLiteral("Joined under"), true));
            std::cerr << "  open result: staged " << controller.lastResult().value("staged").toInt() << ", pending "
                      << session->pendingCount() << std::endl;
            assert(controller.stagedCount() == 2 && controller.lastResult().value("notImported").toList().size() == 1);
            const int before = results.count();
            writeWav(computer / "joins open.wav", 3 * 44100, 73);
            assert(controller.importFiles(pioneer, engine,
                                          QVariantList{QUrl::fromLocalFile(pathToQString(computer / "joins open.wav"))},
                                          QStringLiteral("Joined under"), true));
            assert(controller.busy() && controller.queue().isEmpty() && "not queued: it joins");
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
            assert(results.count() == before + 1 && "a result of its own, in the open one's place");
            const QVariantMap joined = controller.lastResult();
            std::cerr << "  joined under the open result: staged " << joined.value("staged").toInt()
                      << ", not imported " << joined.value("notImported").toList().size() << std::endl;
            assert(joined.value("staged").toInt() == 3 && controller.stagedCount() == 3);
            assert(joined.value("notImported").toList().size() == 1
                   && joined.value("notImported").toList()[0].toMap().value("name").toString()
                          == QLatin1String("notes.txt"));
            controller.resultClosed();
            session->discard();
            assert(session->pendingCount() == 0);
            std::cout << "case 29k (an offer under an open result into its batch's playlist joins it) OK\n";
        }

        // 29l. Switched off while the queue's head reads (no save meets
        //      it): the head fails on the switch, and its failure does not
        //      take the place of the queue's word. One message names the
        //      head and those that waited.
        {
            std::atomic<bool> readGoesOn{false};
            headHeldReading({QStringLiteral("Off head"), QStringLiteral("Off next"), QStringLiteral("Off last")},
                            readGoesOn);
            assert(queueNames() == QLatin1String("Off next, Off last"));
            controller.setExperimentalEnabled(false);
            assert(controller.queue().isEmpty());
            readGoesOn.store(true);
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
            infrastructure::StickReadSnapshots::copyHookForTesting() = nullptr;
            settle();
            std::cerr << "  switched off while the head read: said '" << controller.errorMessage().toStdString() << "'"
                      << std::endl;
            assert(controller.errorMessage().startsWith(
                       QLatin1String("Importing tracks was switched off in Preferences."))
                   && controller.errorMessage().contains(QLatin1String("not imported: Off head, Off next, Off last."))
                   && "the head and those that waited, said once, by name");
            assert(controller.queue().isEmpty() && !controller.queuePaused() && session->pendingCount() == 0);
            controller.setExperimentalEnabled(true);
            std::cout << "case 29l (switched off while the queue's head reads: head and queue said once) OK\n";
        }

        // 29m. The stick pulled while the queue's head reads, plugged in,
        //      offered to again and pulled again before the head's read
        //      fails: the head is named with all that waited, both queues,
        //      the stick's next step kept.
        {
            std::atomic<bool> readGoesOn{false};
            headHeldReading({QStringLiteral("Gone head"), QStringLiteral("Gone next")}, readGoesOn, true);
            const QString strength = session->stickIdentityStrength();
            session->setStickPresent(false, strength);
            assert(controller.queue().isEmpty());
            session->setStickPresent(true, strength);
            const fs::path later = computer / "Gone later";
            writeWav(later / "Gone later a.wav", 44100, 102);
            assert(controller.importFiles(pioneer, engine, QVariantList{pathToQString(later)}, QStringLiteral("Held"),
                                          true));
            assert(queueNames() == QLatin1String("Gone later"));
            session->setStickPresent(false, strength);
            assert(controller.queue().isEmpty());
            readGoesOn.store(true);
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
            infrastructure::StickReadSnapshots::copyHookForTesting() = nullptr;
            settle();
            std::cerr << "  pulled while the head read: staged " << controller.stagedCount() << ", said '"
                      << controller.errorMessage().toStdString() << "'" << std::endl;
            assert(controller.errorMessage().startsWith(session->stickName() + QLatin1String(" was removed."))
                   && controller.errorMessage().contains(QLatin1String("not imported: Gone head, Gone next, Gone later."))
                   && controller.errorMessage().endsWith(QLatin1String("Plug ") + session->stickName()
                                                         + QLatin1String(" back in, then offer them again to import them."))
                   && "the head and all that waited, said once, by name, the stick's step last");
            session->setStickPresent(true, strength);
            settle();
            assert(!controller.busy() && controller.queue().isEmpty());
            session->discard();
            assert(session->pendingCount() == 0);
            std::cout << "case 29m (the stick pulled twice while the queue's head reads: head and all queues said once) OK\n";
        }
    }

    if (runs(4)) {
        // 30. A FLAC whose frame at 23.2 s is broken, sound after it, and
        //     an intact one (hand_flac.hpp, made here): both imported and
        //     analysed as before, the broken one named in the result with
        //     where, and counted in its note; Analyse again of their
        //     playlist the same, and its save's summary counts it. Where
        //     the build decodes through Qt Multimedia only, nothing can be
        //     told and nothing is said.
        const fs::path damagedDir = computer / "Damaged";
        fs::create_directories(damagedDir);
        const std::vector<std::int32_t> kicks = hand_flac::kickTrain(30.0, 120.0);
        const std::string middle = pathToUtf8(damagedDir / "d middle.flac");
        const std::string intact = pathToUtf8(damagedDir / "d intact.flac");
        assert(hand_flac::writeHandFlac(middle, 16, 1, kicks) && hand_flac::breakFrame(middle, 1000));
        assert(hand_flac::writeHandFlac(intact, 16, 1, kicks));
#ifdef SEABASS_HAVE_FFMPEG_DECODER
        const bool tells = infrastructure::audio::ownDecoderInUse();
        assert(tells && "a build with the app's own decoder decodes through it");
#else
        const bool tells = false;
#endif
        const QString saidOfMiddle = QStringLiteral("audio damaged at 0:23: the beat grid after it may be off");
        const QString note = QStringLiteral("One track has damaged audio; analysed from the readable part.");
        const auto damagedOf = [](const QVariantMap &outcome) {
            QStringList lines;
            for (const QVariant &line : outcome.value("damagedTracks").toList()) {
                lines << line.toMap().value("name").toString() + QStringLiteral(": ") + line.toMap().value("why").toString();
            }
            return lines;
        };

        const QVariantList both{pathToQString(damagedDir / "d intact.flac"), pathToQString(damagedDir / "d middle.flac")};
        assert(offer(both, QStringLiteral("Damaged"), true));
        const QVariantMap result = controller.lastResult();
        std::cerr << "  import: " << damagedOf(result).join(QStringLiteral(" | ")).toStdString() << std::endl;
        assert(result.value("staged").toInt() == 2);
        if (tells) {
            assert(result.value("analysed").toInt() == 2 && result.value("withGrid").toInt() == 2
                   && "the damaged track is analysed all the same");
            assert(damagedOf(result) == QStringList{QStringLiteral("d middle.flac: ") + saidOfMiddle});
            assert(result.value("damagedNote").toString() == note);
        } else {
            assert(damagedOf(result).isEmpty() && result.value("damagedNote").toString().isEmpty());
        }
        finished.clear();
        session->save();
        assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
        assert(session->lastSummary().value("error").toString().isEmpty());
        assert(controller.stagedCount() == 0 && session->pendingCount() == 0);
        // Kept with the analysis in the stick's ledger, and read back for
        // the track's details: the place in whole ms (1000 frames of 1024
        // at 44.1 kHz: 23,219.95 ms, cut), nothing for the intact one.
        const fs::path landedIn = stick.root / "Contents" / "UnknownArtist" / "Damaged";
        const std::string middleOnStick = pathToUtf8(landedIn / "d middle.flac");
        const std::string intactOnStick = pathToUtf8(landedIn / "d intact.flac");
        const std::string middleKey = analysisLedgerKeyOf(middleOnStick, pathToUtf8(stick.root));
        const std::string intactKey = analysisLedgerKeyOf(intactOnStick, pathToUtf8(stick.root));
        const auto ledgerNow = [&]() {
            std::string error;
            const infrastructure::local::AnalysisLedger read = infrastructure::local::readAnalysisLedger(stick.root, &error);
            assert(error.empty());
            return read;
        };
        // Where the build decodes through Qt Multimedia only, the analysis
        // of a damaged file may not be made at all: the ledger part is the
        // app's own decoder's.
        if (tells) {
            const infrastructure::local::AnalysisLedger recorded = ledgerNow();
            assert(recorded.count(middleKey) == 1 && recorded.count(intactKey) == 1);
            std::cerr << "  ledger: " << recorded.at(middleKey).damagedAudio << " / " << recorded.at(intactKey).damagedAudio
                      << std::endl;
            // 1000 frames of 1024 at 44.1 kHz: 23.22 s, held to a frame or
            // so, as another FFmpeg may count the broken frame elsewhere.
            const auto placed = damagedAudioFromLedgerField(recorded.at(middleKey).damagedAudio);
            assert(placed && placed->damagedAtSeconds && std::abs(*placed->damagedAtSeconds - 23.22) < 0.05);
            assert(recorded.at(intactKey).damagedAudio == "-");
            assert(damagedAudioRemarkOf("rekordbox", pathToUtf8(stick.pioneer), middleOnStick)
                   == "Audio damaged at 0:23: the beat grid after it may be off.");
            assert(damagedAudioRemarkOf("rekordbox", pathToUtf8(stick.pioneer), intactOnStick).empty());
        } else {
            // Qt Multimedia's decoder cannot tell: whatever was recorded
            // says "unknown", and the details say nothing.
            const infrastructure::local::AnalysisLedger recorded = ledgerNow();
            for (const std::string *key : {&middleKey, &intactKey}) {
                assert(recorded.count(*key) == 0 || recorded.at(*key).damagedAudio == "?");
            }
            std::cerr << "  ledger entries: " << recorded.count(middleKey) + recorded.count(intactKey) << ", unknown"
                      << std::endl;
            assert(damagedAudioRemarkOf("rekordbox", pathToUtf8(stick.pioneer), middleOnStick).empty());
            assert(damagedAudioRemarkOf("rekordbox", pathToUtf8(stick.pioneer), intactOnStick).empty());
        }
        std::cout << "case 30a (a FLAC with a broken frame imported: analysed, named with where, counted, kept for "
                     "its details) OK\n";

        // Analyse again writes the field anew: the two swapped by hand
        // first, so only a rewrite puts them back.
        if (tells) {
            infrastructure::local::AnalysisLedger swapped = ledgerNow();
            swapped.at(middleKey).damagedAudio = "-";
            swapped.at(intactKey).damagedAudio = "d1000";
            std::string error;
            assert(infrastructure::local::writeAnalysisLedger(stick.root, swapped, [](const std::string &) {}, &error));
            assert(damagedAudioRemarkOf("rekordbox", pathToUtf8(stick.pioneer), intactOnStick)
                   == "Audio damaged at 0:01: the beat grid after it may be off.");
        }

        QSignalSpy reanalysed(&controller, &TrackImportController::reanalysisReady);
        assert(controller.analyseAgain(pioneer, engine, QStringLiteral("Damaged")));
        assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
        if (!controller.errorMessage().isEmpty()) {
            std::cerr << controller.errorMessage().toStdString() << "\n";
        }
        assert(reanalysed.count() == 1);
        const QVariantMap again = controller.lastReanalysis();
        std::cerr << "  again: " << damagedOf(again).join(QStringLiteral(" | ")).toStdString() << std::endl;
        if (tells) {
            assert(again.value("analysed").toInt() == 2 && again.value("leftAlone").toInt() == 0);
            assert(damagedOf(again) == QStringList{QStringLiteral("d middle.flac: ") + saidOfMiddle});
            assert(again.value("damagedNote").toString() == note);
        } else {
            assert(damagedOf(again).isEmpty() && again.value("damagedNote").toString().isEmpty());
        }
        // Saved where something waits (always with the app's own decoder,
        // which analysed both): the summary counts the damaged track.
        if (session->pendingCount() > 0) {
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            const QVariantMap summary = session->lastSummary();
            std::cerr << "  notes: " << summary.value("notes").toString().toStdString() << std::endl;
            assert(summary.value("error").toString().isEmpty());
            assert(summary.value("notes").toString().contains(note) == tells);
            if (tells) {
                const infrastructure::local::AnalysisLedger rewritten = ledgerNow();
                const auto rewrittenPlace = damagedAudioFromLedgerField(rewritten.at(middleKey).damagedAudio);
                assert(rewrittenPlace && rewrittenPlace->damagedAtSeconds
                       && std::abs(*rewrittenPlace->damagedAtSeconds - 23.22) < 0.05);
                assert(rewritten.at(intactKey).damagedAudio == "-");
                assert(damagedAudioRemarkOf("rekordbox", pathToUtf8(stick.pioneer), intactOnStick).empty()
                       && "the details say nothing of the intact track again");
            }
        } else {
            assert(!tells && "with the app's own decoder both tracks wait to be saved");
        }
        std::cout << "case 30b (Analyse again of it: named with where, counted in the result and in the save, the "
                     "ledger's field written anew) OK\n";

        // 30c. Analyse again of a track whose audio on the stick has become
        //      unreadable from some point (its file the same size): left as
        //      it was, its analysis files, ledger entry and rows untouched,
        //      the reason said. Two ways: the bytes from 18.6 s on zeroed
        //      (the decode ends short of STREAMINFO's exact length), and
        //      every other frame from 20.9 s on broken (the decoder gives
        //      up on the damage). Analysed whole when imported.
        if (tells) {
            // Of two lengths, so the import takes neither for the other.
            const std::vector<std::int32_t> long70 = hand_flac::kickTrain(70.0, 120.0);
            const std::vector<std::int32_t> long72 = hand_flac::kickTrain(72.0, 120.0);
            const std::string zeroed = pathToUtf8(damagedDir / "w zeroed.flac");
            const std::string givenUp = pathToUtf8(damagedDir / "w given up.flac");
            assert(hand_flac::writeHandFlac(zeroed, 16, 1, long70) && hand_flac::writeHandFlac(givenUp, 16, 1, long72));
            assert(offer(QVariantList{pathToQString(damagedDir / "w zeroed.flac"), pathToQString(damagedDir / "w given up.flac")},
                         QStringLiteral("Whole"), true));
            std::cerr << "  whole import: staged " << controller.lastResult().value("staged").toInt() << ", analysed "
                      << controller.lastResult().value("analysed").toInt() << ", said "
                      << damagedOf(controller.lastResult()).join(QStringLiteral(" | ")).toStdString() << std::endl;
            assert(controller.lastResult().value("analysed").toInt() == 2 && damagedOf(controller.lastResult()).isEmpty());
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            assert(session->lastSummary().value("error").toString().isEmpty() && session->pendingCount() == 0);

            const auto rowNamed = [](auto &&reader, const std::string &name) {
                for (const auto &track : reader.readAll()) {
                    if (pathToUtf8(pathFromUtf8(track.filePath).filename()) == name) {
                        return track;
                    }
                }
                assert(false && "the track is in the library");
                return domain::Track{};
            };
            const auto bytesAt = [](const fs::path &file) {
                std::ifstream in(file, std::ios::binary);
                return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            };
            // Everything Analyse again could change of a track, as it is.
            struct Kept
            {
                std::string dat, ext, twoEx;
                infrastructure::local::AnalysisLedgerEntry entry;
                double pdbBpm = 0, oneBpm = 0, engineBpm = 0;
                std::string pdbKey, oneKey, engineKey;
                std::string engineGrid;
                bool operator==(const Kept &) const = default;
            };
            const auto keptOf = [&](const std::string &name) {
                Kept kept;
                const domain::Track pdb = rowNamed(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)), name);
                const domain::Track one = rowNamed(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)), name);
                const domain::Track eng = rowNamed(infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()), name);
                const std::string dat = pdb.analysisFile;
                assert(!dat.empty());
                const fs::path base = stick.root / pathFromUtf8(dat.substr(1, dat.size() - 4));
                kept.dat = bytesAt(fs::path(base).concat("DAT"));
                kept.ext = bytesAt(fs::path(base).concat("EXT"));
                kept.twoEx = bytesAt(fs::path(base).concat("2EX"));
                kept.entry = ledgerNow().at(analysisLedgerKeyOf(pathToUtf8(landedIn / name), pathToUtf8(stick.root)));
                kept.pdbBpm = pdb.bpm;
                kept.oneBpm = one.bpm;
                kept.engineBpm = eng.bpm;
                kept.pdbKey = pdb.key;
                kept.oneKey = one.key;
                kept.engineKey = eng.key;
                kept.engineGrid = infrastructure::engine::LibdjinteropEngineCueWriter(stick.engineUtf8()).gridFingerprintOf(eng.sourceId);
                return kept;
            };
            const Kept zeroedBefore = keptOf("w zeroed.flac");
            const Kept givenUpBefore = keptOf("w given up.flac");
            assert(zeroedBefore.entry.damagedAudio == "-" && givenUpBefore.entry.damagedAudio == "-");

            // The files on the stick damaged in place, each as long as before.
            const std::string zeroedOnStick = pathToUtf8(landedIn / "w zeroed.flac");
            const std::string givenUpOnStick = pathToUtf8(landedIn / "w given up.flac");
            const auto zeroedSize = fs::file_size(pathFromUtf8(zeroedOnStick));
            const auto givenUpSize = fs::file_size(pathFromUtf8(givenUpOnStick));
            assert(hand_flac::zeroFromFrame(zeroedOnStick, 800));
            assert(hand_flac::breakFrames(givenUpOnStick, 900,
                                          (long72.size() + hand_flac::BlockFrames - 1) / hand_flac::BlockFrames, 2));
            assert(fs::file_size(pathFromUtf8(zeroedOnStick)) == zeroedSize
                   && fs::file_size(pathFromUtf8(givenUpOnStick)) == givenUpSize);

            const int readyBefore = reanalysed.count();
            assert(controller.analyseAgain(pioneer, engine, QStringLiteral("Whole")));
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
            assert(reanalysed.count() == readyBefore + 1);
            const QVariantMap whole = controller.lastReanalysis();
            QStringList leftLines;
            for (const QVariant &line : whole.value("leftAloneTracks").toList()) {
                leftLines << line.toMap().value("name").toString() + QStringLiteral(": ") + line.toMap().value("why").toString();
            }
            std::cerr << "  whole: analysed " << whole.value("analysed").toInt() << ", left: "
                      << leftLines.join(QStringLiteral(" | ")).toStdString() << std::endl;
            // Saved as it stands, so that a track staged after all is
            // written and shows.
            if (session->pendingCount() > 0) {
                finished.clear();
                session->save();
                assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            }
            LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
            assert(keptOf("w zeroed.flac") == zeroedBefore && "the zeroed track: analysis files, ledger, rows as they were");
            assert(keptOf("w given up.flac") == givenUpBefore && "the given-up track: as it was");
            assert(whole.value("analysed").toInt() == 0 && whole.value("leftAlone").toInt() == 2);
            assert(leftLines.size() == 2);
            for (const QString &line : leftLines) {
                assert(line.contains(QStringLiteral(": audio unreadable from "))
                       && line.endsWith(QStringLiteral(": left as it was")));
            }
            assert(leftLines.filter(QStringLiteral("w zeroed.flac: audio unreadable from 0:18: left as it was")).size() == 1);
            assert(damagedOf(whole).isEmpty() && whole.value("damagedNote").toString().isEmpty());
            std::cout << "case 30c (Analyse again of a track unreadable from some point: left as it was, the reason "
                         "said) OK\n";
        }

        // 30d. Analyse again of a track the ledger already records as
        //      unreadable from some point, its own analysis made of the
        //      readable part when it was imported (#191): let through when
        //      the audio now decodes unreadable from that point or later
        //      (here: the file as it was), analysed again and named with
        //      where. One of the two damaged further since, earlier, so it
        //      would decode unreadable from before the ledger's point:
        //      still left as it was, its analysis file and ledger entry
        //      untouched.
        if (tells) {
            const std::vector<std::int32_t> partial70 = hand_flac::kickTrain(70.0, 120.0);
            const std::vector<std::int32_t> partial72 = hand_flac::kickTrain(72.0, 120.0);
            const std::string late = pathToUtf8(damagedDir / "p late.flac");
            const std::string further = pathToUtf8(damagedDir / "p further.flac");
            // Zeroed from frame 1200 (27.9 s of the 70, of the 72): the
            // import analyses the readable part, and the ledger records
            // unreadable from there.
            assert(hand_flac::writeHandFlac(late, 16, 1, partial70) && hand_flac::zeroFromFrame(late, 1200));
            assert(hand_flac::writeHandFlac(further, 16, 1, partial72) && hand_flac::zeroFromFrame(further, 1200));
            assert(offer(QVariantList{pathToQString(damagedDir / "p late.flac"), pathToQString(damagedDir / "p further.flac")},
                         QStringLiteral("Partial"), true));
            assert(controller.lastResult().value("staged").toInt() == 2
                   && controller.lastResult().value("analysed").toInt() == 2);
            assert(damagedOf(controller.lastResult()).size() == 2 && "both named with where on import");
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            assert(session->lastSummary().value("error").toString().isEmpty() && session->pendingCount() == 0);
            const std::string lateOnStick = pathToUtf8(landedIn / "p late.flac");
            const std::string furtherOnStick = pathToUtf8(landedIn / "p further.flac");
            const std::string lateKey = analysisLedgerKeyOf(lateOnStick, pathToUtf8(stick.root));
            const std::string furtherKey = analysisLedgerKeyOf(furtherOnStick, pathToUtf8(stick.root));
            // 1200 frames of 1024 at 44.1 kHz: 27.90 s, as the ledger records
            // it, cut to whole ms.
            const double lateSeconds = 1200.0 * static_cast<double>(hand_flac::BlockFrames) / 44100.0;
            const auto unreadableOf = [](const infrastructure::local::AnalysisLedger &ledger, const std::string &key) {
                const auto placed = damagedAudioFromLedgerField(ledger.at(key).damagedAudio);
                assert(placed && placed->unreadableFromSeconds);
                return *placed->unreadableFromSeconds;
            };
            {
                const infrastructure::local::AnalysisLedger recorded = ledgerNow();
                assert(std::abs(unreadableOf(recorded, lateKey) - lateSeconds) < 0.001);
                assert(std::abs(unreadableOf(recorded, furtherKey) - lateSeconds) < 0.001);
            }
            const auto bytesOf = [](const fs::path &file) {
                std::ifstream in(file, std::ios::binary);
                return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            };
            const auto datOf = [&](const std::string &name) {
                for (const auto &track : infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll()) {
                    if (pathToUtf8(pathFromUtf8(track.filePath).filename()) == name) {
                        const std::string dat = track.analysisFile;
                        assert(!dat.empty());
                        const fs::path base = stick.root / pathFromUtf8(dat.substr(1, dat.size() - 4));
                        return bytesOf(fs::path(base).concat("DAT"));
                    }
                }
                assert(false && "the track is in the library");
                return std::string();
            };
            const std::string furtherDatBefore = datOf("p further.flac");
            // Damaged further, earlier, on the stick, its size as it was:
            // it would now decode unreadable from 18.6 s, before the
            // ledger's point.
            const auto furtherSize = fs::file_size(pathFromUtf8(furtherOnStick));
            assert(hand_flac::zeroFromFrame(furtherOnStick, 800));
            assert(fs::file_size(pathFromUtf8(furtherOnStick)) == furtherSize);

            const int readyBeforePartial = reanalysed.count();
            assert(controller.analyseAgain(pioneer, engine, QStringLiteral("Partial")));
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
            assert(reanalysed.count() == readyBeforePartial + 1);
            const QVariantMap partial = controller.lastReanalysis();
            QStringList partialLeft;
            for (const QVariant &line : partial.value("leftAloneTracks").toList()) {
                partialLeft << line.toMap().value("name").toString() + QStringLiteral(": ") + line.toMap().value("why").toString();
            }
            std::cerr << "  partial: analysed " << partial.value("analysed").toInt() << ", left: "
                      << partialLeft.join(QStringLiteral(" | ")).toStdString() << std::endl;
            // The track the ledger records unreadable from the same point
            // (its file as it was) is let through: analysed, named with
            // where, counted. The one damaged further since is left as it
            // was, with the reason said.
            assert(partial.value("analysed").toInt() == 1 && partial.value("leftAlone").toInt() == 1);
            assert(damagedOf(partial)
                   == QStringList{QStringLiteral("p late.flac: audio unreadable from 0:27: analysed up to there")});
            assert(partial.value("damagedNote").toString() == note);
            assert(partialLeft == QStringList{QStringLiteral("p further.flac: audio unreadable from 0:18: left as it was")});
            // Saved: the let-through track's analysis and ledger entry are
            // written anew; the left-alone one's files and entry are as they
            // were.
            assert(session->pendingCount() == 1);
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            const QVariantMap partialSummary = session->lastSummary();
            assert(partialSummary.value("error").toString().isEmpty());
            assert(partialSummary.value("notes").toString().contains(note));
            const infrastructure::local::AnalysisLedger after = ledgerNow();
            assert(std::abs(unreadableOf(after, lateKey) - lateSeconds) < 0.001);
            assert(std::abs(unreadableOf(after, furtherKey) - lateSeconds) < 0.001
                   && "the left-alone track's ledger entry is as the import wrote it");
            assert(datOf("p further.flac") == furtherDatBefore && "its analysis file is as it was");
            std::cout << "case 30d (Analyse again of a track the ledger records unreadable from the same point: let through; "
                         "damaged further since: left as it was) OK\n";
        }
    }

    if (runs(4)) {
        // 31. Tracks that would go onto the stick without a beat grid: one
        //     whose decoder gives nothing the first time it is read (a
        //     decode that stalls), one that changes while it is read (its
        //     analysis says of no file), one of silence (no beat in it),
        //     and one that analyses. The result names the three with the
        //     reason, and whether analysing again can help; the batch's
        //     Analyse again (cancelled once, then run) analyses again the
        //     two it can help and nothing else, both take their analysis
        //     then, and the result says so; the save counts the one still
        //     without. A save while Analyse again runs: said as what
        //     happened.
        assert(session->pendingCount() == 0);
        const fs::path dir = computer / "Unanalysed";
        writeBeatWav(dir / "n beat.wav", 20, 120.0);
        writeBeatWav(dir / "n stalls.wav", 21, 124.0);
        writeBeatWav(dir / "n changes.wav", 22, 118.0);
        writeWav(dir / "n silent.wav", 20 * 44100, 31);
        writeBeatWav(dir / "n stalls again.wav", 23, 122.0);
        writeBeatWav(dir / "n stalls third.wav", 25, 121.0);
        auto calls = std::make_shared<std::map<std::string, int>>();
        auto callsMutex = std::make_shared<std::mutex>();
        // While set, a second read of a file that stalled waits here: the
        // run is cancelled, or the batch saved, meanwhile.
        auto hold = std::make_shared<std::atomic<bool>>(false);
        auto held = std::make_shared<std::atomic<bool>>(false);
        controller.setAnalyserForTesting([calls, callsMutex, hold, held](const std::string &file,
                                                                        const application::CancellationToken &cancel,
                                                                        std::string *whyNot) {
            const std::string name = pathToUtf8(pathFromUtf8(file).filename());
            int call = 0;
            {
                const std::lock_guard<std::mutex> lock(*callsMutex);
                call = ++(*calls)[name];
            }
            const bool stalls = name.rfind("n stalls", 0) == 0;
            if (stalls && call == 1) {
                // The decoder opens and then gives nothing, as a stalled
                // Qt Multimedia decode ends.
                struct GivesNothing : domain::PcmSource
                {
                    int sampleRate() const override { return 44100; }
                    std::size_t read(std::span<float>) override
                    {
                        m_error = "the decoder gave nothing for 10000 ms";
                        return 0;
                    }
                    std::string error() const override { return m_error; }
                    std::string m_error;
                };
                return analyseSourceForImport(
                    file, []() { return std::unique_ptr<domain::PcmSource>(std::make_unique<GivesNothing>()); },
                    cancel, {}, AnalysisMemoryGate::shared(), ImportAnalysisMaxSeconds, whyNot);
            }
            if (stalls && hold->load()) {
                held->store(true);
                holdUntil("Analyse again, in case 31", [&] { return !hold->load(); });
            }
            auto made = analyseForImport(file, cancel, {}, whyNot);
            if (name == "n changes.wav" && call == 1 && made) {
                // Measured otherwise after its last sample than before its
                // first: analyseSourceForImport() gives such an analysis
                // no provenance.
                auto changed = std::make_shared<ImportAnalysis>(*made);
                changed->provenance.reset();
                return std::shared_ptr<const ImportAnalysis>(changed);
            }
            return made;
        });
        const auto linesOf = [](const QVariantMap &outcome) {
            QStringList lines;
            for (const QVariant &line : outcome.value("unanalysedTracks").toList()) {
                const QVariantMap map = line.toMap();
                lines << map.value("name").toString() + QStringLiteral(": ") + map.value("why").toString()
                             + (map.value("againMayHelp").toBool() ? QStringLiteral(" [again]") : QString())
                             + (map.value("againCannotHelp").toString().isEmpty()
                                    ? QString()
                                    : QStringLiteral(" [") + map.value("againCannotHelp").toString() + QStringLiteral("]"));
            }
            lines.sort();
            return lines;
        };
        const QVariantList four{pathToQString(dir / "n beat.wav"), pathToQString(dir / "n stalls.wav"),
                                pathToQString(dir / "n changes.wav"), pathToQString(dir / "n silent.wav")};
        assert(offer(four, QStringLiteral("Unanalysed"), true));
        QVariantMap result = controller.lastResult();
        std::cerr << "  import: " << linesOf(result).join(QStringLiteral(" | ")).toStdString() << std::endl;
        const QStringList named{
            QStringLiteral("n changes.wav: the file changed while it was read [again]"),
            QStringLiteral("n silent.wav: no beat could be found [analysing again cannot help: the whole file was "
                           "read and no beat was found in it]"),
            QStringLiteral("n stalls.wav: the audio stopped coming while it was read [again]")};
        assert(result.value("staged").toInt() == 4 && result.value("analysed").toInt() == 2
               && result.value("withGrid").toInt() == 1 && "the analysis of no file counts as none");
        assert(linesOf(result) == named);
        {
            // The result itself says what it means for the tracks, without a click on "Show them" (#153).
            const QString note = result.value("unanalysedNote").toString();
            std::cerr << "  note: " << note.toStdString() << std::endl;
            assert(note.contains(QStringLiteral("3 tracks are imported without being analysed")));
            assert(note.contains(QStringLiteral("They play, but have no beat grid or waveform there.")));
            assert(note.contains(QStringLiteral("Analyse again may help 2 of them")));
            assert(note.contains(QStringLiteral("the rest")));
        }
        assert((*calls)["n beat.wav"] == 1 && (*calls)["n stalls.wav"] == 1 && (*calls)["n changes.wav"] == 1
               && (*calls)["n silent.wav"] == 1);
        std::cout << "case 31a (the tracks that would go on without a beat grid are named, with why and whether "
                     "analysing again can help; a file that changed while read among them) OK\n";

        // Cancelled while it runs: the batch waits as it was, nothing told.
        int resultsBefore = results.count();
        hold->store(true);
        assert(controller.analyseUnanalysedAgain());
        assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return held->load(); }));
        controller.cancel();
        hold->store(false);
        assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
        held->store(false);
        assert(results.count() == resultsBefore && controller.errorMessage().isEmpty());
        assert(controller.stagedCount() == 4 && session->pendingCount() == 1 + 4 * 2);
        assert(linesOf(controller.lastResult()) == named);
        std::cout << "case 31d (Analyse again cancelled: the batch waits as it was) OK\n";

        // Analyse again, for exactly the tracks it can help.
        for (auto &[name, count] : *calls) {
            count = name == "n stalls.wav" ? 1 : count;
        }
        const std::map<std::string, int> callsBefore = *calls;
        assert(controller.analyseUnanalysedAgain());
        assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
        if (!controller.errorMessage().isEmpty()) {
            std::cerr << controller.errorMessage().toStdString() << "\n";
        }
        assert(results.count() == resultsBefore + 1 && "the result is told again");
        result = controller.lastResult();
        std::cerr << "  again: " << linesOf(result).join(QStringLiteral(" | ")).toStdString() << std::endl;
        assert((*calls)["n beat.wav"] == callsBefore.at("n beat.wav") && "a track that has its grid is not analysed again");
        assert((*calls)["n silent.wav"] == callsBefore.at("n silent.wav") && "nor one analysing again cannot help");
        assert((*calls)["n stalls.wav"] == callsBefore.at("n stalls.wav") + 1
               && (*calls)["n changes.wav"] == callsBefore.at("n changes.wav") + 1);
        assert(result.value("staged").toInt() == 4 && controller.stagedCount() == 4);
        assert(result.value("analysed").toInt() == 4 && result.value("withGrid").toInt() == 3);
        assert(linesOf(result) == QStringList{named[1]});
        // Nothing left that analysing again can help: refused, said.
        assert(!controller.analyseUnanalysedAgain());
        std::cerr << "  refused: " << controller.errorMessage().toStdString() << std::endl;
        assert(controller.errorMessage().contains(QLatin1String("not in how it was read")));
        assert(!controller.busy() && controller.stagedCount() == 4);
        std::cout << "case 31b (Analyse again of the tracks it can help: those two analysed again, both have their "
                     "grid now) OK\n";

        // The save counts the track that went on without a beat grid.
        finished.clear();
        session->save();
        assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
        const QVariantMap summary = session->lastSummary();
        std::cerr << "  notes: " << summary.value("notes").toString().toStdString() << std::endl;
        assert(summary.value("error").toString().isEmpty() && session->pendingCount() == 0);
        assert(summary.value("notes").toString().contains(
            QStringLiteral("One imported track went onto the stick without a beat grid from Seabass's analysis. "
                           "The import named it, with the reason.")));
        assert(!controller.analyseUnanalysedAgain() && "nothing waits: nothing to analyse again");
        std::cout << "case 31c (the save counts the track without a beat grid) OK\n";

        // A save while Analyse again runs: the batch is on the stick as it
        // was, and that is what is said.
        assert(offer(QVariantList{pathToQString(dir / "n stalls again.wav")}, QStringLiteral("Unanalysed"), false));
        assert(controller.stagedCount() == 1 && linesOf(controller.lastResult()).size() == 1);
        resultsBefore = results.count();
        hold->store(true);
        assert(controller.analyseUnanalysedAgain());
        assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return held->load(); }));
        finished.clear();
        session->save();
        assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
        assert(session->lastSummary().value("error").toString().isEmpty() && session->pendingCount() == 0);
        hold->store(false);
        assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
        std::cerr << "  saved meanwhile: " << controller.errorMessage().toStdString() << std::endl;
        assert(results.count() == resultsBefore);
        assert(controller.errorSource() == QLatin1String("reanalysis"));
        assert(controller.errorMessage().contains(QLatin1String("were saved or taken back while they were being analysed again"))
               && !controller.errorMessage().contains(QLatin1String("more was added")));
        assert(controller.stagedCount() == 0 && session->pendingCount() == 0 && "nothing staged again");
        std::cout << "case 31e (a save while Analyse again runs: said as what happened, nothing staged again) OK\n";

        // A save still writing when Analyse again is ready: the save took
        // the tracks as they were, which is said; nothing is left to try.
        assert(offer(QVariantList{pathToQString(dir / "n stalls third.wav")}, QStringLiteral("Unanalysed"), false));
        assert(controller.stagedCount() == 1 && linesOf(controller.lastResult()).size() == 1);
        resultsBefore = results.count();
        held->store(false);  // still set by the case before
        hold->store(true);
        assert(controller.analyseUnanalysedAgain());
        assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return held->load(); }));
        auto saveEntered = std::make_shared<std::atomic<bool>>(false);
        auto saveRelease = std::make_shared<std::atomic<bool>>(false);
        assert(session->stageAll({std::make_shared<HoldingChange>(saveEntered, saveRelease)}));
        finished.clear();
        session->save();
        assert(waitUntil([&] { return saveEntered->load(); }) && "the save writes");
        assert(session->writing());
        hold->store(false);
        assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
        std::cerr << "  still writing: " << controller.errorMessage().toStdString() << std::endl;
        assert(results.count() == resultsBefore && controller.errorSource() == QLatin1String("reanalysis"));
        assert(controller.errorMessage().contains(QLatin1String("the save took the tracks as they were"))
               && !controller.errorMessage().contains(QLatin1String("Try again")));
        saveRelease->store(true);
        assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
        assert(session->lastSummary().value("error").toString().isEmpty() && session->pendingCount() == 0);
        assert(controller.stagedCount() == 0);
        std::cout << "case 31f (a save still writing when Analyse again is ready: said that the save took them as "
                     "they were) OK\n";

        // A save meets a run that still reads the stick. `start` begins the
        // run; its read is held until the save is where `save` says, and
        // then fails or not. Returns what was said.
        enum class Save { None, Writing, Done, WentBack };
        // On Windows a save waits for a read the user asked for (#271,
        // readsHoldUpWrites()), so it would not get as far as these cases
        // need it to while the read is held. They are about what the
        // controller says when the two meet, so the meeting is set up as
        // it is elsewhere.
        seabass::application::PrefetchRegistry::setReadsHoldUpWritesForTesting(false);
        const auto meetSave = [&](const std::function<bool()> &start, Save save, bool readFails) {
            const auto pendingBefore = session->pendingChanges();
            std::atomic<bool> reading{false};
            std::atomic<bool> goOn{false};
            LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
            infrastructure::StickReadSnapshots::instance().forget();
            infrastructure::StickReadSnapshots::copyHookForTesting() = [&reading, &goOn, readFails]() {
                reading.store(true);
                holdUntil("a run's read, until a save has met it", [&] { return goOn.load(); });
                if (readFails) {
                    throw std::runtime_error("the copy failed (test)");
                }
            };
            assert(start());
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return reading.load(); }));
            auto entered = std::make_shared<std::atomic<bool>>(false);
            auto release = std::make_shared<std::atomic<bool>>(save != Save::Writing);
            finished.clear();
            if (save != Save::None) {
                assert(session->stageAll({std::make_shared<HoldingChange>(entered, release, save == Save::WentBack)}));
                session->save();
                assert(waitFor(session, &LibraryEditSession::saveFinished,
                               [&] { return save == Save::Writing ? entered->load() : !finished.isEmpty(); }));
                assert(session->writing() == (save == Save::Writing));
            }
            assert(controller.busy());
            goOn.store(true);
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
            infrastructure::StickReadSnapshots::copyHookForTesting() = nullptr;
            const QString said = controller.errorMessage();
            std::cerr << "  save " << static_cast<int>(save) << (readFails ? ", read failed: " : ", read: ")
                      << said.toStdString() << std::endl;
            // Whatever kind of run it was: each change that waits is one
            // that waited before, or the save's own.
            for (const auto &change : session->pendingChanges()) {
                assert((change->id() == QLatin1String("addcue:test-hold")
                        || std::find(pendingBefore.begin(), pendingBefore.end(), change) != pendingBefore.end())
                       && "nothing was staged");
            }
            release->store(true);
            if (save != Save::None) {
                assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
                assert(session->lastSummary().value("error").toString().isEmpty() == (save != Save::WentBack));
                session->unstageAll({QStringLiteral("addcue:test-hold")});
            }
            return said;
        };
        const QLatin1String couldNotRead("a library that could not be read (onelibrary)");
        // The save that runs, named, and where to cancel it (#371).
        const QLatin1String stillWriting("Not changed: Seabass is saving changes to");

        // Analyse again of the batch that waits.
        int stalled = 0;
        const auto waiting = [&]() {
            const std::string name = "n stalls more " + std::to_string(++stalled) + ".wav";
            writeBeatWav(dir / name, 26 + stalled, 120.0);
            assert(offer(QVariantList{pathToQString(dir / name)}, QStringLiteral("Unanalysed"), false));
            assert(controller.stagedCount() == 1 && linesOf(controller.lastResult()).size() == 1);
        };
        const auto again = [&]() { return controller.analyseUnanalysedAgain(); };
        waiting();
        assert(meetSave(again, Save::None, true).contains(couldNotRead));
        assert(controller.errorSource() == QLatin1String("reanalysis") && controller.stagedCount() == 1);
        assert(meetSave(again, Save::WentBack, true).contains(QLatin1String("not analysed again. Try again.")));
        assert(controller.stagedCount() == 1 && "the batch still waits");
        assert(meetSave(again, Save::Writing, true).contains(QLatin1String("the save took the tracks as they were")));
        assert(controller.stagedCount() == 0);
        waiting();
        assert(meetSave(again, Save::Done, true)
                   .contains(QLatin1String("were saved or taken back while they were being analysed again")));
        assert(controller.stagedCount() == 0);
        std::cout << "case 31h (a save makes Analyse again's read of the stick fail: the save is said; without one, "
                     "the read) OK\n";

        // An import, with nothing waiting and with a batch it joins.
        writeBeatWav(dir / "n met.wav", 40, 118.0);
        const auto import = [&]() {
            return controller.importFiles(pioneer, engine, QVariantList{pathToQString(dir / "n met.wav")},
                                          QStringLiteral("Unanalysed"), false);
        };
        assert(meetSave(import, Save::None, true).contains(couldNotRead));
        assert(meetSave(import, Save::Writing, true).startsWith(stillWriting));
        assert(meetSave(import, Save::Done, true).contains(QLatin1String("Offer them again")));
        assert(meetSave(import, Save::Done, false).contains(QLatin1String("Offer them again")));
        assert(controller.stagedCount() == 0 && session->pendingCount() == 0);
        waiting();
        assert(meetSave(import, Save::None, true).contains(couldNotRead));
        assert(meetSave(import, Save::WentBack, false).contains(QLatin1String("Offer them again")));
        assert(controller.stagedCount() == 1 && "the batch still waits");
        assert(meetSave(import, Save::Writing, true).startsWith(stillWriting));
        assert(controller.stagedCount() == 0);
        waiting();
        assert(meetSave(import, Save::Done, true).contains(QLatin1String("The import that was waiting changed")));
        assert(controller.stagedCount() == 0);
        std::cout << "case 31i (an import that read the stick during a save: not staged, the save is said) OK\n";

        // Analyse again of tracks on the stick.
        const auto onStick = [&]() { return controller.analyseAgain(pioneer, engine, QStringLiteral("Unanalysed")); };
        assert(meetSave(onStick, Save::None, true).contains(couldNotRead));
        assert(meetSave(onStick, Save::Writing, true).startsWith(stillWriting));
        assert(meetSave(onStick, Save::Done, true).contains(QLatin1String("not analysed again. Try again.")));
        assert(meetSave(onStick, Save::Done, false).contains(QLatin1String("not analysed again. Try again.")));
        assert(session->pendingCount() == 0 && controller.reanalysisCount(QStringLiteral("Unanalysed")) == 0);
        // A save during the analysis itself costs nothing: the stick had
        // been read.
        held->store(false);
        hold->store(true);
        assert(onStick());
        assert(waitFor(&controller, &TrackImportController::progressChanged,
                       [&] { return held->load() && controller.progressStep() == QLatin1String("analysis"); }));
        assert(session->stageAll({std::make_shared<HoldingChange>(std::make_shared<std::atomic<bool>>(false),
                                                                  std::make_shared<std::atomic<bool>>(true))}));
        finished.clear();
        session->save();
        assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
        assert(controller.busy());
        hold->store(false);
        assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
        assert(controller.errorMessage().isEmpty() && controller.reanalysisCount(QStringLiteral("Unanalysed")) > 0);
        controller.dropReanalysis(QStringLiteral("Unanalysed"));
        assert(session->pendingCount() == 0);
        std::cout << "case 31j (Analyse again on the stick, met by a save: not staged while it read, staged once it analysed) OK\n";

        // 31k. The same, but the save still writes when the analysis is
        //      ready: the session refuses the stage. Nobody asked for it
        //      just then, so no dialog (writeRefused); the controller says
        //      it, in the session's words and nothing else.
        {
            assert(session->pendingCount() == 0);
            held->store(false);
            hold->store(true);
            assert(onStick());
            assert(waitFor(&controller, &TrackImportController::progressChanged,
                           [&] { return held->load() && controller.progressStep() == QLatin1String("analysis"); }));
            auto saveEntered = std::make_shared<std::atomic<bool>>(false);
            auto saveRelease = std::make_shared<std::atomic<bool>>(false);
            assert(session->stageAll({std::make_shared<HoldingChange>(saveEntered, saveRelease)}));
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::stateChanged, [&] { return saveEntered->load(); }));
            assert(session->writing() && controller.busy());
            QSignalSpy refusedQuietly(session, &LibraryEditSession::writeRefused);
            hold->store(false);
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
            std::cerr << "  refused while writing: " << controller.errorMessage().toStdString() << " ("
                      << refusedQuietly.count() << " writeRefused)" << std::endl;
            assert(refusedQuietly.count() == 0 && "no dialog for a stage nobody asked for");
            assert(controller.errorMessage() == session->writeRefusalText()
                   && "said once, in the session's words, not also as could not be staged");
            assert(controller.reanalysisCount(QStringLiteral("Unanalysed")) == 0);
            saveRelease->store(true);
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            session->unstageAll({QStringLiteral("addcue:test-hold")});
            assert(session->pendingCount() == 0);
            std::cout << "case 31k (Analyse again ready while a save writes: refused quietly, said once) OK\n";
        }
        controller.setAnalyserForTesting(nullptr);

        // A file replaced on the computer after it was analysed: the save
        // leaves its analysis out and counts it apart, as nothing named it.
        writeBeatWav(dir / "n replaced.wav", 24, 126.0);
        assert(offer(QVariantList{pathToQString(dir / "n replaced.wav")}, QStringLiteral("Unanalysed"), false));
        assert(controller.lastResult().value("withGrid").toInt() == 1 && linesOf(controller.lastResult()).isEmpty());
        fs::last_write_time(dir / "n replaced.wav", fs::last_write_time(dir / "n replaced.wav") + std::chrono::seconds(100));
        finished.clear();
        session->save();
        assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
        const QVariantMap replacedSummary = session->lastSummary();
        std::cerr << "  notes: " << replacedSummary.value("notes").toString().toStdString() << std::endl;
        assert(replacedSummary.value("error").toString().isEmpty() && session->pendingCount() == 0);
        assert(replacedSummary.value("notes").toString().contains(
            QStringLiteral("One imported track went onto the stick without its analysis: its file was changed on the "
                           "computer after it was analysed.")));
        assert(!replacedSummary.value("notes").toString().contains(QLatin1String("The import named")));
        std::cout << "case 31g (a file replaced after its analysis: counted apart in the save) OK\n";
    }

    // 32. Analyse again and the grid a track has now, which its cues are
    //     carried from. On a stick with only an Engine library: the grid is
    //     read before the analysis, so an m.db locked while the audio is
    //     analysed costs the cues nothing (32a); a grid that cannot be read
    //     leaves a track with cues out, named, and not one without (32b).
    //     The same for a rekordbox .DAT (32c).
    if (runs(4) || runs(5)) {
        const std::vector<double> aMinor{110.0, 130.81, 164.81, 220.0, 261.63, 329.63};
        const fs::path dir = computer / "Old grids";
        const QString unreadable = QStringLiteral("the beat grid its cue points were set on could not be read.");
        const auto saveOf = [&](LibraryEditSession *on) {
            QSignalSpy done(on, &LibraryEditSession::saveFinished);
            on->save();
            assert(waitFor(on, &LibraryEditSession::saveFinished, [&] { return !done.isEmpty(); }));
            assert(on->lastSummary().value("error").toString().isEmpty() && on->pendingCount() == 0);
        };
        const auto rowOf = [](const std::vector<domain::Track> &rows, const std::string &name) {
            for (const domain::Track &track : rows) {
                if (pathToUtf8(pathFromUtf8(track.filePath).filename()) == name) {
                    return track;
                }
            }
            assert(false && "the track is in the library");
            return domain::Track{};
        };
        const auto leftOf = [](const TrackImportController &of) {
            QStringList lines;
            for (const QVariant &line : of.lastReanalysis().value("leftAloneTracks").toList()) {
                lines << line.toMap().value("name").toString() + QStringLiteral(": ") + line.toMap().value("why").toString();
            }
            lines.sort();
            return lines;
        };
        const auto stageHotCue = [&](LibraryEditSession *on, const QString &path, const domain::Track &row, double ms) {
            assert(on->stage(std::make_unique<AddCueChange>(QStringLiteral("engine"), path, QString::fromStdString(row.sourceId),
                                                            ms, QStringLiteral("hot"), 1, QStringLiteral("#00FF00"), QString(),
                                                            false, 0.0, QStringLiteral("o"))));
        };
        if (runs(4)) {
            const testing::EngineChangeStick alone = testing::makeEngineChangeStick(fixture, "track_import_controller_engine_only");
            fs::remove_all(alone.pioneer);
            LibraryEditSession *aloneSession = registry->sessionFor(registry->libraryIdForPath(alone.enginePath()));
            assert(aloneSession && aloneSession != session);
            TrackImportController grids;
            grids.setExperimentalEnabled(true);
            // While set, the analysis waits before it reads the audio.
            auto hold = std::make_shared<std::atomic<bool>>(false);
            auto held = std::make_shared<std::atomic<bool>>(false);
            grids.setAnalyserForTesting([hold, held](const std::string &file, const application::CancellationToken &cancel,
                                                     std::string *whyNot) {
                held->store(true);
                holdUntil("case 32a's analysis", [&] { return !hold->load(); });
                return analyseForImport(file, cancel, {}, whyNot);
            });
            writeBeatChordWav(dir / "o cued.wav", 30, 120.0, aMinor);
            writeBeatChordWav(dir / "o plain.wav", 31, 120.0, aMinor);
            assert(grids.importFiles(QString(), alone.enginePath(),
                                     QVariantList{pathToQString(dir / "o cued.wav"), pathToQString(dir / "o plain.wav")},
                                     QStringLiteral("Old Grids"), true));
            assert(waitFor(&grids, &TrackImportController::busyChanged, [&] { return !grids.busy(); }));
            std::cerr << "  import: " << grids.errorMessage().toStdString() << std::endl;
            assert(grids.stagedCount() == 2);
            saveOf(aloneSession);
            const auto rows = [&]() { return infrastructure::engine::LibdjinteropEngineReader(alone.engineUtf8()).readAll(); };
            const domain::Track cued = rowOf(rows(), "o cued.wav");
            const domain::Track plain = rowOf(rows(), "o plain.wav");
            const auto grid = infrastructure::engine::readBeatGrid(alone.engineUtf8(), cued.sourceId);
            assert(grid.size() > 20);
            stageHotCue(aloneSession, alone.enginePath(), cued, grid[8].timeMs);
            saveOf(aloneSession);
            // The same music 40 ms later.
            writeBeatChordWav(pathFromUtf8(cued.filePath), 30, 120.0, aMinor, 0.29);
            writeBeatChordWav(pathFromUtf8(plain.filePath), 31, 120.0, aMinor, 0.29);

            held->store(false);
            hold->store(true);
            assert(grids.analyseAgain(QString(), alone.enginePath(), QStringLiteral("Old Grids")));
            assert(waitFor(&grids, &TrackImportController::progressChanged, [&] { return held->load(); }));
            sqlite3 *writer = nullptr;
            assert(sqlite3_open_v2(alone.db.c_str(), &writer, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
            assert(sqlite3_exec(writer, "BEGIN EXCLUSIVE", nullptr, nullptr, nullptr) == SQLITE_OK);
            hold->store(false);
            assert(waitFor(&grids, &TrackImportController::busyChanged, [&] { return !grids.busy(); }));
            sqlite3_exec(writer, "ROLLBACK", nullptr, nullptr, nullptr);
            sqlite3_close(writer);
            std::cerr << "  m.db locked during the analysis: " << grids.lastReanalysis().value("analysed").toInt()
                      << " analysed, " << grids.lastReanalysis().value("cuesToMove").toInt() << " cues to move, left: "
                      << leftOf(grids).join(QStringLiteral(" | ")).toStdString() << std::endl;
            assert(grids.lastReanalysis().value("analysed").toInt() == 2 && leftOf(grids).isEmpty());
            assert(grids.lastReanalysis().value("cuesToMove").toInt() == 1 && "the old grid was read before the analysis");
            grids.dropReanalysis(QStringLiteral("Old Grids"));
            std::cout << "case 32a (m.db locked while the audio is analysed: the cues still have their old grid) OK\n";

            assert(testing::sqlExec(alone.db, "UPDATE PerformanceData SET beatData = x'0000100078DA0102' WHERE trackId IN ("
                                                  + cued.sourceId + ", " + plain.sourceId + ")"));
            LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(alone.root));
            assert(grids.analyseAgain(QString(), alone.enginePath(), QStringLiteral("Old Grids")));
            assert(waitFor(&grids, &TrackImportController::busyChanged, [&] { return !grids.busy(); }));
            std::cerr << "  beatData damaged: " << grids.lastReanalysis().value("analysed").toInt() << " analysed, left: "
                      << leftOf(grids).join(QStringLiteral(" | ")).toStdString() << std::endl;
            assert(leftOf(grids) == QStringList{QStringLiteral("o cued.wav: ") + unreadable});
            assert(grids.lastReanalysis().value("analysed").toInt() == 1 && "one without cues has none to leave behind");
            grids.dropReanalysis(QStringLiteral("Old Grids"));
            std::cout << "case 32b (Engine's grid damaged: the track with a cue left out and named, the one without "
                         "analysed) OK\n";
        }
        if (runs(4)) {
            writeBeatChordWav(dir / "o dat.wav", 32, 120.0, aMinor);
            assert(session->pendingCount() == 0);
            assert(offer(QVariantList{pathToQString(dir / "o dat.wav")}, QStringLiteral("Old Dat"), true));
            saveOf(session);
            const domain::Track row =
                rowOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll(), "o dat.wav");
            const domain::Track engineRow =
                rowOf(infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()).readAll(), "o dat.wav");
            const auto grid = infrastructure::engine::readBeatGrid(stick.engineUtf8(), engineRow.sourceId);
            assert(grid.size() > 20);
            // A cue only Engine holds: rekordbox's own count as none.
            stageHotCue(session, engine, engineRow, grid[8].timeMs);
            saveOf(session);
            writeBeatChordWav(pathFromUtf8(row.filePath), 32, 120.0, aMinor, 0.29);
            const fs::path dat = stick.root / pathFromUtf8(row.analysisFile.substr(1));
            std::ifstream in(dat, std::ios::binary);
            const std::string was{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
            in.close();
            const std::size_t pqtz = was.find("PQTZ");
            assert(pqtz != std::string::npos);
            std::string tooMany = was;  // more beats than the section holds
            tooMany.replace(pqtz + 20, 4, "\x7f\xff\xff\xff");
            std::string none = was;  // a grid of no beats: read, and empty
            none.replace(pqtz + 20, 4, std::string(4, '\0'));
            for (const auto &[what, bytes, toMove] : {std::tuple{"a beat count beyond its section", tooMany, 1},
                                                    std::tuple{"not an analysis file", std::string("not one"), 1},
                                                    std::tuple{"no beats", none, 1}, std::tuple{"as it was", was, 0}}) {
                std::ofstream(dat, std::ios::binary | std::ios::trunc) << bytes;
                LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
                assert(controller.analyseAgain(pioneer, engine, QStringLiteral("Old Dat")));
                assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
                std::cerr << "  .DAT, " << what << ": " << controller.lastReanalysis().value("analysed").toInt()
                          << " analysed, left: " << leftOf(controller).join(QStringLiteral(" | ")).toStdString() << " "
                          << controller.errorMessage().toStdString() << std::endl;
                // #362: a damaged .DAT is made new by the save, and the cue
                // goes along from Engine's grid, the one it was set on.
                assert(controller.lastReanalysis().value("analysed").toInt() == 1 && leftOf(controller).isEmpty());
                assert(toMove == 0 || controller.lastReanalysis().value("cuesToMove").toInt() == toMove);
                if (std::string(what) == "no beats") {
                    // A .DAT that is read and empty has no grid for the cue
                    // to sit on: Engine's is the one it was set on, and the
                    // cue goes to the new grid with it.
                    controller.setMoveCuesForAll(true);
                    saveOf(session);
                    const domain::Track moved =
                        rowOf(infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()).readAll(), "o dat.wav");
                    double hotAt = -1.0;
                    for (const auto &cue : moved.cues) {
                        if (cue.kind == domain::CuePoint::Kind::Hot && !cue.isLoop) {
                            hotAt = cue.positionMs;
                        }
                    }
                    std::cerr << "  .DAT, no beats: the hot cue was at " << grid[8].timeMs << ", is at " << hotAt << std::endl;
                    assert(std::abs(hotAt - (grid[8].timeMs + 40.0)) < 4.0);
                }
                controller.dropReanalysis(QStringLiteral("Old Dat"));
            }
            assert(session->pendingCount() == 0);
            std::cout << "case 32c (a .DAT whose grid is damaged, or with no beats: analysed, and "
                         "its cue goes to the new grid from Engine's) OK\n";
        }
        if (runs(4)) {
            // 32d. The .EXT gone: the .DAT's own cues are not read, so a
            //      damaged grid there may be one cues sit on. Analysed all
            //      the same, as the save makes both files new (#362).
            writeBeatChordWav(dir / "o ext.wav", 33, 120.0, aMinor);
            assert(session->pendingCount() == 0);
            assert(offer(QVariantList{pathToQString(dir / "o ext.wav")}, QStringLiteral("Old Ext"), true));
            saveOf(session);
            const domain::Track row =
                rowOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll(), "o ext.wav");
            const fs::path dat = stick.root / pathFromUtf8(row.analysisFile.substr(1));
            const fs::path ext = fs::path(dat).replace_extension("EXT");
            assert(fs::is_regular_file(ext));
            fs::remove(ext);
            std::ifstream datIn(dat, std::ios::binary);
            const std::string datBytes{std::istreambuf_iterator<char>(datIn), std::istreambuf_iterator<char>()};
            datIn.close();
            for (const bool gridReadable : {true, false}) {
                std::ofstream(dat, std::ios::binary | std::ios::trunc) << (gridReadable ? datBytes : std::string("not one"));
                LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
                assert(controller.analyseAgain(pioneer, engine, QStringLiteral("Old Ext")));
                assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
                std::cerr << "  .EXT gone, .DAT " << (gridReadable ? "readable" : "damaged") << ": "
                          << controller.lastReanalysis().value("analysed").toInt() << " analysed, left: "
                          << leftOf(controller).join(QStringLiteral(" | ")).toStdString() << std::endl;
                assert(controller.lastReanalysis().value("analysed").toInt() == 1 && leftOf(controller).isEmpty());
                controller.dropReanalysis(QStringLiteral("Old Ext"));
            }
            assert(session->pendingCount() == 0);
            std::cout << "case 32d (the .EXT gone, the .DAT sound or damaged: analysed) OK\n";
        }
        if (runs(4)) {
            // 32e. Analysis files lost or damaged, each track analysed again
            //      and saved, with the same music 40 ms later and a hot cue
            //      in Engine. The cue goes to the new grid, or the track is
            //      left out by name with every library as it was.
            const QString cuesUnreadExport =
                QStringLiteral("its analysis file is missing. ") + exportFromRekordboxAgainBringsThemBack();
            const QString engineDamagedAndMissing =
                QStringLiteral("its cue points could not be read, and its analysis file is missing. ")
                + exportFromRekordboxAgainBringsThemBack();
            const QString cuesUnreadRestore =
                QStringLiteral("its cue points could not be read. ") + restoreMetadataBringsCuesBack();
            const auto bytesAt = [](const fs::path &file) {
                std::ifstream in(file, std::ios::binary);
                return std::string{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
            };
            const auto put = [](const fs::path &file, const std::string &bytes) {
                std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
            };
            const auto engineRowOf = [&](const std::string &name) {
                return rowOf(infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()).readAll(), name);
            };
            struct Files
            {
                fs::path dat;
                fs::path ext;
                std::string datWithoutCue;
                domain::Track row;
                std::string engineId;
            };
            struct Lost
            {
                const char *what;
                bool rekordboxCue;
                std::function<void(const Files &)> lose;
                QString left;  // why it is left out; empty: its cue moves
                double offEngineBeat = 0.0;
                bool engineCue = true;
                bool stays = false;  // analysed, its cue where it was
            };
            const auto withCount = [&](const fs::path &dat, const std::string &count) {
                std::string bytes = bytesAt(dat);
                bytes.replace(bytes.find("PQTZ") + 20, 4, count);
                return bytes;
            };
            const std::vector<Lost> losses{
                {"the .DAT gone", false, [](const Files &f) { fs::remove(f.dat); }, QString()},
                // #288: the .DAT gone, the same hot cue in the .EXT and in
                // Engine: the .DAT is made again (#362), and the cue goes
                // to the new grid in every library.
                {"the .DAT gone, the same hot cue in the .EXT and in Engine", true,
                 [](const Files &f) { fs::remove(f.dat); }, QString()},
                // OneLibrary names a set of its own, whose grid is 10 ms
                // later than Engine's, and the cue is on that one: off
                // Engine's beat, where it would stay.
                {"the first of two .DATs gone", false,
                 [&](const Files &f) {
                     const fs::path folder = stick.root / "PIONEER" / "USBANLZ" / "P07E" / "0000BBBB";
                     fs::create_directories(folder);
                     fs::copy_file(f.ext, folder / "ANLZ0000.EXT");
                     std::string bytes = bytesAt(f.dat);
                     const std::size_t pqtz = bytes.find("PQTZ");
                     const auto u32 = [&bytes](std::size_t at) {
                         std::uint32_t value = 0;
                         for (std::size_t i = 0; i < 4; ++i) {
                             value = (value << 8) | static_cast<unsigned char>(bytes.at(at + i));
                         }
                         return value;
                     };
                     const std::uint32_t beats = u32(pqtz + 20);
                     for (std::uint32_t beat = 0; beat < beats; ++beat) {
                         const std::size_t at = pqtz + 24 + beat * 8 + 4;
                         const std::uint32_t later = u32(at) + 10;
                         for (std::size_t i = 0; i < 4; ++i) {
                             bytes.at(at + i) = static_cast<char>((later >> (24 - 8 * i)) & 0xff);
                         }
                     }
                     put(folder / "ANLZ0000.DAT", bytes);
                     fs::remove(f.dat);
                     const std::string db = pathToUtf8(stick.pioneer / "rekordbox" / "exportLibrary.db");
                     infrastructure::onelibrary::SqlCipherLibrary lib;
                     infrastructure::onelibrary::SqlCipherDb raw(lib, db, false);
                     raw.exec(infrastructure::onelibrary::oneLibraryKeyPragma(db));
                     raw.exec("UPDATE content SET analysisDataFilePath = '/PIONEER/USBANLZ/P07E/0000BBBB/ANLZ0000.DAT' "
                              "WHERE analysisDataFilePath = '" + f.row.analysisFile + "';");
                 },
                 QString(), 10.0},
                {"a .DAT of one beat", false,
                 [&](const Files &f) { put(f.dat, withCount(f.dat, std::string("\0\0\0\x01", 4))); }, QString()},
                {"no beats, and a wrong header length", false,
                 [&](const Files &f) {
                     std::string bytes = withCount(f.dat, std::string(4, '\0'));
                     bytes.at(bytes.find("PQTZ") + 7) = 8;
                     put(f.dat, bytes);
                 },
                 QString()},
                {"the .EXT gone, the .DAT's lists empty", false, [](const Files &f) { fs::remove(f.ext); }, QString()},
                {"the .EXT gone, no cue anywhere", false, [](const Files &f) { fs::remove(f.ext); }, QString(), 0.0, false},
                {"the .EXT gone, a cue in the .DAT", true, [](const Files &f) { fs::remove(f.ext); }, cuesUnreadExport},
                {"the .EXT gone, a cue in OneLibrary's table", true,
                 [&](const Files &f) {
                     fs::remove(f.ext);
                     put(f.dat, f.datWithoutCue);
                 },
                 cuesUnreadExport},
                {"rekordbox's cue list damaged", true,
                 [&](const Files &f) {
                     std::string bytes = bytesAt(f.ext);
                     const std::size_t entry = bytes.find("PCP2");
                     assert(entry != std::string::npos);
                     bytes.replace(entry, 4, "XXXX");
                     put(f.ext, bytes);
                 },
                 QString(), 0.0, true, true},
                // #288 follow-up 2: rekordbox's cue list damaged and
                // OneLibrary's analysis file gone: both made new (#362).
                {"rekordbox's cue list damaged, OneLibrary's file gone", true,
                 [&](const Files &f) {
                     std::string bytes = bytesAt(f.ext);
                     const std::size_t entry = bytes.find("PCP2");
                     assert(entry != std::string::npos);
                     bytes.replace(entry, 4, "XXXX");
                     put(f.ext, bytes);
                     const std::string db = pathToUtf8(stick.pioneer / "rekordbox" / "exportLibrary.db");
                     infrastructure::onelibrary::SqlCipherLibrary lib;
                     infrastructure::onelibrary::SqlCipherDb raw(lib, db, false);
                     raw.exec(infrastructure::onelibrary::oneLibraryKeyPragma(db));
                     raw.exec("UPDATE content SET analysisDataFilePath = '/PIONEER/USBANLZ/P07E/0000CCCC/ANLZ0000.DAT' "
                              "WHERE analysisDataFilePath = '" + f.row.analysisFile + "';");
                 },
                 QString(), 0.0, true, true},
                // #288 follow-up: Engine's own loop list damaged and the
                // .EXT gone: the export hint still says what helps.
                {"the .EXT gone, Engine's loop list damaged", true,
                 [&](const Files &f) {
                     fs::remove(f.ext);
                     assert(testing::sqlExec(pathToUtf8(stick.engine / "Database2" / "m.db"),
                                             "UPDATE PerformanceData SET loops = X'00' WHERE trackId = " + f.engineId));
                 },
                 engineDamagedAndMissing},
                // Something is there, so it is not called missing (#296).
                {"an .EXT that cannot be read", false,
                 [](const Files &f) {
                     fs::remove(f.ext);
                     fs::create_directory(f.ext);
                 },
                 cuesUnreadRestore},
            };
            QStringList wrong;
            int number = 0;
            for (const Lost &loss : losses) {
                const std::string name = "o lost " + std::to_string(++number) + ".wav";
                const QString playlist = QStringLiteral("Lost %1").arg(number);
                // Every file the same 24 s: they are told apart by name,
                // and no check below reads a duration or a hash of the
                // audio (the import's only hash is of a cover's bytes).
                writeBeatChordWav(dir / name, 24, 120.0, aMinor);
                assert(offer(QVariantList{pathToQString(dir / name)}, playlist, true));
                saveOf(session);
                Files files;
                files.row = rowOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll(), name);
                files.dat = stick.root / pathFromUtf8(files.row.analysisFile.substr(1));
                files.ext = fs::path(files.dat).replace_extension("EXT");
                files.datWithoutCue = bytesAt(files.dat);
                const domain::Track engineRow = engineRowOf(name);
                files.engineId = engineRow.sourceId;
                const auto grid = infrastructure::engine::readBeatGrid(stick.engineUtf8(), engineRow.sourceId);
                assert(grid.size() > 20);
                const double cueAt = grid[8].timeMs + loss.offEngineBeat;
                if (loss.engineCue) {
                    stageHotCue(session, engine, engineRow, cueAt);
                    saveOf(session);
                }
                if (loss.rekordboxCue) {
                    assert(session->stage(std::make_unique<AddCueChange>(
                        QStringLiteral("rekordbox"), pioneer, QString::fromStdString(files.row.sourceId), cueAt,
                        QStringLiteral("hot"), 1, QStringLiteral("#00FF00"), QString(), false, 0.0, QStringLiteral("o"))));
                    saveOf(session);
                    assert(bytesAt(files.dat) != files.datWithoutCue);
                }
                writeBeatChordWav(pathFromUtf8(files.row.filePath), 24, 120.0, aMinor, 0.29);
                loss.lose(files);
                const std::string datBefore = bytesAt(files.dat);
                LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
                assert(controller.analyseAgain(pioneer, engine, playlist));
                assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
                const QStringList left = leftOf(controller);
                if (session->pendingCount() > 0) {
                    controller.setMoveCuesForAll(true);
                    saveOf(session);
                }
                double movedBy = -1.0;
                for (const auto &cue : engineRowOf(name).cues) {
                    if (cue.kind == domain::CuePoint::Kind::Hot && !cue.isLoop) {
                        movedBy = cue.positionMs - cueAt;
                    }
                }
                const double gridBy =
                    infrastructure::engine::readBeatGrid(stick.engineUtf8(), engineRow.sourceId).at(8).timeMs - grid[8].timeMs;
                std::cerr << "  " << loss.what << ": the cue moved by " << movedBy << ", Engine's grid by " << gridBy
                          << ", left: " << left.join(QStringLiteral(" | ")).toStdString() << std::endl;
                const bool asWanted =
                    loss.left.isEmpty()
                        ? left.isEmpty() && std::abs(gridBy - 40.0) < 4.0
                              && (!loss.engineCue || std::abs(movedBy - (loss.stays ? 0.0 : 40.0 - loss.offEngineBeat)) < 4.0)
                        : left == QStringList{QString::fromStdString(name) + QStringLiteral(": ") + loss.left}
                              && std::abs(gridBy) < 0.01 && std::abs(movedBy) < 1.0 && bytesAt(files.dat) == datBefore;
                if (!asWanted) {
                    wrong << QString::fromLatin1(loss.what);
                }
            }
            std::cerr << "  32e, wrong: " << wrong.join(QStringLiteral(" | ")).toStdString() << std::endl;
            assert(wrong.isEmpty());
            std::cout << "case 32e (analysis files lost or damaged: the cue goes to the new grid, or the track is left out "
                         "and named) OK\n";
        }
        if (runs(5)) {
            // 32f. #362: Analyse again and a save with analysis files that
            //      are damaged or gone, in every way and in each of the
            //      three. Each is a sound file with the new grid afterwards,
            //      every cue is where it was, in the newer lists and the
            //      older ones, from what is left of them, else from
            //      OneLibrary's cue table, and only where neither can be
            //      asked from Engine's pads; the summary
            //      names the track only where some may be gone. Undo puts
            //      the damaged bytes back, and takes away what was not there.
            using infrastructure::rekordbox::AnlzFile;
            const auto bytesAt = [](const fs::path &file) -> std::optional<std::string> {
                if (!fs::exists(file)) {
                    return std::nullopt;
                }
                std::ifstream in(file, std::ios::binary);
                return std::string{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
            };
            const auto put = [](const fs::path &file, const std::string &bytes) {
                std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
            };
            using Three = std::array<fs::path, 3>;  // .DAT, .EXT, .2EX
            const auto cutShort = [&](const fs::path &file, const char *at) {
                const std::string bytes = *bytesAt(file);
                const std::size_t where = bytes.find(at);
                assert(where != std::string::npos);
                put(file, bytes.substr(0, where + 10));
            };
            const auto oneLibrary = [&](const std::string &sql) {
                const std::string db = pathToUtf8(stick.pioneer / "rekordbox" / "exportLibrary.db");
                infrastructure::onelibrary::SqlCipherLibrary lib;
                infrastructure::onelibrary::SqlCipherDb raw(lib, db, false);
                raw.exec(infrastructure::onelibrary::oneLibraryKeyPragma(db));
                raw.exec(sql);
            };
            struct Damage
            {
                const char *what;
                std::function<void(const Three &, const domain::Track &)> harm;
                enum Cues { All, Pads, None } cues = All;
                bool named = false;
                // Its files give no bytes: asked first, then set aside.
                bool unread = false;
            };
            const auto emptyTable = [&](const domain::Track &row) {
                oneLibrary("DELETE FROM cue WHERE content_id IN (SELECT content_id FROM content WHERE "
                           "analysisDataFilePath = '" + row.analysisFile + "');");
            };
            const auto unlisted = [&](const domain::Track &row) {
                oneLibrary("DELETE FROM content WHERE analysisDataFilePath = '" + row.analysisFile + "';");
            };
            const std::vector<Damage> damages{
                {"a grid that counts more beats than it has",
                 [&](const Three &f, const domain::Track &) {
                     std::string bytes = *bytesAt(f[0]);
                     bytes.replace(bytes.find("PQTZ") + 20, 4, std::string("\x00\xff\xff\xff", 4));
                     put(f[0], bytes);
                 }},
                {"an empty .DAT", [&](const Three &f, const domain::Track &) { put(f[0], ""); }},
                {"an empty .EXT", [&](const Three &f, const domain::Track &) { put(f[1], ""); }},
                {"an empty .2EX", [&](const Three &f, const domain::Track &) { put(f[2], ""); }},
                {"a .DAT cut short in its grid", [&](const Three &f, const domain::Track &) { cutShort(f[0], "PQTZ"); }},
                {"a .DAT cut short in its cues", [&](const Three &f, const domain::Track &) { cutShort(f[0], "PCPT"); }},
                {"an .EXT cut short in its cues", [&](const Three &f, const domain::Track &) { cutShort(f[1], "PCP2"); }},
                {"a .2EX cut short", [&](const Three &f, const domain::Track &) { cutShort(f[2], "PWV7"); }},
                {"a broken list in the .DAT",
                 [&](const Three &f, const domain::Track &) {
                     std::string bytes = *bytesAt(f[0]);
                     bytes.replace(bytes.find("PCPT"), 4, "XXXX");
                     put(f[0], bytes);
                 }},
                {"no file at all", [&](const Three &f, const domain::Track &) { fs::remove_all(f[0].parent_path()); }},
                {"every file rubbish",
                 [&](const Three &f, const domain::Track &) {
                     for (const fs::path &file : f) {
                         put(file, "not one");
                     }
                 }},
                {"every file rubbish, no row in OneLibrary",
                 [&](const Three &f, const domain::Track &row) {
                     unlisted(row);
                     for (const fs::path &file : f) {
                         put(file, "not one");
                     }
                 },
                 Damage::Pads, true},
                {"every file rubbish, OneLibrary's table empty",
                 [&](const Three &f, const domain::Track &row) {
                     emptyTable(row);
                     for (const fs::path &file : f) {
                         put(file, "not one");
                     }
                 },
                 Damage::None, true},
                {"files that cannot be read",
                 [&](const Three &f, const domain::Track &) {
                     for (const fs::path &file : f) {
                         put(file, "not one");
                     }
                 },
                 Damage::All, false, true},
                {"files that cannot be read, OneLibrary's table empty",
                 [&](const Three &f, const domain::Track &row) {
                     emptyTable(row);
                     for (const fs::path &file : f) {
                         put(file, "not one");
                     }
                 },
                 Damage::None, true, true},
            };
            QStringList wrong;
            std::pair<QString, Three> earlier;
            int number = 0;
            for (const Damage &damage : damages) {
                const std::string name = "o harm " + std::to_string(++number) + ".wav";
                const QString playlist = QStringLiteral("Harm %1").arg(number);
                // Every file the same 24 s: they are told apart by name,
                // and no check below reads a duration or a hash of the
                // audio (the import's only hash is of a cover's bytes).
                writeBeatChordWav(dir / name, 24, 120.0, aMinor);
                assert(offer(QVariantList{pathToQString(dir / name)}, playlist, true));
                saveOf(session);
                const auto rekordboxRow = [&]() {
                    return rowOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll(), name);
                };
                const auto engineRow = [&]() {
                    return rowOf(infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()).readAll(), name);
                };
                const domain::Track row = rekordboxRow();
                const domain::Track inEngine = engineRow();
                const auto cue = [&](const QString &format, const QString &library, const domain::Track &of, double at,
                                     const char *kind, int pad) {
                    assert(session->stage(std::make_unique<AddCueChange>(
                        format, library, QString::fromStdString(of.sourceId), at, QString::fromLatin1(kind), pad,
                        QStringLiteral("#00FF00"), QStringLiteral("drop"), false, 0.0, QStringLiteral("o"))));
                };
                for (const auto &[kind, pad, at] : {std::tuple{"hot", 1, 4000.0}, std::tuple{"hot", 5, 9000.0},
                                                    std::tuple{"memory", 0, 14000.0}}) {
                    cue(QStringLiteral("rekordbox"), pioneer, row, at, kind, pad);
                    if (pad > 0) {
                        cue(QStringLiteral("engine"), engine, inEngine, at, kind, pad);
                    }
                }
                saveOf(session);
                Three files;
                files[0] = stick.root / pathFromUtf8(row.analysisFile.substr(1));
                files[1] = fs::path(files[0]).replace_extension("EXT");
                files[2] = fs::path(files[0]).replace_extension("2EX");
                writeBeatChordWav(pathFromUtf8(row.filePath), 24, 120.0, aMinor, 0.29);
                damage.harm(files, row);
                std::array<std::optional<std::string>, 3> harmed;
                for (std::size_t i = 0; i < files.size(); ++i) {
                    harmed[i] = bytesAt(files[i]);
                }
                LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
                const auto cannotBeRead = [&]() {
                    infrastructure::readStopsAtForTesting() =
                        [](const std::string &path) -> std::optional<std::size_t> {
                        const bool old = path.find("ANLZ0000") != std::string::npos
                                         && fs::file_size(pathFromUtf8(path)) == 7;
                        return old ? std::optional<std::size_t>(3) : std::nullopt;
                    };
                };
                if (damage.unread) {
                    cannotBeRead();
                }
                // Every second one as Library Health's repair asks for it.
                assert(number % 2 == 0 ? controller.repairAnalyses(pioneer, engine, {QString::fromStdString(row.filePath)})
                                       : controller.analyseAgain(pioneer, engine, playlist));
                assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
                bool asked = true;
                if (damage.unread) {
                    // Nothing is staged before the answer.
                    asked = session->pendingCount() == 0 && controller.lastReanalysis().value("unreadableTracks").toInt() == 1
                            && leftOf(controller).join(QString()).contains(QStringLiteral("cannot be read"))
                            && controller.replaceUnreadableAnalyses();
                    assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
                } else {
                    asked = !controller.replaceUnreadableAnalyses();
                }
                const bool analysed = asked && leftOf(controller).isEmpty() && session->pendingCount() == 1;
                if (!analysed) {
                    std::cerr << "  " << damage.what << ": left: "
                              << leftOf(controller).join(QStringLiteral(" | ")).toStdString() << std::endl;
                    wrong << QString::fromLatin1(damage.what);
                    continue;
                }
                saveOf(session);
                const auto asideOf = [](const fs::path &file) { return fs::path(file) += ".unreadable"; };
                bool asideRight = true;
                for (std::size_t i = 0; i < files.size(); ++i) {
                    asideRight = asideRight
                                 && (damage.unread ? bytesAt(asideOf(files[i])) == harmed[i] : !fs::exists(asideOf(files[i])));
                }
                // The new files are read in full.
                infrastructure::readStopsAtForTesting() = {};
                const QString summary = session->lastSummary().value("warning").toString()
                                        + session->lastSummary().value("message").toString()
                                        + session->lastSummary().value("notes").toStringList().join(QLatin1Char(' '));
                bool sound = true;
                std::array<std::optional<AnlzFile>, 3> now;
                for (std::size_t i = 0; i < files.size(); ++i) {
                    const auto bytes = bytesAt(files[i]);
                    now[i] = bytes ? infrastructure::rekordbox::foundAnlz(*bytes).sound : std::nullopt;
                    sound = sound && now[i].has_value();
                }
                const auto beats = now[0] ? infrastructure::rekordbox::pqtzBeatTimes(*now[0]) : std::vector<double>{};
                const bool onNewGrid = beats.size() > 20 && std::abs(std::fmod(beats[8], 500.0) - 290.0) < 10.0;
                std::string cues;
                const domain::Track after = rekordboxRow();
                for (const auto &one : after.cues) {
                    cues += (one.kind == domain::CuePoint::Kind::Hot ? "H" + std::to_string(one.hotCueNumber) : "M") + "@"
                            + std::to_string(std::lround(one.positionMs)) + " ";
                }
                // With OneLibrary's table read whole and empty, the pads
                // Engine still has may be ones deleted in rekordbox.
                const std::string wanted = damage.cues == Damage::All ? "H1@4000 H5@9000 M@14000 "
                    : damage.cues == Damage::Pads                     ? "H1@4000 H5@9000 "
                                                                      : "";
                // The older lists, as an older player reads them.
                std::string older;
                for (const std::size_t i : {0, 1}) {
                    if (!now[i]) {
                        continue;
                    }
                    for (const auto &section : now[i]->sections) {
                        if (section.rawBytes.compare(0, 4, "PCOB") == 0) {
                            older += std::to_string(infrastructure::rekordbox::readU16BE(section.rawBytes, 18)) + " ";
                        }
                    }
                }
                // Each kind of news in its own words, with the track's name.
                const QString track = QStringLiteral("\"%1\"").arg(QString::fromStdString(row.title));
                const bool missing = summary.contains(QStringLiteral("Cue points may be missing from %1: ").arg(track));
                const bool fromEngine =
                    summary.contains(QStringLiteral("The hot cues of %1 were brought back from Engine, as ").arg(track));
                const bool notBroughtBack =
                    summary.contains(QStringLiteral("Some cue points of %1 were not brought back: ").arg(track))
                    && summary.contains(QStringLiteral("though Engine still does. If you did not delete them in "
                                                       "rekordbox, export from rekordbox again."));
                const bool named = missing == (damage.cues == Damage::Pads) && fromEngine == (damage.cues == Damage::Pads)
                                       && notBroughtBack == (damage.cues == Damage::None)
                                       && summary.contains(QStringLiteral("ot brought back")) == notBroughtBack
                    ? damage.named
                    : !damage.named;
                const bool said = summary.contains(QStringLiteral("made a new one"));
                QSignalSpy undone(session, &LibraryEditSession::saveFinished);
                session->undoLastSave();
                assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !undone.isEmpty(); }));
                bool back = true;
                for (std::size_t i = 0; i < files.size(); ++i) {
                    back = back && bytesAt(files[i]) == harmed[i] && !fs::exists(asideOf(files[i]));
                }
                // A save that fails when they have just been set aside gives
                // each its name back, and takes nothing else with it.
                bool backAfterFailure = true;
                if (damage.unread) {
                    cannotBeRead();
                    LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
                    const auto done = [&] { return !controller.busy(); };
                    assert(controller.analyseAgain(pioneer, engine, playlist));
                    assert(waitFor(&controller, &TrackImportController::busyChanged, done));
                    assert(controller.replaceUnreadableAnalyses());
                    assert(waitFor(&controller, &TrackImportController::busyChanged, done));
                    // The second time with the first such track before it, so
                    // that one change has landed when the save fails.
                    const bool two = !earlier.first.isEmpty();
                    if (two) {
                        assert(controller.analyseAgain(pioneer, engine, earlier.first));
                        assert(waitFor(&controller, &TrackImportController::busyChanged, done));
                        assert(controller.replaceUnreadableAnalyses());
                        assert(waitFor(&controller, &TrackImportController::busyChanged, done));
                    }
                    assert(session->pendingCount() == (two ? 2 : 1));
                    int setAside = 0;
                    bool wereAside = false;
                    ReanalyseTrackChange::setStepHookForTesting([&](const std::string &step) {
                        if (step == "files-set-aside" && ++setAside == (two ? 2 : 1)) {
                            wereAside = fs::exists(asideOf(files[0])) && (!two || fs::exists(asideOf(earlier.second[0])));
                            throw std::runtime_error("the stick gives up here");
                        }
                    });
                    QSignalSpy failed(session, &LibraryEditSession::saveFinished);
                    session->save();
                    assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !failed.isEmpty(); }));
                    ReanalyseTrackChange::setStepHookForTesting({});
                    infrastructure::readStopsAtForTesting() = {};
                    backAfterFailure = wereAside && !session->lastSummary().value("error").toString().isEmpty();
                    for (std::size_t i = 0; i < files.size(); ++i) {
                        backAfterFailure =
                            backAfterFailure && bytesAt(files[i]) == harmed[i] && !fs::exists(asideOf(files[i]));
                    }
                    for (const fs::path &file : earlier.second) {
                        backAfterFailure = backAfterFailure && (!two || (bytesAt(file) == "not one" && !fs::exists(asideOf(file))));
                    }
                    std::cerr << "  a save that fails with them aside: back " << backAfterFailure << ", were aside " << wereAside
                              << ", error \"" << session->lastSummary().value("error").toString().toStdString() << "\"";
                    for (std::size_t i = 0; i < files.size(); ++i) {
                        std::cerr << (bytesAt(files[i]) == harmed[i] ? " same" : fs::exists(files[i]) ? " other" : " gone")
                                  << (fs::exists(asideOf(files[i])) ? "+aside" : "");
                    }
                    std::cerr << std::endl;
                    controller.dropReanalysis(playlist);
                    controller.dropReanalysis(earlier.first);
                    assert(session->pendingCount() == 0);
                    earlier = {playlist, files};
                }
                std::cerr << "  " << damage.what << ": sound " << sound << ", new grid " << onNewGrid << ", cues " << cues
                          << ", older lists " << older << ", named " << named << ", said " << said << ", back " << back << ", aside " << asideRight
                          << (wanted == cues ? "" : " WRONG CUES") << "\n    " << summary.toStdString() << std::endl;
                const int olderCues = static_cast<int>(std::count(older.begin(), older.end(), '1'));
                if (!sound || !onNewGrid || cues != wanted || named != damage.named || !said || !back || !asideRight
                    || !backAfterFailure
                    || olderCues != (damage.cues == Damage::All ? 3 : damage.cues == Damage::Pads ? 2 : 0)) {
                    wrong << QString::fromLatin1(damage.what);
                }
            }
            // Several at once, as Library Health has them (#363): the damaged
            // one first, the unreadable one after the question, one that is in
            // no library named, and no other track touched.
            {
                const auto rows = infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll();
                const auto datOf = [&](const std::string &name) {
                    return stick.root / pathFromUtf8(rowOf(rows, name).analysisFile.substr(1));
                };
                const auto fileOf = [&](const std::string &name) { return QString::fromStdString(rowOf(rows, name).filePath); };
                const std::string unreadName = "o harm " + std::to_string(number) + ".wav";
                const fs::path damagedDat = datOf("o harm 1.wav");
                const fs::path unreadDat = datOf(unreadName);
                const fs::path otherDat = datOf("o harm 2.wav");
                const std::string other = *bytesAt(otherDat);
                const QStringList files{fileOf("o harm 1.wav"), fileOf(unreadName), fileOf("o harm 1.wav") + "x"};
                const auto done = [&] { return !controller.busy(); };
                LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
                infrastructure::readStopsAtForTesting() = [&](const std::string &path) -> std::optional<std::size_t> {
                    // The product spells the path as it was given it (forward
                    // slashes on Windows), not as pathToUtf8() spells ours.
                    return pathFromUtf8(path).lexically_normal() == unreadDat.lexically_normal()
                        ? std::optional<std::size_t>(3)
                        : std::nullopt;
                };
                assert(controller.repairAnalyses(pioneer, engine, files));
                controller.cancel();
                assert(waitFor(&controller, &TrackImportController::busyChanged, done));
                assert(session->pendingCount() == 0);
                assert(controller.repairAnalyses(pioneer, engine, files));
                assert(waitFor(&controller, &TrackImportController::busyChanged, done));
                const QString left = leftOf(controller).join(QStringLiteral(" | "));
                std::cerr << "  several: pending " << session->pendingCount() << ", left " << left.toStdString() << std::endl;
                assert(session->pendingCount() == 1 && controller.lastReanalysis().value("leftAlone").toInt() == 2);
                assert(left.contains(QStringLiteral("is no longer in any library on the stick")));
                assert(controller.lastReanalysis().value("unreadableTracks").toInt() == 1);
                assert(controller.replaceUnreadableAnalyses());
                assert(waitFor(&controller, &TrackImportController::busyChanged, done));
                assert(session->pendingCount() == 2);
                saveOf(session);
                infrastructure::readStopsAtForTesting() = {};
                assert(infrastructure::rekordbox::foundAnlz(*bytesAt(damagedDat)).sound);
                assert(infrastructure::rekordbox::foundAnlz(*bytesAt(unreadDat)).sound);
                assert(fs::exists(fs::path(unreadDat) += ".unreadable") && !fs::exists(fs::path(damagedDat) += ".unreadable"));
                assert(*bytesAt(otherDat) == other);
            }
            std::cerr << "  32f, wrong: " << wrong.join(QStringLiteral(" | ")).toStdString() << std::endl;
            assert(wrong.isEmpty());
            std::cout << "case 32f (damaged and missing analysis files are made new, their cues put back, Undo puts the "
                         "damaged bytes back) OK\n";
        }
    }

    // 33. The copy ahead.
    // 33a. The preparation tells the audio files it staged, each with its
    //      place on the stick, before the covers and the analysis, and
    //      tells nothing when nothing is to be copied.
    if (runs(5)) {
        writeWav(computer / "Ahead" / "ahead one.wav", 44100, 41);
        writeWav(computer / "Ahead" / "ahead two.wav", 44100, 42);
        ImportRequest request;
        request.offered = {pathToUtf8(computer / "Ahead")};
        request.rekordboxPath = pioneer;
        request.enginePath = engine;
        request.date = "2026-12-16";
        std::vector<std::string> order;
        std::vector<infrastructure::track_import::CopyAheadFile> planned;
        request.onPlanned = [&](std::vector<infrastructure::track_import::CopyAheadFile> files) {
            order.push_back("planned");
            planned = std::move(files);
        };
        request.coverReader = [&](const std::string &) {
            order.push_back("cover");
            return std::optional<CoverPictures>{};
        };
        request.analyser = [&](const std::string &, const application::CancellationToken &, std::string *) {
            order.push_back("analysis");
            return std::shared_ptr<const ImportAnalysis>{};
        };
        const PreparedImport prepared = prepareTrackImport(request, application::CancellationToken{});
        assert(prepared.refusal.empty());
        assert(planned.size() == 2);
        assert(!order.empty() && order.front() == "planned"
               && std::count(order.begin(), order.end(), std::string("planned")) == 1);
        std::set<std::string> sources;
        for (const auto &file : planned) {
            sources.insert(pathToUtf8(file.source.filename()));
            assert(file.destination.is_absolute());
            assert(infrastructure::track_import::pathInside(stick.root, file.destination, false));
        }
        assert((sources == std::set<std::string>{"ahead one.wav", "ahead two.wav"}));
        for (const auto &change : prepared.staged.changes) {
            if (const auto import = std::dynamic_pointer_cast<ImportTrackChange>(change)) {
                const auto at = std::find_if(planned.begin(), planned.end(), [&](const auto &file) {
                    return pathToUtf8(file.source) == import->sourceFile();
                });
                assert(at != planned.end() && pathToUtf8(at->destination) == import->destinationFile());
            }
        }
        // Nothing to copy: a file that is not audio.
        ImportRequest none = request;
        none.offered = {pathToUtf8(computer / "notes.txt")};
        order.clear();
        planned.clear();
        (void)prepareTrackImport(none, application::CancellationToken{});
        assert(std::count(order.begin(), order.end(), std::string("planned")) == 0);
        std::cout << "case 33a (the preparation tells the files to copy ahead, before covers and analysis) OK\n";

        // 33b. A save takes the stick's write lock handed to it instead of
        //      its own, and lets go of it when it has ended; without one
        //      handed over, a lock held elsewhere refuses it.
        const std::string lockDir = infrastructure::backup::backupDirForCatalogPath(pioneer.toStdString());
        request.onPlanned = nullptr;
        request.coverReader = nullptr;
        request.analyser = nullptr;
        session->setLibraryPaths(pioneer, engine);
        {
            auto locks = std::make_shared<LibraryEditSession::HeldStickLocks::element_type>(
                infrastructure::backup::acquireStickLocks({lockDir}));
            const PreparedImport again = prepareTrackImport(request, application::CancellationToken{});
            assert(again.refusal.empty() && !again.staged.changes.empty());
            assert(session->stageAll(again.staged.changes));
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] {
                return !finished.isEmpty();
            }));
            assert(session->lastSummary().value("written").toInt() == 0);
            assert(!session->lastSummary().value("error").toString().isEmpty());
            assert(session->pendingCount() > 0);

            session->setHeldStickLocks(locks);
            locks.reset();
            finished.clear();
            session->saveInBackground();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] {
                return !finished.isEmpty();
            }));
            assert(session->lastSummary().value("error").toString().isEmpty());
            assert(session->lastSummary().value("written").toInt() > 0);
            // Let go of: the lock can be taken again.
            assert(!infrastructure::backup::acquireStickLocks({lockDir}).empty());
        }
        std::cout << "case 33b (a save takes the write lock handed to it, and lets go of it at its end) OK\n";

        // 33c-33f. Import now: the files copied while the analysis runs,
        //          held back by an analyser that waits to be let go.
        const auto lockFree = [&] {
            try {
                return !infrastructure::backup::acquireStickLocks({lockDir}).empty();
            } catch (const infrastructure::backup::StickBusyError &) {
                return false;
            }
        };
        const auto waitingFiles = [&] {
            std::vector<fs::path> found;
            for (const auto &entry : fs::recursive_directory_iterator(stick.root)) {
                const std::string name = pathToUtf8(entry.path().filename());
                if (name.ends_with(infrastructure::track_import::ImportVerifiedSuffix)
                    || name.ends_with(infrastructure::track_import::ImportTempSuffix)) {
                    found.push_back(entry.path());
                }
            }
            return found;
        };
        const auto onStickNamed = [&](const std::string &name) {
            for (const auto &entry : fs::recursive_directory_iterator(stick.root)) {
                if (entry.is_regular_file() && pathToUtf8(entry.path().filename()) == name) {
                    return true;
                }
            }
            return false;
        };
        auto hold = std::make_shared<std::atomic<bool>>(true);
        // How many files were analysed: Analyse again shows as more.
        auto analysed = std::make_shared<std::atomic<int>>(0);
        controller.setAnalyserForTesting(
            [hold, analysed](const std::string &, const application::CancellationToken &, std::string *) {
                ++*analysed;
                holdUntil("the analysis, in case 33", [&] { return !hold->load(); });
                return std::shared_ptr<const ImportAnalysis>();
            });
        // Offers `folder` and presses Import now once it can be.
        const auto importNow = [&](const fs::path &folder, const QString &playlist) {
            hold->store(true);
            controller.resultClosed();
            assert(session->pendingCount() == 0);
            assert(!controller.canImportNow());
            assert(
                controller.importFiles(pioneer, engine, {QUrl::fromLocalFile(pathToQString(folder))}, playlist, true));
            assert(waitUntil([&] {
                return controller.canImportNow();
            }));
            assert(controller.importNowCount() == 2);
            assert(controller.importNow());
            assert(controller.copyingAhead() && !controller.canImportNow() && controller.aheadTotal() == 2);
            assert(waitUntil([&] {
                return controller.aheadOnStick() == 2;
            }));
            assert(waitingFiles().size() == 2);
            // One writer: the copy holds the stick's write lock.
            assert(!lockFree());
        };

        // 33c. Kept: once analysed, the batch is saved with the files
        //      copied ahead, without Save, and nothing waits after.
        writeWav(computer / "Now" / "now one.wav", 44100, 51);
        writeWav(computer / "Now" / "now two.wav", 44100, 52);
        importNow(computer / "Now", QStringLiteral("Now"));
        // The save renames these: the same files, not copies made again
        // (by their inode, where there is one).
#ifndef _WIN32
        std::map<fs::path, ino_t> copiedInodes;
        for (const fs::path &waiting : waitingFiles()) {
            const std::string name = pathToUtf8(waiting);
            const fs::path destination = pathFromUtf8(
                name.substr(0, name.size() - std::string(infrastructure::track_import::ImportVerifiedSuffix).size()));
            struct stat info {
            };
            assert(::stat(waiting.c_str(), &info) == 0);
            copiedInodes[destination] = info.st_ino;
        }
        assert(copiedInodes.size() == 2);
#endif
        assert(!seabass::gui::EditSessionRegistry::instance()->saveReadingRefusal(pathToQString(computer / "Now")).isEmpty()
               && "the copy ahead marks the files it read");
        finished.clear();
        hold->store(false);
        assert(waitUntil([&] {
            return !finished.isEmpty() && !controller.copyingAhead() && lockFree();
        }));
        assert(session->lastSummary().value("error").toString().isEmpty());
        assert(session->lastSummary().value("written").toInt() > 0);
        assert(session->pendingCount() == 0);
        assert(onStickNamed("now one.wav") && onStickNamed("now two.wav"));
        // The mark of the files it read goes with the save that took
        // them (#342): a restore onto where they came from may start.
        assert(waitUntil([&] {
            return seabass::gui::EditSessionRegistry::instance()
                ->saveReadingRefusal(pathToQString(computer / "Now"))
                .isEmpty();
        }) && "the save over, the copy ahead's mark is gone");
#ifndef _WIN32
        for (const auto &[destination, inode] : copiedInodes) {
            struct stat info {
            };
            assert(::stat(destination.c_str(), &info) == 0);
            assert(info.st_ino == inode && "the save took the file copied ahead");
        }
#endif
        assert(waitingFiles().empty());
        std::cout << "case 33c (Import now: the files copied ahead are saved "
                     "with the analysed batch) OK\n";

        // 33g. A full stick backup or a restore has the stick (#342): it takes
        //      no .write.lock, so Import now asks its gate and refuses in the
        //      job's words, nothing copied; once it is done, Import now runs.
        for (const std::string purpose : {"backup", "restore"}) {
            const std::string tag = "Held" + purpose;
            writeWav(computer / tag / "held one.wav", 44100, 61);
            writeWav(computer / tag / "held two.wav", 44100, 62);
            hold->store(true);
            controller.resultClosed();
            assert(session->pendingCount() == 0);
            assert(controller.importFiles(pioneer, engine, {QUrl::fromLocalFile(pathToQString(computer / tag))},
                                          QString::fromStdString(tag), true));
            assert(waitUntil([&] {
                return controller.canImportNow();
            }));
            // The job starts while Import now is offered (from the stick list).
            std::optional<infrastructure::StickJobGate::Scope> job(infrastructure::holdStickForJob(stick.root, purpose));
            assert(!controller.canImportNow() && "the button closes while the job has the stick");
            assert(!controller.importNow());
            const QString expected = QStringLiteral("Not imported: ")
                + seabass::gui::EditSessionRegistry::jobSentence(QString::fromStdString(purpose), session->stickName())
                + (purpose == "backup"
                       ? QStringLiteral(" Nothing was copied. Import them when the backup is done, or cancel the backup.")
                       : QStringLiteral(" Nothing was copied. Import them when the restore is done."));
            if (controller.errorMessage() != expected) {
                std::cerr << "import during a " << purpose << " said: " << controller.errorMessage().toStdString() << "\n";
            }
            assert(controller.errorMessage() == expected);
            assert(!controller.copyingAhead() && waitingFiles().empty() && lockFree() && "nothing copied");
            job.reset();
            assert(waitUntil([&] {
                return controller.canImportNow();
            }));
            assert(controller.importNow() && "once the job is done, it imports");
            assert(waitUntil([&] {
                return controller.aheadOnStick() == 2;
            }));
            finished.clear();
            controller.cancel();
            hold->store(false);
            assert(waitUntil([&] {
                return !controller.busy() && !controller.copyingAhead() && lockFree() && waitingFiles().empty();
            }));
        }
        std::cout << "case 33g (Import now refuses while a backup or a restore has the stick, nothing copied) OK\n";

        // 33t. The reverse (#342): while Import now copies to the stick, and
        //      after, for as long as it holds the stick's .write.lock, a
        //      full stick backup and a restore of that stick refuse at their
        //      hold (as StickBackupController::backUp() and
        //      RestoreStickBackupController::restore() take it), with what,
        //      why and what next, before the gate or a lock is taken. Once
        //      the import is done both can start.
        {
            using seabass::gui::DirectWriteHold;
            auto midCopy = std::make_shared<std::atomic<bool>>(false);
            auto letCopyGo = std::make_shared<std::atomic<bool>>(false);
            controller.setCopyAheadOptionsForTesting(
                [midCopy, letCopyGo](infrastructure::track_import::CopyAhead::Options &options) {
                    options.progress = [midCopy, letCopyGo](std::size_t, std::uint64_t) {
                        midCopy->store(true);
                        holdUntil("case 33t's copy ahead", [&] { return letCopyGo->load(); });
                    };
                });
            writeWav(computer / "Busy" / "busy one.wav", 44100, 63);
            writeWav(computer / "Busy" / "busy two.wav", 44100, 64);
            hold->store(true);
            controller.resultClosed();
            assert(session->pendingCount() == 0);
            assert(controller.importFiles(pioneer, engine, {QUrl::fromLocalFile(pathToQString(computer / "Busy"))},
                                          QStringLiteral("Busy"), true));
            assert(waitUntil([&] {
                return controller.canImportNow();
            }));
            assert(controller.importNow());
            assert(waitUntil([&] {
                return midCopy->load();
            }));
            const QString root = pathToQString(stick.root);
            const QString label = session->stickLabel();
            // The stick as the job's sentences name it: its label, or with
            // none (this fixture's) its folder.
            const QString name = label.isEmpty() ? pathToQString(stick.root.filename()) : label;
            const auto expected = [&](const std::string &purpose) {
                return purpose == "backup"
                    ? QStringLiteral("Not started: Seabass is importing tracks to %1. Back up when the import is done, "
                                     "or cancel it.")
                          .arg(name)
                    : QStringLiteral("Not started: Seabass is importing tracks to %1. Restore when the import is done, "
                                     "or cancel it.")
                          .arg(name);
            };
            const auto startJob = [&](DirectWriteHold &job, const std::string &purpose) {
                return purpose == "backup"
                    ? job.acquire({session->libraryId()}, label, {}, {root}, {QString()},
                                  DirectWriteHold::Kind::ExclusiveOfWrites, {}, QStringLiteral("backup"), root)
                    : job.acquire({session->libraryId()}, QString(), {}, {}, {}, DirectWriteHold::Kind::Exclusive, {},
                                  QStringLiteral("restore"), root);
            };
            const auto refusesBoth = [&](const char *when) {
                for (const std::string purpose : {"backup", "restore"}) {
                    QSignalSpy refused(seabass::gui::EditSessionRegistry::instance(),
                                       &seabass::gui::EditSessionRegistry::directWriteRefused);
                    DirectWriteHold job;
                    const auto refusal = startJob(job, purpose);
                    if (!refusal || refusal->message != expected(purpose)) {
                        std::cerr << purpose << " " << when << " said: "
                                  << (refusal ? refusal->message.toStdString() : std::string("(started)")) << "\n";
                    }
                    assert(refusal && refusal->message == expected(purpose));
                    assert(refused.size() == 1 && refused.at(0).at(1).toString() == expected(purpose)
                           && "the window shows it");
                    assert(!job.held() && !job.holdsStickJob());
                    assert(!infrastructure::StickJobGate::instance().holds(stick.root) && "the gate is not taken");
                    assert(!seabass::gui::EditSessionRegistry::instance()->stickJobRunning());
                }
            };
            refusesBoth("mid-copy");
            letCopyGo->store(true);
            assert(waitUntil([&] {
                return controller.aheadOnStick() == 2;
            }));
            assert(!lockFree() && "the copy still holds the stick's lock");
            refusesBoth("with the lock held");
            finished.clear();
            controller.cancel();
            hold->store(false);
            assert(waitUntil([&] {
                return !controller.busy() && !controller.copyingAhead() && lockFree() && waitingFiles().empty();
            }));
            controller.setCopyAheadOptionsForTesting(nullptr);
            for (const std::string purpose : {"backup", "restore"}) {
                DirectWriteHold job;
                const auto refusal = startJob(job, purpose);
                if (refusal) {
                    std::cerr << purpose << " after the import said: " << refusal->message.toStdString() << "\n";
                }
                assert(!refusal && "the import done, it starts");
                assert(job.holdsStickJob() && infrastructure::StickJobGate::instance().holds(stick.root));
            }
            assert(!infrastructure::StickJobGate::instance().holds(stick.root));
        }
        std::cout << "case 33t (a backup or a restore does not start while Import now copies or holds the lock) OK\n";

        // 33u. Import now from another stick (#342): not while a restore
        //      replaces that stick, nothing copied; and while the copy
        //      ahead lives (copying, then waiting for its save), a restore
        //      onto that stick does not start, saying why. Once the import
        //      is cancelled it may.
        {
            const fs::path otherStick = computer / "OtherStickA";
            writeWav(otherStick / "Contents" / "other one.wav", 44100, 65);
            writeWav(otherStick / "Contents" / "other two.wav", 44100, 66);
            auto registry = seabass::gui::EditSessionRegistry::instance();
            const QString otherRoot = pathToQString(otherStick);
            hold->store(true);
            controller.resultClosed();
            assert(session->pendingCount() == 0);
            assert(controller.importFiles(pioneer, engine, {QUrl::fromLocalFile(pathToQString(otherStick / "Contents"))},
                                          QStringLiteral("Other"), true));
            assert(waitUntil([&] {
                return controller.canImportNow();
            }));
            {
                const auto restoring = infrastructure::holdStickForJob(otherStick, "restore");
                infrastructure::StickJobGate::instance().setReadsRefused(otherStick, true);
                assert(!controller.importNow());
                const QString refusedWith = QStringLiteral(
                    "Not imported: Seabass is restoring a backup to OtherStickA, which these tracks are copied from, "
                    "right now. Nothing was copied. Import them when the restore is done.");
                if (controller.errorMessage() != refusedWith) {
                    std::cerr << "import from a stick being restored said: " << controller.errorMessage().toStdString()
                              << "\n";
                }
                assert(controller.errorMessage() == refusedWith);
                assert(!controller.copyingAhead() && waitingFiles().empty() && lockFree() && "nothing copied");
            }
            auto midCopy = std::make_shared<std::atomic<bool>>(false);
            auto letCopyGo = std::make_shared<std::atomic<bool>>(false);
            controller.setCopyAheadOptionsForTesting(
                [midCopy, letCopyGo](infrastructure::track_import::CopyAhead::Options &options) {
                    options.progress = [midCopy, letCopyGo](std::size_t, std::uint64_t) {
                        midCopy->store(true);
                        holdUntil("case 33u's copy ahead", [&] { return letCopyGo->load(); });
                    };
                });
            assert(controller.importNow());
            assert(waitUntil([&] {
                return midCopy->load();
            }));
            const QString waits = QStringLiteral("Not started: Seabass holds tracks copied from OtherStickA for an "
                                                 "import that is not saved yet. Restore a backup onto it when the "
                                                 "import is saved or cancelled.");
            if (registry->saveReadingRefusal(otherRoot) != waits) {
                std::cerr << "a restore onto the stick copied from said: "
                          << registry->saveReadingRefusal(otherRoot).toStdString() << "\n";
            }
            assert(registry->saveReadingRefusal(otherRoot) == waits && "mid-copy");
            letCopyGo->store(true);
            assert(waitUntil([&] {
                return controller.aheadOnStick() == 2;
            }));
            assert(registry->saveReadingRefusal(otherRoot) == waits && "copied, waiting for its save");
            controller.cancel();
            hold->store(false);
            assert(waitUntil([&] {
                return !controller.busy() && !controller.copyingAhead() && lockFree() && waitingFiles().empty()
                       && registry->saveReadingRefusal(otherRoot).isEmpty();
            }) && "cancelled, a restore onto it may start");
            controller.setCopyAheadOptionsForTesting(nullptr);
        }
        std::cout << "case 33u (Import now from another stick: not during its restore, and keeps its restore out) OK\n";

        // 33w. An import from another stick while a long save writes that
        //      stick (#371): it is staged, and reads that stick's audio
        //      files only, no library that the save has half written. One
        //      that came to read its library would need the refusal an
        //      export has (EditSessionRegistry::librarySourceRefusal).
        {
            const fs::path savedStick = computer / "SavedStick";
            fs::create_directories(savedStick / "PIONEER" / "rekordbox");
            writeWav(savedStick / "Contents" / "saved one.wav", 44100, 67);
            auto registry = seabass::gui::EditSessionRegistry::instance();
            const QString catalog = pathToQString(savedStick / "PIONEER");
            const QString savedId = registry->libraryIdForPath(catalog);
            LibraryEditSession *saving = registry->openSession(savedId, QStringLiteral("SAVED"), catalog);
            auto entered = std::make_shared<std::atomic<bool>>(false);
            auto release = std::make_shared<std::atomic<bool>>(false);
            assert(saving->stage(std::make_unique<HoldingChange>(entered, release)));
            saving->setBackgroundTag(QStringLiteral("sync"));
            saving->saveInBackground();
            assert(waitUntil([&] {
                return entered->load();
            }));
            hold->store(false);
            controller.resultClosed();
            assert(session->pendingCount() == 0);
            assert(controller.importFiles(pioneer, engine, {QUrl::fromLocalFile(pathToQString(savedStick / "Contents"))},
                                          QStringLiteral("Saved"), true));
            assert(waitUntil([&] {
                return !controller.busy() && session->pendingCount() > 0;
            }) && "staged beside the other stick's save");
            assert(saving->writing());
            int tracks = 0;
            for (const auto &change : session->pendingChanges()) {
                assert(change->libraryReadPaths().isEmpty() && "no library of the other stick is read");
                assert(change->sourceStick().strongId.isEmpty());
                tracks += std::dynamic_pointer_cast<ImportTrackChange>(change) ? 1 : 0;
            }
            assert(tracks == 1);
            release->store(true);
            assert(waitUntil([&] {
                return !saving->writing();
            }));
            for (const QVariant &line : registry->backgroundResults()) {
                registry->dismissBackgroundResult(line.toMap().value("id").toInt());
            }
            registry->closeSession(savedId);
            session->discard();
            controller.resultClosed();
            assert(session->pendingCount() == 0);
        }
        std::cout << "case 33w (an import from a stick being saved is staged, and names no library of it to read) OK\n";

        // 33d. Cancelled while copied: the files copied are taken off,
        //      nothing is staged, and the lock is let go.
        writeWav(computer / "Gone" / "gone one.wav", 44100, 53);
        writeWav(computer / "Gone" / "gone two.wav", 44100, 54);
        importNow(computer / "Gone", QStringLiteral("Gone"));
        finished.clear();
        controller.cancel();
        hold->store(false);
        assert(waitUntil([&] {
            return !controller.busy() && !controller.copyingAhead() && lockFree();
        }));
        assert(waitUntil([&] {
            return waitingFiles().empty();
        }));
        assert(finished.isEmpty() && session->pendingCount() == 0);
        assert(!onStickNamed("gone one.wav") && !onStickNamed("gone two.wav"));
        std::cout << "case 33d (Import now cancelled: the files copied ahead "
                     "are taken off) OK\n";

        // 33e. A save that fails, a folder in the way of a track: the files
        //      copied ahead are taken off, what failed is said, and the
        //      batch waits for Save.
        writeWav(computer / "Block" / "block one.wav", 44100, 55);
        writeWav(computer / "Block" / "block two.wav", 44100, 56);
        importNow(computer / "Block", QStringLiteral("Block"));
        const auto waiting = waitingFiles();
        const std::string waitingName = pathToUtf8(waiting.front());
        const fs::path blocked = pathFromUtf8(waitingName.substr(
            0,
            waitingName.size() - std::string(infrastructure::track_import::ImportVerifiedSuffix).size()));
        fs::create_directories(blocked / "in the way");
        finished.clear();
        hold->store(false);
        assert(waitUntil([&] {
            return !finished.isEmpty() && !controller.copyingAhead() && lockFree();
        }));
        std::cout << "  33e save: " << session->lastSummary().value("error").toString().toStdString() << "\n";
        assert(!session->lastSummary().value("error").toString().isEmpty()
               || session->lastSummary().value("rolledBack").toBool());
        assert(waitUntil([&] {
            return waitingFiles().empty();
        }));
        assert(controller.errorMessage().contains(QLatin1String("taken off again")));
        assert(!onStickNamed("block one.wav") && !onStickNamed("block two.wav"));
        // What waits for Save no longer counts on the files taken off: a
        // second Save copies them from the computer.
        assert(session->pendingCount() > 0);
        for (const auto &change : session->pendingChanges()) {
            if (const auto import = std::dynamic_pointer_cast<ImportTrackChange>(change)) {
                assert(!import->hasCopiedAhead() && "the copy ahead was let go of");
            }
        }
        fs::remove_all(blocked);
        finished.clear();
        session->save();
        assert(waitUntil([&] {
            return !finished.isEmpty();
        }));
        std::cout << "  33e second save: " << session->lastSummary().value("error").toString().toStdString() << "\n";
        assert(session->lastSummary().value("error").toString().isEmpty() && session->pendingCount() == 0);
        assert(onStickNamed("block one.wav") && onStickNamed("block two.wav") && waitingFiles().empty());
        std::cout << "case 33e (a failed save takes the files copied ahead off; Save again copies them) OK\n";

        // 33f. Files offered while a copy ahead runs wait in the queue as
        //      more tracks, and start once it has ended: one writer.
        writeWav(computer / "First" / "first one.wav", 44100, 57);
        writeWav(computer / "First" / "first two.wav", 44100, 58);
        writeWav(computer / "More" / "more one.wav", 44100, 59);
        writeWav(computer / "More" / "more two.wav", 44100, 60);
        importNow(computer / "First", QStringLiteral("First"));
        assert(controller.importFiles(pioneer,
                                      engine,
                                      {QUrl::fromLocalFile(pathToQString(computer / "More" / "more one.wav")),
                                       QUrl::fromLocalFile(pathToQString(computer / "More" / "more two.wav"))},
                                      QStringLiteral("First"),
                                      false));
        assert(controller.queue().size() == 1);
        assert(controller.queue().front().toMap().value("name").toString() == QLatin1String("Import 2 more tracks"));
        // A folder keeps its name.
        assert(controller.importFiles(pioneer,
                                      engine,
                                      {QUrl::fromLocalFile(pathToQString(computer / "More"))},
                                      QStringLiteral("First"),
                                      false));
        assert(controller.queue().size() == 2);
        assert(controller.queue().at(1).toMap().value("name").toString() == QLatin1String("More"));
        // One file is one more track, in the singular.
        assert(controller.importFiles(pioneer,
                                      engine,
                                      {QUrl::fromLocalFile(pathToQString(computer / "More" / "more one.wav"))},
                                      QStringLiteral("First"),
                                      false));
        assert(controller.queue().size() == 3);
        assert(controller.queue().at(2).toMap().value("name").toString() == QLatin1String("Import 1 more track"));
        while (!controller.queue().isEmpty()) {
            assert(controller.dropQueued(controller.queue().front().toMap().value("id").toInt()));
        }
        finished.clear();
        hold->store(false);
        assert(waitUntil([&] {
            return !finished.isEmpty() && !controller.copyingAhead() && lockFree();
        }));
        assert(session->lastSummary().value("error").toString().isEmpty() && session->pendingCount() == 0);
        assert(onStickNamed("first one.wav") && waitingFiles().empty());
        std::cout << "case 33f (files offered during a copy ahead queue as "
                     "more tracks) OK\n";

        // A flush held until let go, told when it is reached.
        auto flushHeld = std::make_shared<std::atomic<bool>>(false);
        auto inFlush = std::make_shared<std::atomic<bool>>(false);
        // What the flush answers once let go: empty, it goes on (33r).
        auto flushFails = std::make_shared<std::string>();
        controller.setAheadFlushForTesting([flushHeld, inFlush, flushFails]() {
            inFlush->store(true);
            holdUntil("the flush, in case 33", [&] { return !flushHeld->load(); });
            return *flushFails;
        });
        const auto holdTheFlush = [&]() {
            flushHeld->store(true);
            inFlush->store(false);
            finished.clear();
            hold->store(false);
            assert(waitUntil([&] {
                return inFlush->load();
            }));
            QCoreApplication::processEvents();
            assert(session->pendingCount() > 0);
        };

        // 33g. Save pressed while the files copied ahead are flushed: the
        //      save that takes them answers it; no second writer, no error.
        writeWav(computer / "Flush" / "flush one.wav", 44100, 61);
        writeWav(computer / "Flush" / "flush two.wav", 44100, 62);
        importNow(computer / "Flush", QStringLiteral("Flush"));
        holdTheFlush();
        assert(!controller.aheadSaveAsked());
        session->save();
        assert(!session->writing() && "the Save waits for the save of the files copied ahead");
        assert(controller.aheadSaveAsked() && "the Save is answered on screen");
        flushHeld->store(false);
        assert(waitUntil([&] {
            return !finished.isEmpty() && !controller.copyingAhead() && lockFree();
        }));
        std::cout << "  33g save: " << session->lastSummary().value("error").toString().toStdString() << "\n";
        assert(finished.size() == 1);
        assert(session->lastSummary().value("error").toString().isEmpty() && session->pendingCount() == 0);
        assert(onStickNamed("flush one.wav") && onStickNamed("flush two.wav") && waitingFiles().empty());
        std::cout << "case 33g (Save pressed during the flush is the save of the files copied ahead) OK\n";

        // 33v. A Save pressed while the tracks copied ahead are written out
        //      is owed (Save on quit waits for it): whatever the copy then
        //      meets, it ends once, as a save that finished or as one
        //      dropped with its reason, and nothing stays owed.
        {
            auto *registry = EditSessionRegistry::instance();
            const auto pause = [&]() {
                const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
                while (std::chrono::steady_clock::now() < until) {
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
            };
            // Offered, copied ahead, the flush held, and Save pressed.
            const auto owedDuringFlush = [&](const std::string &folder, std::int16_t mark) {
                writeWav(computer / folder / (folder + " one.wav"), 44100, mark);
                writeWav(computer / folder / (folder + " two.wav"), 44100, static_cast<std::int16_t>(mark + 1));
                importNow(computer / folder, QString::fromStdString(folder));
                holdTheFlush();
                session->save();
                assert(!session->writing() && session->saveOwed() && registry->anySaveOwed());
            };
            // Its one end: `reason` empty is a save that finished. Waited
            // for itself: the copy's end lets go of the lock and leaves
            // copyingAhead() before its callback runs the owed Save, so
            // an idle controller and a free lock are no end yet. The
            // pause after it catches a second end.
            const auto endedOnce = [&](const char *name, const QString &reason) {
                const bool ended = waitUntil(
                    [&] {
                        return (!finished.isEmpty() || !session->owedSaveDropped().isEmpty()) && !registry->anySaveOwed()
                            && !controller.copyingAhead() && !controller.busy() && !session->writing() && lockFree();
                    });
                if (!ended) {
                    std::cerr << "  33v " << name << ": no end: owed " << registry->anySaveOwed()
                              << ", writing " << session->writing() << ", saves " << finished.size() << ", dropped \""
                              << session->owedSaveDropped().toStdString() << "\"\n";
                }
                assert(ended && "the owed Save ends, as a save or dropped with its reason");
                pause();
                const QString dropped = session->owedSaveDropped();
                const int ends = int(finished.size()) + (dropped.isEmpty() ? 0 : 1);
                std::cerr << "  33v " << name << ": owed " << registry->anySaveOwed() << ", saves "
                          << finished.size() << ", dropped \"" << dropped.toStdString() << "\"\n";
                assert(!registry->anySaveOwed() && !session->saveOwed());
                assert(ends == 1);
                assert(reason.isEmpty() ? dropped.isEmpty() : dropped.contains(reason));
            };

            // The copy is written out: its save is that Save.
            owedDuringFlush("owed saved", 181);
            flushHeld->store(false);
            endedOnce("saved", {});
            assert(session->lastSummary().value("error").toString().isEmpty() && session->pendingCount() == 0);
            controller.resultClosed();

            // Cancel: the copy goes, and that Save still runs.
            owedDuringFlush("owed cancelled", 183);
            controller.cancel();
            flushHeld->store(false);
            endedOnce("cancelled", {});
            assert(session->pendingCount() == 0);
            controller.resultClosed();

            // The flush fails: the copy goes, and that Save does not run;
            // the reason is the copy's own words.
            owedDuringFlush("owed failed", 185);
            *flushFails = "The stick stopped answering while the tracks were written out.";
            flushHeld->store(false);
            endedOnce("failed", QStringLiteral("The stick stopped answering"));
            flushFails->clear();
            assert(session->pendingCount() > 0);
            session->discard();
            controller.resultClosed();

            // The stick pulled: the Save does not run, and says why.
            owedDuringFlush("owed pulled", 187);
            {
                const QString strength = session->stickIdentityStrength();
                session->setStickPresent(false, strength);
                flushHeld->store(false);
                endedOnce("pulled", QStringLiteral("was removed while the tracks copied ahead"));
                session->setStickPresent(true, strength);
                assert(waitUntil([&] {
                    return waitingFiles().empty();
                }));
            }
            session->discard();
            controller.resultClosed();

            // Discard while the flush runs: nothing is left to save.
            owedDuringFlush("owed discarded", 189);
            session->discard();
            flushHeld->store(false);
            endedOnce("discarded", QStringLiteral("its changes were discarded before it ran"));
            controller.resultClosed();
            finished.clear();
        }
        std::cout << "case 33v (a Save owed during the flush ends once, whatever the copy meets) OK\n";

        // 33h. Cancel while the files copied ahead are flushed: the
        //      progress stays until they are off, nothing is saved, and the
        //      batch waits for Save.
        writeWav(computer / "Halt" / "halt one.wav", 44100, 63);
        writeWav(computer / "Halt" / "halt two.wav", 44100, 64);
        importNow(computer / "Halt", QStringLiteral("Halt"));
        holdTheFlush();
        assert(controller.copyingAhead() && "the progress shows while the files are written out");
        controller.cancel();
        assert(controller.copyingAhead() && "and after a Cancel, until they are off");
        flushHeld->store(false);
        assert(waitUntil([&] {
            return !controller.copyingAhead() && lockFree() && waitingFiles().empty();
        }));
        assert(finished.isEmpty() && !session->writing());
        assert(!onStickNamed("halt one.wav") && !onStickNamed("halt two.wav"));
        assert(session->pendingCount() > 0);
        session->discard();
        std::cout << "case 33h (Cancel during the flush takes the files copied ahead off) OK\n";

        // 33i. The stick fills while the tracks are copied ahead: what
        //      stopped the copy is said, nothing is saved, the files are
        //      taken off, and the batch waits for Save. A stick that stops
        //      answering is not called full (copy_ahead_test 6b).
        {
            auto asked = std::make_shared<std::atomic<int>>(0);
            controller.setCopyAheadOptionsForTesting([asked](infrastructure::track_import::CopyAhead::Options &options) {
                options.availableSpace = [asked](const fs::path &) {
                    // The refusal, then the first file: room; then full.
                    return std::optional<std::uint64_t>(++*asked <= 2 ? (std::uint64_t{1} << 40) : 1024);
                };
            });
            writeWav(computer / "Full" / "full one.wav", 44100, 65);
            writeWav(computer / "Full" / "full two.wav", 44100, 66);
            hold->store(true);
            controller.resultClosed();
            assert(session->pendingCount() == 0);
            assert(controller.importFiles(pioneer,
                                          engine,
                                          {QUrl::fromLocalFile(pathToQString(computer / "Full"))},
                                          QStringLiteral("Full"),
                                          true));
            assert(waitUntil([&] {
                return controller.canImportNow();
            }));
            assert(controller.importNow());
            controller.setCopyAheadOptionsForTesting(nullptr);
            finished.clear();
            hold->store(false);
            assert(waitUntil([&] {
                return !controller.busy() && !controller.copyingAhead() && lockFree() && waitingFiles().empty();
            }));
            std::cout << "  33i said: " << controller.errorMessage().toStdString() << "\n";
            assert(controller.errorMessage().contains(QLatin1String("ran out of room")));
            assert(controller.errorMessage().contains(QLatin1String("waits for Save")));
            assert(finished.isEmpty() && session->pendingCount() > 0);
            assert(!onStickNamed("full one.wav") && !onStickNamed("full two.wav"));
            session->discard();
            std::cout << "case 33i (the stick full during the copy ahead: said, nothing saved) OK\n";
        }

        // 33j. Possible duplicates in the offer: the tracks copied ahead
        //      wait, copied and locked, for the answer, so the person's
        //      choice still makes one save. Closed or Save: saved without
        //      them. Taken in: saved with them. Taken back: taken off.
        {
            // "now one.wav" and "now two.wav" are on the stick since 33c:
            // these have their names and lengths, not their bytes.
            const auto offerWithDuplicate = [&](const std::string &folder, std::int16_t mark) {
                writeWav(computer / folder / (folder + " one.wav"), 44100, mark);
                writeWav(computer / folder / (folder + " two.wav"), 44100, static_cast<std::int16_t>(mark + 1));
                writeWav(computer / folder / "now one.wav", 44100, static_cast<std::int16_t>(mark + 2));
                importNow(computer / folder, QString::fromStdString(folder));
                finished.clear();
                hold->store(false);
                assert(waitUntil([&] {
                    return !controller.busy() && !controller.copyingAhead();
                }));
                std::cout << "  33j " << folder << ": possible duplicates "
                          << controller.lastResult().value("possibleDuplicates").toInt() << ", staged "
                          << controller.lastResult().value("staged").toInt() << "\n";
                assert(controller.lastResult().value("possibleDuplicates").toInt() == 1);
                // Time for a save to start, if it would.
                const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
                while (std::chrono::steady_clock::now() < until) {
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                }
                assert(finished.isEmpty() && !session->writing() && "the save waits for the answer");
                assert(session->pendingCount() > 0 && waitingFiles().size() == 2 && !lockFree());
                // The result says that the stick waits for the answer.
                assert(controller.aheadAwaitingAnswer());
            };
            const auto savedWhole = [&]() {
                assert(waitUntil([&] {
                    return !finished.isEmpty() && !controller.copyingAhead() && lockFree();
                }));
                std::cout << "  33j save: " << session->lastSummary().value("error").toString().toStdString() << "\n";
                assert(finished.size() == 1);
                assert(session->lastSummary().value("error").toString().isEmpty() && session->pendingCount() == 0);
                assert(waitingFiles().empty());
            };

            // Closed without taking them in.
            offerWithDuplicate("dupe", 70);
            controller.resultClosed();
            savedWhole();
            assert(onStickNamed("dupe one.wav") && onStickNamed("dupe two.wav"));

            // Save pressed while the answer is open.
            offerWithDuplicate("saved", 73);
            session->save();
            savedWhole();
            assert(onStickNamed("saved one.wav") && onStickNamed("saved two.wav"));
            controller.resultClosed();
            assert(finished.size() == 1);

            // Taken in: one save with the copies and the duplicate.
            offerWithDuplicate("taken", 76);
            hold->store(false);
            assert(controller.importPossibleDuplicates());
            controller.resultClosed();
            savedWhole();
            assert(controller.lastResult().value("staged").toInt() == 3);
            assert(onStickNamed("taken one.wav") && onStickNamed("taken two.wav"));

            // Taken back: the copies go, nothing is saved.
            offerWithDuplicate("back", 79);
            controller.dropStaged();
            controller.resultClosed();
            assert(waitUntil([&] {
                return lockFree() && waitingFiles().empty();
            }));
            assert(finished.isEmpty() && session->pendingCount() == 0);
            assert(!onStickNamed("back one.wav") && !onStickNamed("back two.wav"));
            // 33j2. Free Up Space's ticks staged beside the import while it
            //       waits for the answer (#471): whose Save is pressed
            //       decides what is saved. Each import change is applied
            //       once, by the import's Save; Free Up Space's Save saves
            //       its own part, says why the copies were taken off, and
            //       leaves the import staged.
            int freeUpMark = 0;
            const auto tickFreeUp = [&]() {
                const fs::path file = stick.root / "Contents" / ("free up " + std::to_string(++freeUpMark) + ".mp3");
                fs::create_directories(file.parent_path());
                std::ofstream(file, std::ios::binary) << std::string(1 << 20, 'a');
                infrastructure::cleanup::PendingDeletion entry;
                entry.format = "rekordbox";
                entry.filePath = pathToUtf8(file);
                entry.title = "Left Behind";
                entry.fileSizeBytes = 1 << 20;
                infrastructure::cleanup::PendingDeletionManifest(
                    pathToUtf8(infrastructure::paths::stickPendingDeletions(stick.root)), pathToUtf8(stick.root))
                    .append(entry);
                assert(session->stage(std::make_unique<DeletePendingFilesChange>(
                    pioneer, std::vector<infrastructure::cleanup::PendingDeletion>{entry})));
                return file;
            };
            std::map<QString, int> applied;
            const QMetaObject::Connection countApplied = QObject::connect(
                session, &LibraryEditSession::changeApplied, [&applied](const QString &id) { ++applied[id]; });
            const auto importIds = [&]() {
                std::set<QString> ids;
                for (const auto &change : session->pendingChanges()) {
                    if (std::dynamic_pointer_cast<ImportTrackChange>(change)) {
                        ids.insert(change->id());
                    }
                }
                return ids;
            };
            // Every change in `ids` applied exactly once.
            const auto appliedOnce = [&](const std::set<QString> &ids) {
                for (const QString &id : ids) {
                    if (applied[id] != 1) {
                        std::cerr << "  33j2 " << id.toStdString() << " applied " << applied[id] << " times\n";
                        return false;
                    }
                }
                return true;
            };
            const auto ended = [&]() {
                assert(waitUntil([&] {
                    return !finished.isEmpty() && !session->writing() && !controller.copyingAhead() && lockFree();
                }));
                // Time for a second save to start, if one would.
                const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
                while (std::chrono::steady_clock::now() < until) {
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                }
                std::cout << "  33j2 saves " << finished.size() << ", error: "
                          << session->lastSummary().value("error").toString().toStdString() << "\n";
                assert(finished.size() == 1 && "one save");
                assert(session->lastSummary().value("error").toString().isEmpty());
                assert(waitingFiles().empty() && "no copy ahead left");
                assert(!session->saveOwed() && !registry->anySaveOwed());
            };

            // Marks 230 to 253: their own, so that no later case's file
            // has these bytes.
            // (a) Free Up Space's Save: its files go, the import waits on,
            //     staged, its copies taken off, and says why.
            {
                offerWithDuplicate("freeup", 230);
                const fs::path gone = tickFreeUp();
                const std::set<QString> imports = importIds();
                assert(!imports.empty());
                applied.clear();
                session->save(FreeUpSpaceOwner);
                ended();
                assert(!fs::exists(gone) && "Free Up Space's file is gone");
                assert(importIds() == imports && "every import change still staged");
                assert(session->pendingCountOf(FreeUpSpaceOwner) == 0);
                for (const QString &id : imports) {
                    assert(applied[id] == 0 && "no import change applied");
                }
                std::cout << "  33j2 (a) said: " << controller.errorMessage().toStdString() << "\n";
                assert(controller.errorMessage().contains(QLatin1String("Free Up Space's Save ran")));
                // The import's own Save then saves it, from the computer.
                finished.clear();
                session->save(ImportTrackChange::importOwner());
                ended();
                assert(appliedOnce(imports) && session->pendingCount() == 0);
                assert(onStickNamed("freeup one.wav") && onStickNamed("freeup two.wav"));
                controller.resultClosed();
            }

            // (b) The import page's Save: the import saved, once, Free Up
            //     Space's ticks staged.
            {
                offerWithDuplicate("ownsave", 233);
                const fs::path kept = tickFreeUp();
                const std::set<QString> imports = importIds();
                applied.clear();
                session->save(ImportTrackChange::importOwner());
                ended();
                assert(appliedOnce(imports) && importIds().empty());
                assert(onStickNamed("ownsave one.wav") && onStickNamed("ownsave two.wav"));
                assert(fs::exists(kept) && session->pendingCountOf(FreeUpSpaceOwner) > 0
                       && session->pendingCount() == session->pendingCountOf(FreeUpSpaceOwner));
                session->discard();
                controller.resultClosed();
            }

            // (c) Both pages' Saves, and Save All as on quit: one save of
            //     everything, each change once.
            for (const bool both : {true, false}) {
                const std::string folder = both ? "bothsaves" : "quitsave";
                offerWithDuplicate(folder, static_cast<std::int16_t>(both ? 236 : 239));
                const fs::path gone = tickFreeUp();
                const std::set<QString> imports = importIds();
                applied.clear();
                if (both) {
                    session->save(FreeUpSpaceOwner);
                    session->save(ImportTrackChange::importOwner());
                } else {
                    registry->saveAll();
                }
                ended();
                assert(appliedOnce(imports) && applied[DeletePendingFilesChange::changeId()] == 1);
                assert(session->pendingCount() == 0 && !fs::exists(gone));
                assert(onStickNamed(folder + " one.wav") && onStickNamed(folder + " two.wav"));
                controller.resultClosed();
            }

            // (d) Free Up Space's part discarded after the import's Save was
            //     pressed: the import's Save still runs.
            {
                offerWithDuplicate("discarded", 242);
                const fs::path kept = tickFreeUp();
                const std::set<QString> imports = importIds();
                applied.clear();
                const int staged = controller.stagedCount();
                session->save(ImportTrackChange::importOwner());
                assert(session->discardPart(FreeUpSpaceOwner));
                // The import's page keeps what it staged and its copies
                // ahead: only Free Up Space's part went.
                std::cout << "  33j2 (d) staged " << staged << " then " << controller.stagedCount() << ", awaiting "
                          << controller.aheadAwaitingAnswer() << ", owed " << session->saveOwed() << "\n";
                assert(controller.stagedCount() == staged && staged > 0);
                assert(controller.aheadAwaitingAnswer() && session->saveOwed()
                       && session->owedSaveDropped().isEmpty());
                ended();
                assert(appliedOnce(imports) && session->pendingCount() == 0);
                assert(onStickNamed("discarded one.wav") && onStickNamed("discarded two.wav"));
                assert(fs::exists(kept) && "Free Up Space's discarded tick deleted nothing");
                controller.resultClosed();
            }
            // (e) Free Up Space's Save pressed while the copy is still
            //     written out, before the question about possible
            //     duplicates is answered: as (a), never the import too.
            const auto pause = [&]() {
                const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
                while (std::chrono::steady_clock::now() < until) {
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
            };
            const auto offerHeldInFlush = [&](const std::string &folder, std::int16_t mark) {
                writeWav(computer / folder / (folder + " one.wav"), 44100, mark);
                writeWav(computer / folder / (folder + " two.wav"), 44100, static_cast<std::int16_t>(mark + 1));
                writeWav(computer / folder / "now one.wav", 44100, static_cast<std::int16_t>(mark + 2));
                importNow(computer / folder, QString::fromStdString(folder));
                holdTheFlush();
                assert(controller.copyingAhead() && controller.lastResult().value("possibleDuplicates").toInt() == 1);
            };
            {
                offerHeldInFlush("flushfree", 245);
                const fs::path gone = tickFreeUp();
                const std::set<QString> imports = importIds();
                applied.clear();
                session->save(FreeUpSpaceOwner);
                assert(!session->writing() && session->saveOwed());
                flushHeld->store(false);
                ended();
                std::cout << "  33j2 (e) said: " << controller.errorMessage().toStdString() << "\n";
                assert(!fs::exists(gone) && importIds() == imports && session->pendingCountOf(FreeUpSpaceOwner) == 0);
                for (const QString &id : imports) {
                    assert(applied[id] == 0 && "no import change applied");
                }
                assert(controller.errorMessage().contains(QLatin1String("Free Up Space's Save ran")));
                assert(!onStickNamed("flushfree one.wav"));
                session->discard();
                controller.resultClosed();
            }

            // (f) And with Analyse again asked during the flush: Free Up
            //     Space's Save is no Save of the import. It saves its own
            //     part; Analyse again goes as it would without the copy,
            //     refused while Free Up Space's ticks are staged, in its own
            //     words, not as "Save was pressed first"; the import waits
            //     for its own Save.
            {
                offerHeldInFlush("flushanew", 248);
                const fs::path gone = tickFreeUp();
                const int analysedBefore = analysed->load();
                assert(controller.analyseUnanalysedAgain());
                session->save(FreeUpSpaceOwner);
                flushHeld->store(false);
                const bool settled = waitUntil([&] {
                    return !finished.isEmpty() && !controller.busy()
                        && !controller.copyingAhead() && !session->writing() && lockFree() && waitingFiles().empty();
                }, 120000);
                if (!settled) {
                    std::cerr << "  33j2 (f) no end: saves " << finished.size() << ", analysed "
                              << (analysed->load() - analysedBefore) << ", busy " << controller.busy() << ", copying "
                              << controller.copyingAhead() << ", writing " << session->writing() << ", owed "
                              << session->saveOwed() << ", waiting files " << waitingFiles().size() << ", said "
                              << controller.errorMessage().toStdString() << "\n";
                }
                assert(settled);
                pause();
                std::cout << "  33j2 (f) saves " << finished.size() << ", said: "
                          << controller.errorMessage().toStdString() << "\n";
                assert(finished.size() == 1 && !fs::exists(gone) && !session->saveOwed());
                assert(session->pendingCountOf(FreeUpSpaceOwner) == 0 && session->pendingCount() > 0);
                assert(!controller.errorMessage().contains(QLatin1String("pressed first")));
                assert(controller.errorMessage().contains(QLatin1String("Save or discard the edits")));
                assert(analysed->load() == analysedBefore);
                assert(!onStickNamed("flushanew one.wav"));
                session->discard();
                controller.resultClosed();
            }

            // (g) Free Up Space's Save while the import waits, its part
            //     discarded before that Save runs: nothing to save, and the
            //     import goes on waiting for the answer.
            {
                offerWithDuplicate("edgefree", 251);
                tickFreeUp();
                const std::set<QString> imports = importIds();
                applied.clear();
                session->save(FreeUpSpaceOwner);
                assert(session->discardPart(FreeUpSpaceOwner));
                pause();
                std::cout << "  33j2 (g) awaiting " << controller.aheadAwaitingAnswer() << ", said: "
                          << controller.errorMessage().toStdString() << "\n";
                assert(finished.isEmpty() && !session->writing() && !session->saveOwed());
                assert(controller.aheadAwaitingAnswer() && waitingFiles().size() == 2);
                assert(!controller.errorMessage().contains(QLatin1String("could not start")));
                controller.resultClosed();
                ended();
                assert(appliedOnce(imports) && session->pendingCount() == 0);
                assert(onStickNamed("edgefree one.wav") && onStickNamed("edgefree two.wav"));
            }

            // (h) What Free Up Space removes changes after its Save was
            //     pressed, during the flush and while the import waits for
            //     the answer (#650): that Save is taken back, no file goes,
            //     and the import waits on as if it had not been pressed.
            for (const bool flushing : {true, false}) {
                const std::string folder = flushing ? "tickflush" : "tickwait";
                const auto mark = static_cast<std::int16_t>(flushing ? 1254 : 1257);
                if (flushing) {
                    offerHeldInFlush(folder, mark);
                } else {
                    offerWithDuplicate(folder, mark);
                }
                const fs::path first = tickFreeUp();
                const std::set<QString> imports = importIds();
                applied.clear();
                session->save(FreeUpSpaceOwner);
                assert(session->saveOwed());
                const fs::path second = tickFreeUp();
                assert(!session->saveOwed() && !controller.aheadSaveAsked());
                flushHeld->store(false);
                assert(waitUntil([&] {
                    return controller.aheadAwaitingAnswer() || !finished.isEmpty();
                }));
                pause();
                std::cout << "  33j2 (h) " << folder << ": awaiting " << controller.aheadAwaitingAnswer() << ", saves "
                          << finished.size() << "\n";
                assert(finished.isEmpty() && !session->writing() && controller.aheadAwaitingAnswer());
                assert(fs::exists(first) && fs::exists(second) && importIds() == imports);
                controller.resultClosed();
                ended();
                assert(appliedOnce(imports) && fs::exists(first) && fs::exists(second));
                assert(session->pendingCount() == session->pendingCountOf(FreeUpSpaceOwner)
                       && session->pendingCount() == 1);
                session->discard();
            }
            QObject::disconnect(countApplied);
            finished.clear();
            std::cout << "case 33j2 (Free Up Space beside an import waiting for the answer: whose Save runs) OK\n";

            std::cout << "case 33j (possible duplicates: the copies ahead wait for the answer) OK\n";
        }

        // 33k. The stick pulled while the tracks are copied ahead: said,
        //      nothing saved, the lock let go, and the batch waits for
        //      Save.
        {
            writeWav(computer / "Pulled" / "pulled one.wav", 44100, 90);
            writeWav(computer / "Pulled" / "pulled two.wav", 44100, 91);
            importNow(computer / "Pulled", QStringLiteral("Pulled"));
            const QString strength = session->stickIdentityStrength();
            session->setStickPresent(false, strength);
            finished.clear();
            hold->store(false);
            assert(waitUntil([&] {
                return !controller.busy() && !controller.copyingAhead() && lockFree();
            }));
            std::cerr << "  33k said: " << controller.errorMessage().toStdString() << "\n";
            assert(controller.errorMessage().contains(QLatin1String("was removed while the tracks were copied ahead")));
            assert(controller.errorMessage().contains(QLatin1String("press Save")));
            assert(finished.isEmpty() && session->pendingCount() > 0);
            session->setStickPresent(true, strength);
            assert(waitUntil([&] {
                return waitingFiles().empty();
            }));
            session->discard();
            std::cout << "case 33k (the stick pulled during the copy ahead: said, nothing saved) OK\n";
        }

        // 33l. The flush fails: its words are shown, nothing is saved, the
        //      files are taken off, and the batch waits for Save.
        {
            const std::string failed = "The stick did not take the tracks copied ahead. Press Save to copy them again.";
            controller.setAheadFlushForTesting([failed]() {
                return failed;
            });
            writeWav(computer / "Unflushed" / "unflushed one.wav", 44100, 92);
            writeWav(computer / "Unflushed" / "unflushed two.wav", 44100, 93);
            importNow(computer / "Unflushed", QStringLiteral("Unflushed"));
            finished.clear();
            hold->store(false);
            assert(waitUntil([&] {
                return !controller.busy() && !controller.copyingAhead() && lockFree() && waitingFiles().empty();
            }));
            assert(controller.errorMessage() == QString::fromStdString(failed));
            assert(finished.isEmpty() && session->pendingCount() > 0);
            assert(!onStickNamed("unflushed one.wav") && !onStickNamed("unflushed two.wav"));
            session->discard();
            std::cout << "case 33l (a flush that fails: said, nothing saved, the files off) OK\n";
        }

        // 33l2. The flush throws: said as an error, nothing saved, the files
        //       off, the batch waits for Save. Read raw, the throw ended
        //       the app.
        {
            controller.setAheadFlushForTesting([]() -> std::string {
                throw std::runtime_error("the stick stopped answering");
            });
            writeWav(computer / "Thrown" / "thrown one.wav", 44100, 94);
            writeWav(computer / "Thrown" / "thrown two.wav", 44100, 95);
            importNow(computer / "Thrown", QStringLiteral("Thrown"));
            finished.clear();
            hold->store(false);
            assert(waitUntil([&] {
                return !controller.busy() && !controller.copyingAhead() && lockFree() && waitingFiles().empty();
            }));
            std::cerr << "  33l2 said: " << controller.errorMessage().toStdString() << "\n";
            assert(controller.errorMessage().contains(QLatin1String("the stick stopped answering")));
            assert(controller.errorMessage().contains(QLatin1String("waits for Save")));
            assert(finished.isEmpty() && session->pendingCount() > 0);
            assert(!onStickNamed("thrown one.wav") && !onStickNamed("thrown two.wav"));
            session->discard();
            std::cout << "case 33l2 (a flush that throws: said, nothing saved, the files off) OK\n";
        }

        // 33m. The save refused at once (a backup holds the library): said,
        //      the files taken off, and the batch waits for Save.
        {
            controller.setAheadFlushForTesting([flushHeld, inFlush]() {
                inFlush->store(true);
                holdUntil("case 33m's flush", [&] { return !flushHeld->load(); });
                return std::string();
            });
            writeWav(computer / "Refused" / "refused one.wav", 44100, 94);
            writeWav(computer / "Refused" / "refused two.wav", 44100, 95);
            importNow(computer / "Refused", QStringLiteral("Refused"));
            holdTheFlush();
            auto *registry = EditSessionRegistry::instance();
            const auto held = registry->enterDirectWrite(session->libraryId(),
                                                         session->stickName(),
                                                         EditSessionRegistry::HoldKind::Plain,
                                                         false);
            assert(!held.has_value() && "the backup's hold is taken");
            flushHeld->store(false);
            assert(waitUntil([&] {
                return !controller.copyingAhead() && lockFree() && waitingFiles().empty();
            }));
            registry->leaveDirectWriteNothingWritten(session->libraryId(), true);
            std::cerr << "  33m said: " << controller.errorMessage().toStdString() << "\n";
            // The refusal ends the save at once, its own words in the
            // summary; the import says what became of the files.
            assert(finished.size() == 1 && !session->lastSummary().value("error").toString().isEmpty());
            assert(controller.errorMessage().contains(QLatin1String("taken off again"))
                   && controller.errorMessage().contains(QLatin1String("press Save")));
            assert(!onStickNamed("refused one.wav") && !onStickNamed("refused two.wav"));
            assert(!session->writing() && session->pendingCount() > 0);
            session->discard();
            std::cout << "case 33m (the save refused at once: said, the files off) OK\n";
        }

        // 33n. The stick's write lock cannot be made (a folder where its
        //      file goes): said in words, what, why and what next, and
        //      nothing is copied.
        {
            const fs::path lockFile = pathFromUtf8(infrastructure::backup::writeLockPathForBackupDir(lockDir));
            writeWav(computer / "Unlocked" / "unlocked one.wav", 44100, 96);
            writeWav(computer / "Unlocked" / "unlocked two.wav", 44100, 97);
            hold->store(true);
            controller.resultClosed();
            assert(session->pendingCount() == 0);
            assert(controller.importFiles(pioneer,
                                          engine,
                                          {QUrl::fromLocalFile(pathToQString(computer / "Unlocked"))},
                                          QStringLiteral("Unlocked"),
                                          true));
            assert(waitUntil([&] {
                return controller.canImportNow();
            }));
            fs::remove(lockFile);
            fs::create_directories(lockFile / "in the way");
            assert(!controller.importNow());
            fs::remove_all(lockFile);
            std::cerr << "  33n said: " << controller.errorMessage().toStdString() << "\n";
            assert(controller.errorMessage().contains(QLatin1String("could not make the file on it")));
            assert(!controller.errorMessage().contains(QLatin1String("lock file")) && "no raw error text");
            assert(controller.errorMessage().contains(QLatin1String("copied when you save")));
            assert(!controller.copyingAhead() && waitingFiles().empty());
            hold->store(false);
            assert(waitUntil([&] {
                return !controller.busy();
            }));
            session->discard();
            std::cout << "case 33n (the write lock cannot be made: said in words) OK\n";
        }

        // 33o. The stick pulled while the tracks copied ahead are written
        //      out: said as that, not as a stick that changed.
        {
            controller.setAheadFlushForTesting([flushHeld, inFlush]() {
                inFlush->store(true);
                holdUntil("case 33o's flush", [&] { return !flushHeld->load(); });
                return std::string();
            });
            writeWav(computer / "Out" / "out one.wav", 44100, 98);
            writeWav(computer / "Out" / "out two.wav", 44100, 99);
            importNow(computer / "Out", QStringLiteral("Out"));
            holdTheFlush();
            const QString strength = session->stickIdentityStrength();
            session->setStickPresent(false, strength);
            flushHeld->store(false);
            assert(waitUntil([&] {
                return !controller.copyingAhead() && lockFree();
            }));
            std::cerr << "  33o said: " << controller.errorMessage().toStdString() << "\n";
            assert(controller.errorMessage().contains(
                QLatin1String("was removed while the tracks copied ahead were written out")));
            assert(controller.errorMessage().contains(QLatin1String("plug ")));
            assert(finished.isEmpty() && session->pendingCount() > 0);
            session->setStickPresent(true, strength);
            session->discard();
            std::cout << "case 33o (the stick pulled during the flush: said as that) OK\n";
        }

        // 33p. A controller that goes while the tracks copied ahead are
        //      written out keeps the stick's write lock until that has
        //      ended: the copy's files are taken off under it.
        {
            auto gone = std::make_unique<TrackImportController>();
            gone->setExperimentalEnabled(true);
            gone->setAnalyserForTesting(
                [hold](const std::string &, const application::CancellationToken &, std::string *) {
                    holdUntil("case 33p's analysis", [&] { return !hold->load(); });
                    return std::shared_ptr<const ImportAnalysis>();
                });
            gone->setAheadFlushForTesting([flushHeld, inFlush]() {
                inFlush->store(true);
                holdUntil("case 33p's flush", [&] { return !flushHeld->load(); });
                return std::string();
            });
            writeWav(computer / "Gone" / "gone one.wav", 44100, 100);
            writeWav(computer / "Gone" / "gone two.wav", 44100, 101);
            hold->store(true);
            assert(session->pendingCount() == 0);
            assert(gone->importFiles(pioneer,
                                     engine,
                                     {QUrl::fromLocalFile(pathToQString(computer / "Gone"))},
                                     QStringLiteral("Gone"),
                                     true));
            assert(waitUntil([&] {
                return gone->canImportNow();
            }));
            assert(gone->importNow());
            assert(waitUntil([&] {
                return gone->aheadOnStick() == 2;
            }));
            holdTheFlush();
            gone.reset();
            // The flush still holds the copy: the lock stays with it.
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
            bool letGo = false;
            while (!letGo && std::chrono::steady_clock::now() < until) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                letGo = lockFree();
            }
            std::cerr << "  33p lock let go during the flush: " << letGo << "\n";
            assert(!letGo && "the lock stays while the flush holds the copy");
            flushHeld->store(false);
            assert(waitUntil([&] {
                return lockFree() && waitingFiles().empty();
            }));
            session->discard();
            std::cout << "case 33p (a controller gone during the flush keeps the lock until it has ended) OK\n";
        }

        // 33q. Possible duplicates answered while the tracks copied ahead
        //      are still written out (the result opens before that ends):
        //      the answer holds. Closed: saved without them once the flush
        //      ends. Taken in: saved with them, in one save. Taken back:
        //      taken off. Never the lock kept with nothing to answer.
        {
            // "now one.wav" is on the stick since 33c: this one has its
            // name and length, not its bytes.
            const auto answerDuringFlush = [&](const std::string &folder, std::int16_t mark) {
                writeWav(computer / folder / (folder + " one.wav"), 44100, mark);
                writeWav(computer / folder / (folder + " two.wav"), 44100, static_cast<std::int16_t>(mark + 1));
                writeWav(computer / folder / "now one.wav", 44100, static_cast<std::int16_t>(mark + 2));
                importNow(computer / folder, QString::fromStdString(folder));
                holdTheFlush();
                assert(!controller.busy() && controller.copyingAhead());
                std::cout << "  33q " << folder << ": possible duplicates "
                          << controller.lastResult().value("possibleDuplicates").toInt() << "\n";
                assert(controller.lastResult().value("possibleDuplicates").toInt() == 1);
            };
            const auto savedAfterFlush = [&]() {
                assert(finished.isEmpty() && !session->writing());
                flushHeld->store(false);
                assert(waitUntil([&] {
                    return !finished.isEmpty() && !controller.busy() && !controller.copyingAhead() && lockFree();
                }));
                std::cout << "  33q save: " << session->lastSummary().value("error").toString().toStdString() << "\n";
                assert(finished.size() == 1);
                assert(session->lastSummary().value("error").toString().isEmpty() && session->pendingCount() == 0);
                assert(waitingFiles().empty());
            };

            // OK while the flush runs.
            answerDuringFlush("early", 110);
            controller.resultClosed();
            savedAfterFlush();
            assert(onStickNamed("early one.wav") && onStickNamed("early two.wav"));

            // "Import possible duplicates too" while the flush runs.
            answerDuringFlush("eager", 113);
            assert(controller.importPossibleDuplicates());
            controller.resultClosed();
            savedAfterFlush();
            assert(controller.lastResult().value("staged").toInt() == 3);
            assert(onStickNamed("eager one.wav") && onStickNamed("eager two.wav"));

            // Taken in and Save, both while the flush runs, and the flush
            // goes well: the offer is prepared again with them, and that
            // Save saves the batch and them together, in one save.
            answerDuringFlush("keen", 166);
            assert(controller.importPossibleDuplicates());
            session->save();
            assert(!session->writing() && controller.aheadSaveAsked());
            controller.resultClosed();
            savedAfterFlush();
            std::cerr << "  33q keen said: " << controller.errorMessage().toStdString() << "\n";
            assert(controller.errorMessage().isEmpty());
            assert(controller.lastResult().value("staged").toInt() == 3);
            assert(controller.lastResult().value("possibleDuplicates").toInt() == 0);
            assert(onStickNamed("keen one.wav") && onStickNamed("keen two.wav"));

            // Taken back while the flush runs.
            answerDuringFlush("hasty", 116);
            controller.dropStaged();
            controller.resultClosed();
            flushHeld->store(false);
            assert(waitUntil([&] {
                return !controller.copyingAhead() && lockFree() && waitingFiles().empty();
            }));
            assert(finished.isEmpty() && session->pendingCount() == 0);
            assert(!onStickNamed("hasty one.wav") && !onStickNamed("hasty two.wav"));

            // Taken in, then Cancel while the flush runs: the copy goes,
            // the answer holds. Prepared again with them, nothing saved.
            answerDuringFlush("wary", 130);
            assert(controller.importPossibleDuplicates());
            controller.resultClosed();
            controller.cancel();
            flushHeld->store(false);
            assert(waitUntil([&] {
                return !controller.busy() && !controller.copyingAhead() && lockFree() && waitingFiles().empty()
                    && controller.lastResult().value("staged").toInt() == 3;
            }));
            QCoreApplication::processEvents();
            assert(finished.isEmpty() && !session->writing() && session->pendingCount() > 0);
            assert(controller.lastResult().value("possibleDuplicates").toInt() == 0);
            assert(!onStickNamed("wary one.wav") && !onStickNamed("wary two.wav"));
            session->discard();
            controller.resultClosed();

            // Taken in, then the stick pulled while the flush runs: the
            // copy goes, and the words say the answer was not carried out.
            answerDuringFlush("yanked", 133);
            assert(controller.importPossibleDuplicates());
            controller.resultClosed();
            const QString strength = session->stickIdentityStrength();
            session->setStickPresent(false, strength);
            flushHeld->store(false);
            assert(waitUntil([&] {
                return !controller.busy() && !controller.copyingAhead() && lockFree();
            }));
            std::cerr << "  33q yanked said: " << controller.errorMessage().toStdString() << "\n";
            assert(controller.errorMessage().contains(QLatin1String("was removed while the tracks copied ahead")));
            assert(controller.errorMessage().contains(QLatin1String("possible duplicates were not taken in")));
            QCoreApplication::processEvents();
            assert(finished.isEmpty() && !session->writing() && session->pendingCount() > 0);
            session->setStickPresent(true, strength);
            assert(waitUntil([&] {
                return waitingFiles().empty();
            }));
            assert(!onStickNamed("yanked one.wav") && !onStickNamed("yanked two.wav"));
            session->discard();

            // Analyse again while the flush runs: the copy goes first, so
            // the old batch is not saved while the new run prepares it
            // anew; that batch waits for Save, nothing saved.
            answerDuringFlush("anew", 140);
            int before = results.count();
            const int analysedBefore = analysed->load();
            assert(controller.analyseUnanalysedAgain());
            // Deferred while the flush runs: nothing analysed yet.
            QCoreApplication::processEvents();
            assert(analysed->load() == analysedBefore);
            controller.resultClosed();
            flushHeld->store(false);
            assert(waitUntil([&] {
                return results.count() > before && !controller.busy() && !controller.copyingAhead() && lockFree()
                    && waitingFiles().empty();
            }));
            QCoreApplication::processEvents();
            std::cerr << "  33q anew said: " << controller.errorMessage().toStdString() << "\n";
            // Analysed again once the copy was let go, and nothing went
            // wrong to say.
            std::cerr << "  33q anew analysed: " << (analysed->load() - analysedBefore) << "\n";
            assert(analysed->load() > analysedBefore);
            assert(controller.errorMessage().isEmpty());
            assert(finished.isEmpty() && !session->writing() && session->pendingCount() > 0);
            assert(!onStickNamed("anew one.wav") && !onStickNamed("anew two.wav"));
            session->discard();
            controller.resultClosed();

            // What a Save pressed during the flush leads to, given time to
            // run: one save, no second run after it.
            const auto settle = [&]() {
                const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
                while (std::chrono::steady_clock::now() < until) {
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
            };

            // Analyse again and Save, both while the flush runs: that Save
            // is answered with the batch as analysed, and said.
            answerDuringFlush("asked", 150);
            assert(controller.analyseUnanalysedAgain());
            session->save();
            controller.resultClosed();
            flushHeld->store(false);
            assert(waitUntil([&] {
                return !finished.isEmpty() && !controller.busy() && !controller.copyingAhead() && lockFree();
            }));
            settle();
            std::cerr << "  33q asked said: " << controller.errorMessage().toStdString() << "\n";
            assert(finished.size() == 1 && !controller.busy() && !session->writing());
            assert(session->lastSummary().value("error").toString().isEmpty() && session->pendingCount() == 0);
            assert(waitingFiles().empty());
            assert(controller.errorMessage().contains(QLatin1String("Analyse again did not run, because Save")));
            assert(onStickNamed("asked one.wav") && onStickNamed("asked two.wav"));
            controller.resultClosed();

            // Taken in and Save, then Cancel, all while the flush runs: the
            // copy goes, that Save saves the batch without them, and the
            // words say they were not taken in.
            answerDuringFlush("careful", 153);
            assert(controller.importPossibleDuplicates());
            session->save();
            controller.resultClosed();
            controller.cancel();
            flushHeld->store(false);
            assert(waitUntil([&] {
                return !finished.isEmpty() && !controller.busy() && !controller.copyingAhead() && lockFree()
                    && waitingFiles().empty();
            }));
            settle();
            std::cerr << "  33q careful said: " << controller.errorMessage().toStdString() << "\n";
            assert(finished.size() == 1 && !controller.busy() && !session->writing());
            assert(session->lastSummary().value("error").toString().isEmpty() && session->pendingCount() == 0);
            assert(controller.errorMessage().contains(QLatin1String("not taken in, because Save was pressed first")));
            assert(onStickNamed("careful one.wav") && onStickNamed("careful two.wav"));
            controller.resultClosed();

            // The same, and Save pressed again while the copy is taken off:
            // that save finds the stick held and fails, and is still
            // writing when the copy's end comes. The Save pressed first
            // still runs once that save has ended, as the words say.
            {
                auto removeHeld = std::make_shared<std::atomic<bool>>(true);
                auto inRemove = std::make_shared<std::atomic<bool>>(false);
                controller.setAheadRemoveForTesting([removeHeld, inRemove]() {
                    inRemove->store(true);
                    holdUntil("taking the copy off, case 33q, Save owed", [&] { return !removeHeld->load(); });
                });
                answerDuringFlush("owed", 162);
                assert(controller.importPossibleDuplicates());
                session->save();
                controller.resultClosed();
                controller.cancel();
                flushHeld->store(false);
                assert(waitUntil([&] {
                    return inRemove->load();
                }));
                assert(controller.errorMessage().contains(
                    QLatin1String("not taken in, because Save was pressed first")));
                assert(finished.isEmpty() && !lockFree());
                QSignalSpy aheadEnded(&controller, &TrackImportController::aheadChanged);
                bool endedWhileWriting = false;
                LibraryEditSession::setFollowUpHookForTesting([&](LibraryEditSession::FollowUpPoint point) {
                    if (point != LibraryEditSession::FollowUpPoint::SaveFinished || endedWhileWriting) {
                        return;
                    }
                    // The copy's end, while this save still writes.
                    aheadEnded.clear();
                    removeHeld->store(false);
                    assert(waitUntil([&] { return !aheadEnded.isEmpty(); }) && "the copy ahead ends");
                    endedWhileWriting = session->writing();
                });
                session->save();
                assert(waitUntil([&] {
                    return finished.size() >= 2 && !session->writing() && lockFree();
                }));
                settle();
                LibraryEditSession::setFollowUpHookForTesting({});
                controller.setAheadRemoveForTesting({});
                std::cerr << "  33q owed saves: " << finished.size() << ", first said: "
                          << finished.at(0).at(0).toMap().value("error").toString().toStdString() << "\n";
                assert(endedWhileWriting);
                assert(!finished.at(0).at(0).toMap().value("error").toString().isEmpty());
                assert(finished.size() == 2 && !controller.busy() && !session->writing());
                assert(session->lastSummary().value("error").toString().isEmpty() && session->pendingCount() == 0);
                assert(waitingFiles().empty());
                assert(onStickNamed("owed one.wav") && onStickNamed("owed two.wav"));
                controller.resultClosed();
            }

            // The same Save owed, and the batch thrown away while the copy
            // is taken off: nothing is left to save, so no save starts
            // once the copy has gone.
            {
                auto removeHeld = std::make_shared<std::atomic<bool>>(true);
                auto inRemove = std::make_shared<std::atomic<bool>>(false);
                controller.setAheadRemoveForTesting([removeHeld, inRemove]() {
                    inRemove->store(true);
                    holdUntil("taking the copy off, case 33q, thrown away", [&] { return !removeHeld->load(); });
                });
                answerDuringFlush("thrown", 170);
                assert(controller.importPossibleDuplicates());
                session->save();
                controller.resultClosed();
                controller.cancel();
                flushHeld->store(false);
                assert(waitUntil([&] {
                    return inRemove->load();
                }));
                assert(!session->writing() && session->pendingCount() > 0);
                session->discard();
                assert(session->pendingCount() == 0);
                finished.clear();
                QSignalSpy asked(session, &LibraryEditSession::aboutToSave);
                removeHeld->store(false);
                assert(waitUntil([&] {
                    return !controller.copyingAhead() && !controller.busy() && lockFree() && waitingFiles().empty();
                }));
                settle();
                controller.setAheadRemoveForTesting({});
                std::cerr << "  33q thrown away, saves asked after: " << asked.size() << "\n";
                assert(asked.isEmpty() && finished.isEmpty() && !session->writing());
                assert(!onStickNamed("thrown one.wav") && !onStickNamed("thrown two.wav"));
                controller.resultClosed();
            }

            // The same Save owed, and Save pressed again while the copy is
            // taken off, refused for another reason than that copy's lock
            // (a direct write holds the library): its words say what to
            // do, so the Save owed does not run after it as well.
            {
                auto removeHeld = std::make_shared<std::atomic<bool>>(true);
                auto inRemove = std::make_shared<std::atomic<bool>>(false);
                controller.setAheadRemoveForTesting([removeHeld, inRemove]() {
                    inRemove->store(true);
                    holdUntil("taking the copy off, case 33q, refused", [&] { return !removeHeld->load(); });
                });
                answerDuringFlush("refused", 175);
                assert(controller.importPossibleDuplicates());
                session->save();
                controller.resultClosed();
                controller.cancel();
                flushHeld->store(false);
                assert(waitUntil([&] {
                    return inRemove->load();
                }));
                assert(!session->writing() && session->pendingCount() > 0);
                DirectWriteHold backup;
                assert(!backup.acquire({session->libraryId()}, session->stickLabel()).has_value());
                finished.clear();
                QSignalSpy asked(session, &LibraryEditSession::aboutToSave);
                session->save();
                assert(asked.size() == 1 && finished.size() == 1);
                assert(!finished.at(0).at(0).toMap().value("error").toString().isEmpty());
                assert(!finished.at(0).at(0).toMap().value("stickBusy").toBool());
                removeHeld->store(false);
                assert(waitUntil([&] {
                    return !controller.copyingAhead() && !controller.busy() && lockFree() && waitingFiles().empty();
                }));
                settle();
                controller.setAheadRemoveForTesting({});
                std::cerr << "  33q refused, saves asked: " << asked.size() << ", finished: " << finished.size()
                          << "\n";
                assert(asked.size() == 1 && finished.size() == 1 && !session->writing());
                assert(!onStickNamed("refused one.wav") && !onStickNamed("refused two.wav"));
                backup.release();
                session->discard();
                controller.resultClosed();
            }

            // Taken in while the flush runs, and the flush fails: the copy
            // goes with its words, and the answer still holds: prepared
            // again with them, to wait for Save.
            const std::string unflushed = "The stick did not take the tracks copied ahead. Press Save to copy them "
                                          "again.";
            controller.setAheadFlushForTesting([flushHeld, inFlush, unflushed]() {
                inFlush->store(true);
                holdUntil("case 33q's flush that fails", [&] { return !flushHeld->load(); });
                return unflushed;
            });
            answerDuringFlush("failing", 156);
            assert(controller.importPossibleDuplicates());
            controller.resultClosed();
            flushHeld->store(false);
            assert(waitUntil([&] {
                return !controller.busy() && !controller.copyingAhead() && lockFree() && waitingFiles().empty()
                    && controller.lastResult().value("staged").toInt() == 3;
            }));
            settle();
            std::cerr << "  33q failing said: " << controller.errorMessage().toStdString() << "\n";
            assert(controller.errorMessage().startsWith(QString::fromStdString(unflushed)));
            assert(finished.isEmpty() && !session->writing() && session->pendingCount() > 0);
            assert(controller.lastResult().value("possibleDuplicates").toInt() == 0);
            assert(!onStickNamed("failing one.wav") && !onStickNamed("failing two.wav"));
            session->discard();
            controller.resultClosed();

            // The same, with the stick gone by the flush's end: the batch
            // cannot be read again, and the words say the duplicates were
            // not taken in.
            answerDuringFlush("failed", 159);
            assert(controller.importPossibleDuplicates());
            controller.resultClosed();
            const QString strengthAtFail = session->stickIdentityStrength();
            session->setStickPresent(false, strengthAtFail);
            flushHeld->store(false);
            assert(waitUntil([&] {
                return !controller.busy() && !controller.copyingAhead() && lockFree();
            }));
            std::cerr << "  33q failed said: " << controller.errorMessage().toStdString() << "\n";
            assert(controller.errorMessage().startsWith(QString::fromStdString(unflushed)));
            assert(controller.errorMessage().contains(QLatin1String("possible duplicates were not taken in")));
            QCoreApplication::processEvents();
            assert(finished.isEmpty() && !session->writing() && session->pendingCount() > 0);
            session->setStickPresent(true, strengthAtFail);
            assert(waitUntil([&] {
                return waitingFiles().empty();
            }));
            assert(!onStickNamed("failed one.wav") && !onStickNamed("failed two.wav"));
            session->discard();
            controller.resultClosed();
            controller.setAheadFlushForTesting([flushHeld, inFlush]() {
                inFlush->store(true);
                holdUntil("the flush after case 33q", [&] { return !flushHeld->load(); });
                return std::string();
            });
            std::cout << "case 33q (possible duplicates answered during the flush: the answer holds) OK\n";
        }

        // 33r. The stick pulled while the tracks copied ahead wait for the
        //      answer about possible duplicates: said as that, the lock let
        //      go at once, and nothing is saved when the result closes.
        {
            writeWav(computer / "Unplugged" / "unplugged one.wav", 44100, 120);
            writeWav(computer / "Unplugged" / "unplugged two.wav", 44100, 121);
            writeWav(computer / "Unplugged" / "now one.wav", 44100, 122);
            importNow(computer / "Unplugged", QStringLiteral("Unplugged"));
            finished.clear();
            hold->store(false);
            assert(waitUntil([&] {
                return !controller.busy() && !controller.copyingAhead();
            }));
            assert(controller.lastResult().value("possibleDuplicates").toInt() == 1);
            assert(finished.isEmpty() && !lockFree() && "the copy waits for the answer");
            const QString strength = session->stickIdentityStrength();
            session->setStickPresent(false, strength);
            assert(waitUntil([&] {
                return lockFree();
            }));
            std::cerr << "  33r said: " << controller.errorMessage().toStdString() << "\n";
            assert(controller.errorMessage().contains(QLatin1String("was removed while the import waited")));
            assert(controller.errorMessage().contains(QLatin1String("plug ")));
            controller.resultClosed();
            QCoreApplication::processEvents();
            assert(finished.isEmpty() && !session->writing() && session->pendingCount() > 0);
            assert(controller.errorMessage().contains(QLatin1String("was removed while the import waited")));
            session->setStickPresent(true, strength);
            assert(waitUntil([&] {
                return waitingFiles().empty();
            }));
            assert(!onStickNamed("unplugged one.wav") && !onStickNamed("unplugged two.wav"));
            session->discard();

            // Save pressed, then the stick pulled before that Save ran:
            // nothing saved, said as the pull.
            writeWav(computer / "Queued" / "queued one.wav", 44100, 136);
            writeWav(computer / "Queued" / "queued two.wav", 44100, 137);
            writeWav(computer / "Queued" / "now one.wav", 44100, 138);
            importNow(computer / "Queued", QStringLiteral("Queued"));
            finished.clear();
            hold->store(false);
            assert(waitUntil([&] {
                return !controller.busy() && !controller.copyingAhead();
            }));
            assert(controller.lastResult().value("possibleDuplicates").toInt() == 1 && !lockFree());
            session->save();
            session->setStickPresent(false, strength);
            assert(waitUntil([&] {
                return lockFree();
            }));
            QCoreApplication::processEvents();
            std::cerr << "  33r queued said: " << controller.errorMessage().toStdString() << "\n";
            assert(controller.errorMessage().contains(QLatin1String("was removed while the import waited")));
            assert(finished.isEmpty() && !session->writing() && session->pendingCount() > 0);
            controller.resultClosed();
            QCoreApplication::processEvents();
            assert(finished.isEmpty() && !session->writing());
            session->setStickPresent(true, strength);
            assert(waitUntil([&] {
                return waitingFiles().empty();
            }));
            assert(!onStickNamed("queued one.wav") && !onStickNamed("queued two.wav"));
            session->discard();
            std::cout << "case 33r (the stick pulled while the answer is open: said, nothing saved) OK\n";
        }

        // 33s. Analyse again while the tracks copied ahead wait for the
        //      answer about possible duplicates: the copy is let go before
        //      the new run prepares the batch, so the close saves nothing.
        {
            writeWav(computer / "Again" / "again one.wav", 44100, 143);
            writeWav(computer / "Again" / "again two.wav", 44100, 144);
            writeWav(computer / "Again" / "now one.wav", 44100, 145);
            importNow(computer / "Again", QStringLiteral("Again"));
            finished.clear();
            hold->store(false);
            assert(waitUntil([&] {
                return !controller.busy() && !controller.copyingAhead();
            }));
            assert(controller.lastResult().value("possibleDuplicates").toInt() == 1 && !lockFree());
            const int before = results.count();
            assert(controller.analyseUnanalysedAgain());
            controller.resultClosed();
            assert(waitUntil([&] {
                return results.count() > before && !controller.busy() && lockFree() && waitingFiles().empty();
            }));
            QCoreApplication::processEvents();
            assert(finished.isEmpty() && !session->writing() && session->pendingCount() > 0);
            assert(!onStickNamed("again one.wav") && !onStickNamed("again two.wav"));
            session->discard();
            controller.resultClosed();
            std::cout << "case 33s (Analyse again while the answer is open: the copy goes first) OK\n";
        }

        controller.setAheadFlushForTesting(nullptr);
        controller.setAnalyserForTesting(nullptr);
    }

    if (runs(6)) {
        // 43. The look for playlists before an import (#461): off the GUI
        //     thread, into the model. Nothing is staged by it.
        controller.resultClosed();
        session->discard();
        writeWav(computer / "Listed" / "l one.wav", 44100, 170);
        writeWav(computer / "Listed" / "l two.wav", 44100, 171);
        std::ofstream(computer / "Listed" / "Both.m3u") << "l one.wav\nl two.wav\n";
        writeWav(computer / "Listed2" / "l three.wav", 44100, 172);
        std::ofstream(computer / "Listed2" / "Other.m3u") << "l three.wav\n";
        const QVariantList listed{pathToQString(computer / "Listed")};
        const QVariantList listed2{pathToQString(computer / "Listed2")};
        PlaylistImportModel *found = controller.playlistImport();
        QSignalSpy looked(&controller, &TrackImportController::playlistLookFinished);
        const auto lookEnded = [&] {
            return waitFor(&controller, &TrackImportController::playlistLookFinished,
                           [&] { return !controller.lookingForPlaylists(); });
        };
        assert(controller.lookForPlaylists(pioneer, engine, listed));
        assert(controller.lookingForPlaylists());
        assert(lookEnded());
        assert(found->count() == 1 && found->ready() && found->refusal().isEmpty());
        assert(found->data(found->index(0), PlaylistImportModel::WantedNameRole).toString() == QLatin1String("Both"));
        assert(found->data(found->index(0), PlaylistImportModel::TracksRole).toInt() == 2);
        assert(session->pendingCount() == 0 && !controller.busy());
        std::cout << "case 43 (the look for playlists: the model filled, nothing staged) OK\n";

        // 43b. Held on its worker until its token says stop: each way of
        //      stopping it ends it, and the model stays empty.
        std::atomic<bool> entered{false};
        std::atomic<bool> sawCancel{false};
        std::atomic<int> holds{0};
        std::atomic<bool> letGo{false};
        controller.setPlaylistLookHookForTesting([&](const application::CancellationToken &token) {
            if (holds.fetch_add(1) > 0) {
                return;  // only the first look of a round is held
            }
            entered = true;
            seabass::tests::holdUntil("the held playlist look", [&] { return token.cancelled() || letGo.load(); });
            sawCancel = token.cancelled();
        });
        const auto heldLook = [&](const QVariantList &files) {
            entered = false;
            sawCancel = false;
            holds = 0;
            letGo = false;
            assert(controller.lookForPlaylists(pioneer, engine, files));
            seabass::tests::holdUntil("the look reaching its hook", [&] { return entered.load(); });
        };
        const std::vector<std::pair<const char *, std::function<void()>>> stops = {
            {"cancelPlaylistLook", [&] { controller.cancelPlaylistLook(); }},
            {"cancel", [&] { controller.cancel(); }},
            {"dropStaged", [&] { controller.dropStaged(); }},
        };
        for (const auto &[name, stop] : stops) {
            heldLook(listed);
            assert(controller.lookingForPlaylists());
            stop();
            assert(lookEnded());
            if (!sawCancel || found->count() != 0 || controller.lookingForPlaylists()) {
                std::cerr << "case 43b: " << name << " did not end the look\n";
                assert(false);
            }
        }
        std::cout << "case 43b (a held look ended by cancelPlaylistLook, cancel and dropStaged) OK\n";

        // 43c. A second drop while one is looked at: the first stops, the
        //      second is looked at, one finish for both.
        looked.clear();
        heldLook(listed);
        assert(controller.lookForPlaylists(pioneer, engine, listed2));
        assert(lookEnded());
        assert(sawCancel && looked.count() == 1);
        assert(found->count() == 1);
        assert(found->data(found->index(0), PlaylistImportModel::WantedNameRole).toString() == QLatin1String("Other"));
        // Right after a cancel, too: the drop is not lost.
        heldLook(listed);
        controller.cancelPlaylistLook();
        assert(controller.lookForPlaylists(pioneer, engine, listed2));
        assert(lookEnded() && found->count() == 1);
        std::cout << "case 43c (a drop while a look runs, or right after a cancel, is looked at) OK\n";

        // 43d. Another stick there by the end of the look: its answer goes.
        heldLook(listed);
        controller.setStickIdForTesting([](const QString &) { return QStringLiteral("another stick"); });
        letGo = true;
        assert(lookEnded());
        assert(!sawCancel && found->count() == 0 && !found->refusal().isEmpty());
        controller.setStickIdForTesting({});
        controller.setPlaylistLookHookForTesting({});
        std::cout << "case 43d (another stick by the end of the look: its answer dropped) OK\n";

        // 43f. A stick known by no id at the start and at the end of the
        //      look is the same stick: its answer is kept.
        controller.setStickIdForTesting([](const QString &) { return QString(); });
        assert(controller.lookForPlaylists(pioneer, engine, listed));
        assert(lookEnded());
        assert(found->count() == 1 && found->refusal().isEmpty());
        controller.setStickIdForTesting({});
        std::cout << "case 43f (no stick id before and after the look: its answer kept) OK\n";

        // 43g. Import with Playlists: the look's folder staged with its
        //      playlist made and filled; without a look, refused. Looked
        //      at again: the look above knew the stick by no id.
        assert(controller.lookForPlaylists(pioneer, engine, listed));
        assert(lookEnded());
        assert(found->count() == 1 && found->ready());
        if (!controller.importWithPlaylists()) {
            std::cerr << "case 43g: " << controller.errorMessage().toStdString() << "\n";
            assert(false);
        }
        assert(found->count() == 0);
        assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
        {
            const auto pending = session->pendingChanges();
            const bool makesBoth = std::any_of(pending.begin(), pending.end(), [](const auto &change) {
                const auto made = std::dynamic_pointer_cast<CreatePlaylistChange>(change);
                return made && made->playlistEdited() == QLatin1String("Both");
            });
            const auto entries = std::count_if(pending.begin(), pending.end(), [](const auto &change) {
                const auto add = std::dynamic_pointer_cast<AddToPlaylistChange>(change);
                return add && add->playlist() == "Both";
            });
            if (!makesBoth || entries != 2) {
                std::cerr << "case 43g: staged " << pending.size() << " changes, the playlist made: " << makesBoth
                          << ", entries " << entries << "\n";
                assert(false);
            }
            // The result says what of the folder's playlists does not go in:
            // here nothing.
            assert(controller.lastResult().contains(QStringLiteral("entriesLeftOut"))
                   && controller.lastResult().value(QStringLiteral("entriesLeftOut")).toList().isEmpty()
                   && controller.lastResult().value(QStringLiteral("playlistsNotMade")).toList().isEmpty());
        }
        // 43h. Its tracks taken back one by one: the playlist is tied to the
        //      next import among its own entries, and goes with the last of
        //      them, said on the page.
        {
            std::vector<std::shared_ptr<ImportTrackChange>> imports;
            std::shared_ptr<CreatePlaylistChange> both;
            for (const auto &change : session->pendingChanges()) {
                if (const auto import = std::dynamic_pointer_cast<ImportTrackChange>(change)) {
                    imports.push_back(import);
                }
                if (const auto made = std::dynamic_pointer_cast<CreatePlaylistChange>(change);
                    made && made->playlistEdited() == QLatin1String("Both")) {
                    both = made;
                }
            }
            assert(both && imports.size() == 2);
            if (!both->unitKeys().contains(imports[0]->unitKeys().last())) {
                std::swap(imports[0], imports[1]);
            }
            assert(both->unitKeys().contains(imports[0]->unitKeys().last()));
            assert(controller.dropStagedTrack(imports[0]->id()));
            const auto pending = session->pendingChanges();
            assert(std::find(pending.begin(), pending.end(), both) != pending.end());
            if (!both->unitKeys().contains(imports[1]->unitKeys().last())) {
                std::cerr << "case 43h: the playlist is not tied to its next import\n";
                assert(false);
            }
            QSignalSpy takenBack(&controller, &TrackImportController::playlistsTakenBack);
            QSignalSpy reopened(&controller, &TrackImportController::resultReady);
            assert(takenBack.isEmpty());
            assert(controller.dropStagedTrack(imports[1]->id()));
            assert(session->pendingCount() == 0);
            // Said by a signal of its own: the import's result, with its
            // numbers from before, is not opened again (#461 R3).
            assert(reopened.isEmpty());
            assert(takenBack.count() == 1);
            assert(takenBack.front().at(0).toStringList() == QStringList{QStringLiteral("Both")});
            assert(takenBack.front().at(1).toString().contains(QStringLiteral("\"Both\" is not made either")));
        }
        std::cout << "case 43h (tracks taken back: the playlist tied to its next one, gone with the last, said) OK\n";
        controller.resultClosed();
        controller.dropStaged();
        session->discard();
        assert(!controller.importWithPlaylists() && !controller.errorMessage().isEmpty());
        std::cout << "case 43g (Import with Playlists: the folder staged with its playlist; without a look, refused) OK\n";

        // Shared by 43i and 43j: the folder looked at and imported with its
        // playlists; more offered while it waits joins it.
        const auto importFolder = [&](const fs::path &folder) {
            controller.resultClosed();
            assert(controller.lookForPlaylists(pioneer, engine, {pathToQString(folder)}));
            assert(lookEnded() && found->ready() && found->refusal().isEmpty());
            if (!controller.importWithPlaylists()) {
                std::cerr << "importFolder: " << controller.errorMessage().toStdString() << "\n";
                assert(false);
            }
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
        };
        const auto joinOffer = [&](const fs::path &file) {
            controller.resultClosed();
            const int before = results.count();
            assert(controller.importFiles(pioneer, engine, {pathToQString(file)}, QString(), false));
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
            if (results.count() == before || !controller.errorMessage().isEmpty()
                || !controller.lastResult().value(QStringLiteral("refusal")).toString().isEmpty()) {
                std::cerr << "joinOffer: error '" << controller.errorMessage().toStdString() << "', refusal '"
                          << controller.lastResult().value(QStringLiteral("refusal")).toString().toStdString() << "'\n";
                assert(false);
            }
        };
        const auto createsPending = [&] {
            QStringList made;
            for (const auto &change : session->pendingChanges()) {
                if (const auto create = std::dynamic_pointer_cast<CreatePlaylistChange>(change)) {
                    made << create->playlistEdited();
                }
            }
            return made;
        };

        // 43h2. Several of the folder's tracks taken back at once: a
        //       playlist left with none goes, said once; the others stay,
        //       tied to their next import.
        {
            writeWav(computer / "Sets" / "x one.wav", 44100, 220);
            writeWav(computer / "Sets" / "x two.wav", 44100, 221);
            writeWav(computer / "Sets" / "y one.wav", 44100, 222);
            writeWav(computer / "Sets" / "y two.wav", 44100, 223);
            std::ofstream(computer / "Sets" / "X Goes.m3u") << "x one.wav\nx two.wav\n";
            std::ofstream(computer / "Sets" / "Y Stays.m3u") << "y one.wav\ny two.wav\n";
            importFolder(computer / "Sets");
            assert(createsPending().size() == 2);
            std::map<std::string, std::shared_ptr<ImportTrackChange>> imports;
            std::shared_ptr<CreatePlaylistChange> stays;
            for (const auto &change : session->pendingChanges()) {
                if (const auto import = std::dynamic_pointer_cast<ImportTrackChange>(change)) {
                    imports[pathToUtf8(pathFromUtf8(import->sourceFile()).filename())] = import;
                } else if (const auto create = std::dynamic_pointer_cast<CreatePlaylistChange>(change);
                           create && create->playlistEdited() == QLatin1String("Y Stays")) {
                    stays = create;
                }
            }
            assert(imports.size() == 4 && stays);
            std::string tied = "y one.wav";
            std::string other = "y two.wav";
            if (!stays->unitKeys().contains(imports.at(tied)->unitKeys().last())) {
                std::swap(tied, other);
            }
            assert(stays->unitKeys().contains(imports.at(tied)->unitKeys().last()));
            QSignalSpy takenBack(&controller, &TrackImportController::playlistsTakenBack);
            QSignalSpy told(session, &LibraryEditSession::pendingChanged);
            assert(dropSeveral(controller, {imports.at("x one.wav")->id(), imports.at("x two.wav")->id(),
                                            imports.at(tied)->id()}));
            assert(told.count() == 1);
            assert(createsPending() == QStringList{QStringLiteral("Y Stays")});
            assert(takenBack.count() == 1
                   && takenBack.front().at(0).toStringList() == QStringList{QStringLiteral("X Goes")});
            assert(stays->unitKeys().contains(imports.at(other)->unitKeys().last()));
            assert(controller.stagedImport().value("rows").toList().size() == 1);
            controller.resultClosed();
            controller.dropStaged();
            assert(session->pendingCount() == 0);
        }
        std::cout << "case 43h2 (several of a folder's tracks taken back at once) OK\n";

        // 43i. A save cancelled once the folder's first playlist has landed
        //      (#461 R1): that playlist is the stick's now, so more offered
        //      to the import that waits is prepared again without calling
        //      it a clash, and the other playlist is still made.
        {
            writeWav(computer / "Two" / "p one.wav", 44100, 180);
            writeWav(computer / "Two" / "p two.wav", 44100, 181);
            writeWav(computer / "Two" / "q one.wav", 44100, 182);
            std::ofstream(computer / "Two" / "P Landed.m3u") << "p one.wav\np two.wav\n";
            std::ofstream(computer / "Two" / "Q Waits.m3u") << "q one.wav\n";
            writeWav(computer / "Two More" / "extra.wav", 44100, 183);
            importFolder(computer / "Two");
            QString makeP;
            for (const auto &change : session->pendingChanges()) {
                if (const auto create = std::dynamic_pointer_cast<CreatePlaylistChange>(change);
                    create && create->playlistEdited() == QLatin1String("P Landed")) {
                    makeP = create->id();
                }
            }
            assert(!makeP.isEmpty() && createsPending().size() == 2);
            setChangeAppliedHookForTesting([&](const QString &id, SaveContext &ctx) {
                if (id == makeP) {
                    application::CancellationToken press = ctx.cancel();
                    press.cancel();
                }
            });
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            setChangeAppliedHookForTesting({});
            const QVariantMap summary = session->lastSummary();
            assert(summary.value("cancelled").toBool() && summary.value("error").toString().isEmpty());
            if (createsPending() != QStringList{QStringLiteral("Q Waits")}) {
                std::cerr << "case 43i: after the cancel the batch makes " << createsPending().join(", ").toStdString()
                          << "\n";
                assert(false);
            }
            joinOffer(computer / "Two More" / "extra.wav");
            assert(createsPending() == QStringList{QStringLiteral("Q Waits")});
            // And saved: nothing calls "P Landed" a playlist made since.
            controller.resultClosed();
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            if (!session->lastSummary().value("error").toString().isEmpty() || session->pendingCount() != 0) {
                std::cerr << "case 43i: the rest saved with \""
                          << session->lastSummary().value("error").toString().toStdString() << "\", "
                          << session->pendingCount() << " still waiting\n";
                assert(false);
            }
            assert(playlistWhereabouts(pioneer, engine, "Q Waits").having.size() == 3);
            assert(playlistWhereabouts(pioneer, engine, "P Landed").having.size() == 3);
        }
        std::cout << "case 43i (cancelled after a playlist landed: the rest prepared again, no clash) OK\n";

        // 43j. A track taken out of the import goes with its copies (#461
        //      R2): A/song and B/song are one file. Prepared again, B/song
        //      does not come in its place; B's entry is left out, said why.
        {
            writeWav(computer / "Copies" / "A" / "song.wav", 44100, 190);
            writeWav(computer / "Copies" / "B" / "song.wav", 44100, 190);
            writeWav(computer / "Copies" / "other.wav", 44100, 191);
            std::ofstream(computer / "Copies" / "Copy A.m3u") << "A/song.wav\n";
            std::ofstream(computer / "Copies" / "Copy B.m3u") << "B/song.wav\n";
            std::ofstream(computer / "Copies" / "Copy C.m3u") << "other.wav\n";
            writeWav(computer / "Copies More" / "extra.wav", 44100, 192);
            importFolder(computer / "Copies");
            QString song;
            std::string songSource;
            for (const auto &change : session->pendingChanges()) {
                if (const auto import = std::dynamic_pointer_cast<ImportTrackChange>(change);
                    import && import->sourceFile().find("song.wav") != std::string::npos) {
                    assert(song.isEmpty());
                    song = import->id();
                    songSource = import->sourceFile();
                }
            }
            assert(controller.importWaiting());
            assert(!song.isEmpty());
            // One row a track (#461): the song in two playlists is one
            // row naming both, the other track one row naming its one.
            {
                const QVariantList rows = controller.stagedImport().value("rows").toList();
                QStringList seen;
                for (const QVariant &value : rows) {
                    const QVariantMap row = value.toMap();
                    seen << QFileInfo(row.value("filePath").toString()).fileName() + QLatin1Char(':')
                                + row.value("playlists").toStringList().join(QLatin1Char('+')) + QLatin1Char(':')
                                + QString::number(row.value("changeIds").toStringList().size());
                }
                const QStringList want{QStringLiteral("song.wav:Copy A+Copy B:2"), QStringLiteral("other.wav:Copy C:1")};
                if (seen != want) {
                    std::cerr << "case 43j: the rows are " << seen.join(QLatin1String(" | ")).toStdString() << "\n";
                    assert(false);
                }
            }
            QSignalSpy takenBack(&controller, &TrackImportController::playlistsTakenBack);
            assert(controller.dropStagedTrack(song));
            assert(takenBack.count() == 1 && takenBack.front().at(0).toStringList().size() == 2);
            joinOffer(computer / "Copies More" / "extra.wav");
            for (const auto &change : session->pendingChanges()) {
                const auto import = std::dynamic_pointer_cast<ImportTrackChange>(change);
                if (import && import->sourceFile().find("song.wav") != std::string::npos) {
                    std::cerr << "case 43j: " << import->sourceFile() << " came back into the import\n";
                    assert(false);
                }
            }
            assert(!createsPending().contains(QStringLiteral("Copy A")) && !createsPending().contains(QStringLiteral("Copy B")));
            int saidWhy = 0;
            for (const QVariant &row : controller.lastResult().value(QStringLiteral("entriesLeftOut")).toList()) {
                if (row.toMap().value(QStringLiteral("why")).toString() == QLatin1String("you took it out of the import")) {
                    ++saidWhy;
                }
            }
            if (saidWhy != 2) {
                std::cerr << "case 43j: " << saidWhy << " entries say they were taken out\n";
                assert(false);
            }
            // Dropped again by hand (review N2): imported, and back in the
            // playlists it was taken out of, its copy's with it.
            joinOffer(fs::path(songSource));
            bool songBack = false;
            for (const auto &change : session->pendingChanges()) {
                const auto import = std::dynamic_pointer_cast<ImportTrackChange>(change);
                songBack = songBack || (import && import->sourceFile().find("song.wav") != std::string::npos);
            }
            if (!songBack || !createsPending().contains(QStringLiteral("Copy A"))
                || !createsPending().contains(QStringLiteral("Copy B"))) {
                std::cerr << "case 43j: offered again, the song is " << (songBack ? "back" : "not back")
                          << " and the batch makes " << createsPending().join(", ").toStdString() << "\n";
                assert(false);
            }
            controller.resultClosed();
            controller.dropStaged();
            session->discard();
            assert(!controller.importWaiting());
        }
        std::cout << "case 43j (a track taken out goes with its copies, said for each playlist; offered again, back) OK\n";

        // 43l. One playlist of the stick's spelled its own way in each
        //      library (#512 S3): "Café" composed in rekordbox and
        //      OneLibrary, decomposed in Engine, and a folder's "Café.m3u"
        //      naming two tracks the stick has. Each track is one entry
        //      for every library: taking the first out leaves the second
        //      in when more is offered, the entries count one a track, and
        //      a cancel never puts a track into some libraries and not the
        //      others.
        {
            // Each finding said, all of them, before the case fails.
            bool held = true;
            const auto check = [&held](bool kept, const char *what) {
                if (!kept) {
                    std::cerr << "case 43l FAILED: " << what << "\n";
                    held = false;
                }
            };
            const std::string nfc = "Caf\u00e9 S3";
            const std::string nfd = "Cafe\u0301 S3";
            const QStringList pioneerOnes{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")};
            const QStringList engineOnly{QStringLiteral("engine")};
            const fs::path spelled = computer / "Spelled";
            writeWav(spelled / "s one.wav", 44100, 193);
            writeWav(spelled / "s two.wav", 44100, 194);
            writeWav(computer / "Spelled More" / "s extra.wav", 44100, 195);
            joinOffer(spelled / "s one.wav");
            joinOffer(spelled / "s two.wav");
            assert(session->stage(std::make_unique<CreatePlaylistChange>(pioneer, engine, nfc, pioneerOnes)));
            assert(session->stage(std::make_unique<CreatePlaylistChange>(pioneer, engine, nfd, engineOnly)));
            controller.resultClosed();
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            assert(session->lastSummary().value("error").toString().isEmpty() && session->pendingCount() == 0);
            std::ofstream(spelled / pathFromUtf8(nfc + ".m3u")) << "s one.wav\ns two.wav\n";
            controller.resultClosed();
            assert(controller.lookForPlaylists(pioneer, engine, {pathToQString(spelled)}));
            assert(lookEnded() && found->count() == 1 && found->refusal().isEmpty());
            assert(found->data(found->index(0), PlaylistImportModel::ClashRole).toBool());
            assert(found->setAnswer(0, 1) && found->ready());
            if (!controller.importWithPlaylists()) {
                std::cerr << "case 43l: " << controller.errorMessage().toStdString() << "\n";
                assert(false);
            }
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
            const auto addsFor = [&](const std::string &file) {
                std::vector<std::shared_ptr<AddToPlaylistChange>> adds;
                for (const auto &change : session->pendingChanges()) {
                    if (const auto add = std::dynamic_pointer_cast<AddToPlaylistChange>(change);
                        add && add->filePath().find(file) != std::string::npos) {
                        adds.push_back(add);
                    }
                }
                return adds;
            };
            int units = 0;
            for (const auto &change : session->pendingChanges()) {
                units += std::dynamic_pointer_cast<AddToPlaylistChange>(change) ? change->unitsWritten() : 0;
            }
            std::cerr << "  43l entries: s one " << addsFor("s one").size() << ", s two " << addsFor("s two").size()
                      << ", counted " << units << "\n";
            check(addsFor("s one").size() == 1 && addsFor("s two").size() == 1, "one entry a track, every library in it");
            check(units == 2, "the entries count one a track");
            const QString description = addsFor("s one").front()->description();
            check(description.count(QString::fromStdString(nfc)) + description.count(QString::fromStdString(nfd)) == 1,
                  "the entry names the playlist once");

            // "Don't add" as the page asks it: every change of the track's row.
            QStringList sOneIds;
            for (const QVariant &value : controller.stagedImport().value("rows").toList()) {
                const QVariantMap row = value.toMap();
                if (QFileInfo(row.value("filePath").toString()).fileName() == QLatin1String("s one.wav")) {
                    sOneIds = row.value("changeIds").toStringList();
                }
            }
            assert(!sOneIds.isEmpty());
            for (const QString &id : sOneIds) {
                assert(controller.dropStagedTrack(id));
            }
            joinOffer(computer / "Spelled More" / "s extra.wav");
            std::cerr << "  43l after taking s one out and offering more: s one " << addsFor("s one").size()
                      << ", s two " << addsFor("s two").size() << "\n";
            check(addsFor("s one").empty(), "the track taken out stays out");
            check(!addsFor("s two").empty(), "the next track is still in the import");

            // Cancelled right after s two's first entry is written.
            const QString first = addsFor("s two").empty() ? QString() : addsFor("s two").front()->id();
            setChangeAppliedHookForTesting([&](const QString &id, SaveContext &ctx) {
                if (id == first) {
                    application::CancellationToken press = ctx.cancel();
                    press.cancel();
                }
            });
            controller.resultClosed();
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            setChangeAppliedHookForTesting({});
            const auto holds = [&](const std::vector<std::string> &files) {
                return std::find(files.begin(), files.end(), "s two.wav") != files.end();
            };
            const bool inRekordbox =
                holds(playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)), nfc));
            const bool inOneLibrary =
                holds(playlistOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)), nfc));
            const bool inEngine = holds(playlistOf(infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()), nfd));
            std::cerr << "  43l cancelled: s two in rekordbox " << inRekordbox << ", OneLibrary " << inOneLibrary
                      << ", Engine " << inEngine << "\n";
            check(inRekordbox == inEngine && inOneLibrary == inEngine, "a cancel takes every library together");
            controller.resultClosed();
            controller.dropStaged();
            session->discard();
            assert(!controller.importWaiting());
            assert(held);
        }
        std::cout << "case 43l (one playlist spelled per library: one entry a track, taken out alone, cancelled whole) OK\n";

        // 43k. Other edits waiting (review S9): the look is refused before
        //      anything is asked, with what waits and what to do.
        {
            assert(session->stage(std::make_unique<SkippingChange>()));
            controller.resultClosed();
            assert(!controller.lookForPlaylists(pioneer, engine, {pathToQString(computer / "Copies")}));
            if (!controller.errorMessage().startsWith(QLatin1String("Save or discard the edits that are waiting first"))
                || controller.lookingForPlaylists() || controller.errorSource() != QLatin1String("import")) {
                std::cerr << "case 43k: \"" << controller.errorMessage().toStdString() << "\"\n";
                assert(false);
            }
            session->discard();
            assert(controller.lookForPlaylists(pioneer, engine, {pathToQString(computer / "Copies")}));
            assert(lookEnded());
            controller.cancelPlaylistLook();
        }
        std::cout << "case 43k (edits waiting: the look refused first, saying so) OK\n";

        // 43e. Not while tracks are imported onto the stick: refused, said.
        assert(controller.importFiles(pioneer, engine, listed, QString(), false));
        assert(controller.busy());
        assert(!controller.lookForPlaylists(pioneer, engine, listed2));
        assert(controller.errorMessage()
                   == QLatin1String("A save or an import is writing to the stick now. Drop the folder again once it "
                                    "has finished."));
        assert(!controller.lookingForPlaylists());
        assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
        controller.resultClosed();
        controller.dropStaged();
        session->discard();
        assert(session->pendingCount() == 0);
        std::cout << "case 43e (a look while an import is prepared: refused with a text) OK\n";

        // 40. Not everything fits on the stick (#359): asked first, nothing
        //     staged or copied until the answer. The room for tracks is set
        //     here (after the reserve for the libraries), as the scratch
        //     disk has more than enough.
        controller.resultClosed();
        session->discard();
        assert(session->pendingCount() == 0);
        writeWav(computer / "NoRoom" / "a small.wav", 44100, 160);
        writeWav(computer / "NoRoom" / "b big.wav", 20 * 44100, 161);
        writeWav(computer / "NoRoom" / "c big.wav", 20 * 44100, 162);
        const QVariantList full{pathToQString(computer / "NoRoom")};
        QSignalSpy asked(&controller, SIGNAL(noRoomAsked()));
        const auto noRoom = [&] { return controller.property("noRoom").toMap(); };
        const auto offerFull = [&] {
            const int before = results.count();
            asked.clear();
            assert(controller.importFiles(pioneer, engine, full, QStringLiteral("No Room"), true));
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
            return results.count() > before;
        };
        const auto onStickNamed = [&](const std::string &name) {
            for (const auto &entry : fs::recursive_directory_iterator(stick.root)) {
                if (entry.path().filename() == pathFromUtf8(name)) {
                    return true;
                }
            }
            return false;
        };

        controller.setRoomForTracksForTesting(1024 * 1024);
        const bool resultShown = offerFull();
        assert(asked.count() == 1 && "the question comes before anything is staged");
        assert(!resultShown && "no result before the answer");
        QVariantMap question = noRoom();
        std::cerr << "  40 asked: fit " << question.value("fit").toInt() << ", left " << question.value("left").toInt()
                  << ", need " << question.value("needBytes").toULongLong() << ", room left "
                  << question.value("roomLeftBytes").toULongLong() << ", reserve "
                  << question.value("reserveBytes").toULongLong() << "\n";
        assert(question.value("fit").toInt() == 1 && question.value("left").toInt() == 2);
        assert(question.value("anythingFits").toBool());
        assert(question.value("reserveBytes").toULongLong() > 0);
        // The numbers add up: what is left does not fit in the room left.
        assert(question.value("roomLeftBytes").toULongLong() < 1024 * 1024);
        assert(question.value("needBytes").toULongLong() > question.value("roomLeftBytes").toULongLong());
        assert(question.value("needBytes").toULongLong() >= 2 * fs::file_size(computer / "NoRoom" / "b big.wav"));
        assert(session->pendingCount() == 0 && controller.stagedCount() == 0);
        assert(!controller.copyingAhead() && !onStickNamed("a small.wav"));
        assert(controller.errorMessage().isEmpty() && "asked, not failed");
        std::cout << "case 40 (not everything fits: asked first, nothing staged or copied) OK\n";

        // 40b. Import nothing (the default, and what Escape does): the
        //      session as it was, and the next offer goes on.
        assert(QMetaObject::invokeMethod(&controller, "importNothing"));
        assert(noRoom().isEmpty());
        QCoreApplication::processEvents();
        assert(session->pendingCount() == 0 && controller.stagedCount() == 0 && !controller.busy());
        assert(!onStickNamed("a small.wav"));
        std::cout << "case 40b (Import nothing: nothing staged, the session as it was) OK\n";

        // 40c. Import what fits: today's result, the rest said as not
        //      fitting, with its size.
        assert(!offerFull() && asked.count() == 1);
        bool started = false;
        const int before = results.count();
        assert(QMetaObject::invokeMethod(&controller, "importWhatFits", Q_RETURN_ARG(bool, started)));
        assert(started);
        assert(waitFor(&controller, &TrackImportController::busyChanged,
                       [&] { return !controller.busy() && results.count() > before; }));
        QVariantMap result = controller.lastResult();
        assert(result.value("staged").toInt() == 1 && controller.stagedCount() == 1);
        assert(session->pendingCount() > 0);
        const QVariantList left = result.value("notImported").toList();
        assert(left.size() == 2);
        for (const QVariant &line : left) {
            const QVariantMap map = line.toMap();
            assert(map.value("name").toString().endsWith(QLatin1String("big.wav")));
            assert(map.value("noRoom").toBool() && !map.value("onStick").toBool());
            assert(map.value("needBytes").toULongLong() > fs::file_size(computer / "NoRoom" / "b big.wav") / 2);
            assert(!map.value("why").toString().isEmpty());
        }
        const QVariantMap said = result.value("noRoom").toMap();
        assert(said.value("fit").toInt() == 1 && said.value("left").toInt() == 2);
        assert(said.value("needBytes").toULongLong() == question.value("needBytes").toULongLong());
        assert(noRoom().isEmpty() && asked.count() == 1 && "asked once only");
        controller.resultClosed();
        session->discard();
        assert(session->pendingCount() == 0);
        std::cout << "case 40c (Import what fits: the fitting track staged, the rest said with sizes) OK\n";

        // 40d. Nothing fits at all: asked, with nothing to import.
        controller.setRoomForTracksForTesting(1000);
        assert(!offerFull() && asked.count() == 1);
        question = noRoom();
        assert(question.value("fit").toInt() == 0 && question.value("left").toInt() == 3);
        assert(!question.value("anythingFits").toBool());
        assert(session->pendingCount() == 0);
        assert(QMetaObject::invokeMethod(&controller, "importNothing"));
        assert(session->pendingCount() == 0 && noRoom().isEmpty());
        std::cout << "case 40d (nothing fits: asked, nothing to import) OK\n";

        // 40e. Everything fits: no question.
        controller.setRoomForTracksForTesting(100ull * 1024 * 1024);
        assert(offerFull() && asked.isEmpty() && noRoom().isEmpty());
        result = controller.lastResult();
        assert(result.value("staged").toInt() == 3 && result.value("noRoom").toMap().isEmpty());
        controller.resultClosed();
        session->discard();
        std::cout << "case 40e (everything fits: no question) OK\n";

        // 40f. Import what fits answers for that drop only: a second drop
        //      into the batch that waits is asked again, counted on its
        //      own, and the tracks let go before are not said again.
        //      Room for both small tracks, not for a big one.
        controller.setRoomForTracksForTesting(2 * 1024 * 1024);
        assert(!offerFull() && asked.count() == 1);
        {
            const int beforeFirst = results.count();
            bool fits = false;
            assert(QMetaObject::invokeMethod(&controller, "importWhatFits", Q_RETURN_ARG(bool, fits)));
            assert(fits);
            assert(waitFor(&controller, &TrackImportController::busyChanged,
                           [&] { return !controller.busy() && results.count() > beforeFirst; }));
        }
        assert(controller.stagedCount() == 1 && session->pendingCount() > 0);
        controller.resultClosed();
        writeWav(computer / "NoRoomToo" / "d small.wav", 11025, 163);
        writeWav(computer / "NoRoomToo" / "e big.wav", 20 * 44100, 164);
        {
            asked.clear();
            const int beforeSecond = results.count();
            assert(controller.importFiles(pioneer, engine, QVariantList{pathToQString(computer / "NoRoomToo")},
                                          QStringLiteral("No Room"), true));
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
            QCoreApplication::processEvents();
            std::cerr << "  40f second drop: asked " << asked.count() << ", results " << results.count() - beforeSecond
                      << "\n";
            assert(asked.count() == 1 && "the second drop is asked too");
            assert(results.count() == beforeSecond && "no result before the answer");
        }
        question = noRoom();
        std::cerr << "  40f asked: fit " << question.value("fit").toInt() << ", left " << question.value("left").toInt()
                  << ", on stick " << question.value("onStick").toInt() << "\n";
        assert(question.value("fit").toInt() == 1 && question.value("left").toInt() == 1 && "the new drop only");
        assert(question.value("needBytes").toULongLong() < 2 * fs::file_size(computer / "NoRoomToo" / "e big.wav"));
        assert(controller.stagedCount() == 1 && "the waiting batch as it was until the answer");
        {
            const int beforeAnswer = results.count();
            bool fits = false;
            assert(QMetaObject::invokeMethod(&controller, "importWhatFits", Q_RETURN_ARG(bool, fits)));
            assert(fits);
            assert(waitFor(&controller, &TrackImportController::busyChanged,
                           [&] { return !controller.busy() && results.count() > beforeAnswer; }));
        }
        result = controller.lastResult();
        {
            const QVariantList notImported = result.value("notImported").toList();
            for (const QVariant &line : notImported) {
                std::cerr << "  40f not imported: " << line.toMap().value("name").toString().toStdString() << "\n";
            }
            assert(notImported.size() == 1);
            assert(notImported.front().toMap().value("name").toString() == QLatin1String("e big.wav"));
            const QVariantMap said = result.value("noRoom").toMap();
            assert(said.value("fit").toInt() == 1 && said.value("left").toInt() == 1);
        }
        assert(controller.stagedCount() == 2);
        controller.resultClosed();
        session->discard();
        assert(session->pendingCount() == 0);
        std::cout << "case 40f (a second drop after Import what fits: asked again, counted on its own) OK\n";

        // 40g. Taking in possible duplicates after Import what fits: the
        //      duplicate does not fit either, so it is asked, not left out
        //      without a word. "dup song.wav" goes on the stick first; the
        //      offer has its name and length, not its bytes.
        controller.setRoomForTracksForTesting(std::nullopt);
        writeWav(computer / "DupFirst" / "dup song.wav", 20 * 44100, 165);
        {
            const int beforeSaved = results.count();
            assert(controller.importFiles(pioneer, engine, QVariantList{pathToQString(computer / "DupFirst")},
                                          QStringLiteral("No Room"), true));
            assert(waitFor(&controller, &TrackImportController::busyChanged,
                           [&] { return !controller.busy() && results.count() > beforeSaved; }));
            controller.resultClosed();
            finished.clear();
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
            std::cerr << "  40g save: " << session->lastSummary().value("error").toString().toStdString() << "\n";
            assert(session->lastSummary().value("error").toString().isEmpty() && session->pendingCount() == 0);
            assert(onStickNamed("dup song.wav"));
        }
        writeWav(computer / "DupAgain" / "dup song.wav", 20 * 44100, 166);
        writeWav(computer / "DupAgain" / "f small.wav", 11025, 167);
        writeWav(computer / "DupAgain" / "g big.wav", 20 * 44100, 168);
        controller.setRoomForTracksForTesting(1024 * 1024);
        {
            asked.clear();
            assert(controller.importFiles(pioneer, engine, QVariantList{pathToQString(computer / "DupAgain")},
                                          QStringLiteral("No Room"), true));
            assert(waitFor(&controller, &TrackImportController::busyChanged, [&] { return !controller.busy(); }));
            assert(asked.count() == 1);
            question = noRoom();
            assert(question.value("fit").toInt() == 1 && question.value("left").toInt() == 1);
            const int beforeAnswer = results.count();
            bool fits = false;
            assert(QMetaObject::invokeMethod(&controller, "importWhatFits", Q_RETURN_ARG(bool, fits)));
            assert(fits);
            assert(waitFor(&controller, &TrackImportController::busyChanged,
                           [&] { return !controller.busy() && results.count() > beforeAnswer; }));
        }
        result = controller.lastResult();
        std::cerr << "  40g first answer: staged " << result.value("staged").toInt() << ", possible duplicates "
                  << result.value("possibleDuplicates").toInt() << "\n";
        assert(result.value("possibleDuplicates").toInt() == 1 && controller.stagedCount() == 1);
        {
            asked.clear();
            const int beforeTaken = results.count();
            assert(controller.importPossibleDuplicates());
            assert(waitUntil([&] {
                return !controller.busy() && (asked.count() > 0 || results.count() > beforeTaken);
            }));
            QCoreApplication::processEvents();
            std::cerr << "  40g taken in: asked " << asked.count() << ", results " << results.count() - beforeTaken
                      << "\n";
            assert(asked.count() == 1 && "the duplicate that does not fit is asked");
            assert(results.count() == beforeTaken);
        }
        question = noRoom();
        std::cerr << "  40g asked: fit " << question.value("fit").toInt() << ", left " << question.value("left").toInt()
                  << "\n";
        assert(question.value("left").toInt() == 1 && "g big.wav, let go before, is not counted again");
        assert(QMetaObject::invokeMethod(&controller, "importNothing"));
        assert(noRoom().isEmpty());
        controller.resultClosed();
        session->discard();
        assert(session->pendingCount() == 0);
        controller.setRoomForTracksForTesting(std::nullopt);
        std::cout << "case 40g (possible duplicates taken in after Import what fits: asked again) OK\n";
    }

    // 41. A "/" in the name of the playlist an import makes is part of its
    //     one title (#324): one top-level playlist in every library. Beside
    //     a playlist in a folder that reads the same it is not made, and a
    //     ";", which parts titles in Engine, is no part of a name.
    if (runs(3)) {
        const testing::EngineChangeStick other = testing::makeEngineChangeStick(fixture, "track_import_controller_slash");
        testing::levelImportCounter(other);
        const QString pioneer41 = other.pioneerPath();
        const QString engine41 = other.enginePath();
        {
            infrastructure::rekordbox::PdbRowWriter rows(
                pathToUtf8(other.pioneer / "rekordbox" / "export.pdb"));
            rows.createPlaylist(rows.createPlaylist(0, "Twin", true), "Set", false);
            assert(rows.commit());
        }
        writeWav(computer / "Slash" / "slash one.wav", 44100, 171);
        const QVariantList one{pathToQString(computer / "Slash")};
        TrackImportController slash;
        slash.setExperimentalEnabled(true);
        LibraryEditSession *its = registry->sessionFor(registry->libraryIdForPath(pioneer41));
        assert(its && its->pendingCount() == 0);
        QSignalSpy answered(&slash, &TrackImportController::resultReady);
        QSignalSpy written(its, &LibraryEditSession::saveFinished);
        assert(!slash.importFiles(pioneer41, engine41, one, QStringLiteral("AC;DC"), true));
        assert(slash.errorMessage() == QStringLiteral("A playlist name cannot hold \";\": Engine DJ uses that character "
                                                      "to tell a name from its folder. Choose another name."));

        assert(slash.importFiles(pioneer41, engine41, one, QStringLiteral("Twin/Set"), true));
        assert(waitUntil([&] { return !slash.busy(); }));
        std::cerr << "  41 twin: " << slash.errorMessage().toStdString() << "\n";
        assert(slash.errorMessage().startsWith(
            QStringLiteral("There is already a playlist or folder that reads \"Twin/Set\" (in rekordbox).")));
        assert(its->pendingCount() == 0);

        assert(slash.importFiles(pioneer41, engine41, one, QStringLiteral("AC/DC"), true));
        assert(waitUntil([&] { return !slash.busy() && answered.count() > 0; }));
        std::cerr << "  41 staged: " << slash.errorMessage().toStdString() << "\n";
        assert(slash.errorMessage().isEmpty() && slash.stagedCount() == 1 && slash.stagedPlaylistIsNew());
        slash.resultClosed();
        its->save();
        assert(waitFor(its, &LibraryEditSession::saveFinished, [&] { return !written.isEmpty(); }));
        assert(its->lastSummary().value("error").toString().isEmpty() && its->pendingCount() == 0);
        const std::vector<std::string> title{"AC/DC"};
        const auto there = playlistWhereaboutsByTitles(pioneer41, engine41, title);
        assert(there.having == there.onStick && there.onStick.size() == 3 && there.folders.isEmpty());
        assert(there.spellingShared.isEmpty() && "no folder AC made of it");
        const std::vector<std::string> expected{"slash one.wav"};
        assert(playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(other.pioneer)), "AC/DC") == expected);
        assert(playlistOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(other.pioneer)), "AC/DC") == expected);
        assert(playlistOf(infrastructure::engine::LibdjinteropEngineReader(other.engineUtf8()), "AC/DC") == expected);
        std::cout << "case 41 (a new playlist's name holding a \"/\": one title in all three libraries) OK\n";

        // 41b. Names that look the same (#512): a new playlist whose name the
        //      stick has with its accents stored another way (as a Mac often
        //      stores it) is refused, as one that reads the same is; one that
        //      differs only in capitals is made, and the result says so.
        {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(other.pioneer / "rekordbox" / "export.pdb"));
            rows.createPlaylist(0, "Cafe\u0301", false);
            rows.createPlaylist(0, "House", false);
            assert(rows.commit());
        }
        writeWav(computer / "Accent" / "accent one.wav", 44100, 173);
        const QVariantList accent{pathToQString(computer / "Accent")};
        const qsizetype answeredBefore = answered.count();
        assert(slash.importFiles(pioneer41, engine41, accent, QStringLiteral("house"), true));
        assert(waitUntil([&] { return !slash.busy() && answered.count() > answeredBefore; }));
        const QString capitalsNote = slash.lastResult().value(QStringLiteral("note")).toString();
        std::cerr << "  41b capitals: " << slash.errorMessage().toStdString() << " | " << capitalsNote.toStdString()
                  << "\n";
        assert(slash.errorMessage().isEmpty() && slash.stagedCount() == 1 && slash.stagedPlaylistIsNew());
        assert(capitalsNote.contains(QLatin1String("\"House\"")) && capitalsNote.contains(QLatin1String("only the capitals differ"))
               && "a name differing only in capitals is made, and said");
        slash.resultClosed();
        its->discard();
        assert(its->pendingCount() == 0);

        assert(slash.importFiles(pioneer41, engine41, accent, QStringLiteral("Caf\u00e9"), true));
        assert(waitUntil([&] { return !slash.busy(); }));
        std::cerr << "  41b accent: " << slash.errorMessage().toStdString() << "\n";
        assert(slash.errorMessage().contains(QLatin1String("accents stored another way"))
               && "the same name, its accents stored another way, is the stick's");
        assert(its->pendingCount() == 0);
        std::cout << "case 41b (a new playlist's name the stick has with its accents stored another way is refused; "
                     "one differing in capitals is made and said) OK\n";
    }

    // 42. A stick whose libraries Create Libraries made (#367): the first
    //     import into them, a folder into a new playlist, then a file into
    //     none, each saved; and Undo Last Save takes the second out.
    if (runs(3)) {
        const fs::path root = testing::scratchRoot() / "track_import_controller_created";
        fs::remove_all(root);
        fs::create_directories(root / "PIONEER");  // which makes it a stick
        const auto made = infrastructure::local::createEmptyLibraries(
            pathToUtf8(root), {}, "2026-12-26", application::NullProgressReporter::instance(),
            application::CancellationToken::none());
        assert(made.errorMessage.empty() && made.stickWritten);
        const QString pioneer42 = pathToQString(root / "PIONEER");
        const QString engine42 = pathToQString(root / "Engine Library");
        writeBeatWav(computer / "First" / "first one.wav", 20, 125.0);
        writeWav(computer / "First" / "first two.wav", 2 * 44100, 181);
        writeWav(computer / "first three.wav", 3 * 44100, 182);

        TrackImportController first;
        first.setExperimentalEnabled(true);
        LibraryEditSession *its = registry->sessionFor(registry->libraryIdForPath(pioneer42));
        assert(its && its->pendingCount() == 0);
        QSignalSpy answered(&first, &TrackImportController::resultReady);
        QSignalSpy written(its, &LibraryEditSession::saveFinished);
        const auto importAndSave = [&](const fs::path &what, const QString &playlist) {
            answered.clear();
            written.clear();
            assert(first.importFiles(pioneer42, engine42, QVariantList{pathToQString(what)}, playlist, !playlist.isEmpty()));
            assert(waitUntil([&] { return !first.busy() && answered.count() > 0; }));
            std::cerr << "  42 staged " << first.stagedCount() << ": " << first.errorMessage().toStdString() << "\n";
            assert(first.errorMessage().isEmpty() && first.stagedCount() > 0);
            first.resultClosed();
            its->save();
            assert(waitFor(its, &LibraryEditSession::saveFinished, [&] { return !written.isEmpty(); }));
            std::cerr << "  42 saved: " << its->lastSummary().value("error").toString().toStdString() << "\n";
            assert(its->lastSummary().value("error").toString().isEmpty() && its->pendingCount() == 0);
        };
        const auto eachLibraryHas = [&](std::size_t tracks) {
            const std::vector<std::string> inOrder{"first one.wav", "first two.wav"};
            infrastructure::rekordbox::KaitaiRekordboxReader device(pathToUtf8(root / "PIONEER"));
            infrastructure::onelibrary::OneLibraryReader one(pathToUtf8(root / "PIONEER"));
            infrastructure::engine::LibdjinteropEngineReader denon(pathToUtf8(root / "Engine Library"));
            assert(device.readAll().size() == tracks && one.readAll().size() == tracks && denon.readAll().size() == tracks);
            assert(playlistOf(device, "First Night") == inOrder && playlistOf(one, "First Night") == inOrder);
            assert(playlistOf(denon, "First Night") == inOrder);
            for (const auto &track : device.readAll()) {
                assert(fs::exists(pathFromUtf8(track.filePath)));
            }
        };
        importAndSave(computer / "First", QStringLiteral("First Night"));
        eachLibraryHas(2);
        importAndSave(computer / "first three.wav", QString());
        eachLibraryHas(3);
        assert(its->canUndo());
        written.clear();
        its->undoLastSave();
        assert(waitFor(its, &LibraryEditSession::saveFinished, [&] { return !written.isEmpty(); }));
        assert(its->lastSummary().value("error").toString().isEmpty());
        eachLibraryHas(2);
        const auto state = infrastructure::engine::readRekordboxImportState(pathToUtf8(root / "Engine Library"),
                                                                           pathToUtf8(root / "PIONEER"));
        assert(state.error.empty() && !state.playerWillOfferImport());
        std::cout << "case 42 (into libraries Seabass made: two in a playlist, one in none, one undone) OK\n";
    }

    std::cout << "track_import_controller_test: all cases passed\n";
    return 0;
}
