// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A track loaded in the player shows its cues, beat grid, waveforms, tempo
// and key as the stick has them once a write on its library is over (#394),
// whichever page wrote them. On a
// copy of tests/fixtures/cue-offsets, whose beats-B-lavc-44100.mp3 is
// DeviceLibrary's 102 and Engine's 107, with a lead-in shift between them.
//
//   formats    written behind it: the cues are those of the row loaded
//              afresh, in all three libraries, names and colours too
//   untouched  the audio hears nothing of it, playing or paused
//   late       an answer for a track that is not loaded any more is dropped
//   writes     several writes, one on another stick, one still going on
//   kept       what cannot be told for certain leaves the cues there are
//   gone       a stick gone by then: the cues stay, and no error is shown
//   save       a save and Undo Last Save, the track open in each library
//   failed     a save that failed: the cues of the stick, as they were
//   another    a save that ends with another track loaded than it began
//   grid       a new analysis written behind it: all of it as the row loaded
//              afresh, told once, and a write that changes nothing not at all
//   grid-writes  a new write stops the read under way; a track loaded during
//              a write
//   grid-kept  a damaged or doubtful analysis leaves the one there is; one
//              that is really gone goes
//   analysed   Analyse Again and its undo, Restore Original Analysis and its
//              undo, the track open in each library
//   rekordbox-mp3-place  a cue set at a place of the player (cuePositionAt(),
//              CuePadChange, #102) while DeviceLibrary's MP3 is loaded: at
//              that sound in all three libraries
//   engine-mp3-place  the same with Engine's MP3 loaded
//   setting-off-place  the same with the correction of MP3s switched off:
//              the player's own number in all three
//   place-known  which files have such a place, and when it is not known
//   snap-on-drawn-grid  the beat nearest to a place of the player (#102): of
//              the grid drawn for the side shown, and of no other
//   overlay-never-written  hot cue pads edited and not saved (setStagedPads(),
//              #102): seen in the cues and by the keys, the stick's cues
//              untouched underneath, told once and nothing read for it
//   overlay-file  they go with the file, not with the side
//   overlay-after-write  taken off as the saved cues come in, in one change
//
// usage: playback_cues_after_write_test FIXTURE_DIR CASE

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QMetaProperty>
#include <QSignalSpy>
#include <QUrl>
#include <QVariantList>
#include <QVariantMap>
#include <sqlite3.h>

#include <djinterop/djinterop.hpp>

#include "application/path_key.hpp"
#include "domain/matching_policy.hpp"
#include "gui/async_request.hpp"
#include "gui/cue_alignment_controller.hpp"
#include "gui/cue_variants.hpp"
#include "gui/edit/changes/cue_pad_change.hpp"
#include "gui/edit/changes/track_field_edit_change.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/original_analysis_controller.hpp"
#include "gui/playback_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_events.hpp"
#include "gui/track_import_controller.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/local/browsed_backup_root.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "nothing_else_running.hpp"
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
using seabass::gui::CueAlignmentController;
using seabass::gui::CuePadChange;
using seabass::gui::EditSessionRegistry;
using seabass::gui::LibraryCatalogCache;
using seabass::gui::LibraryEditSession;
using seabass::gui::OriginalAnalysisController;
using seabass::gui::PlaybackController;
using seabass::gui::TrackImportController;
using seabass::infrastructure::engine::LibdjinteropEngineCueWriter;
using seabass::infrastructure::rekordbox::PdbRowWriter;
using seabass::infrastructure::rekordbox::RekordboxCueWriter;
using seabass::tests::waitUntil;

namespace
{

fs::path g_fixture;

const QString Rekordbox = QStringLiteral("rekordbox");
const QString OneLibrary = QStringLiteral("onelibrary");
const QString Engine = QStringLiteral("engine");

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        std::exit(1);
    }
    std::cout << "  ok: " << what << "\n";
}

// Comes about, or the test ends with what did not.
void checkComes(const std::function<bool()> &done, const std::string &what)
{
    const bool came = waitUntil(done, testing::AnswerLimitMs);
    check(came, came ? what : what + " (not within " + std::to_string(testing::AnswerLimit.count()) + " s)");
}

struct Stick
{
    fs::path root;
    QString rootPath() const { return seabass::gui::pathToQString(root); }
    QString pioneer() const { return seabass::gui::pathToQString(root / "PIONEER"); }
    QString engine() const { return seabass::gui::pathToQString(root / "Engine Library"); }
    QString library(const QString &format) const { return format == Engine ? engine() : pioneer(); }
};

Stick copyStick(const std::string &name)
{
    Stick stick;
    stick.root = testing::scratchRoot() / name;
    fs::remove_all(stick.root);
    fs::create_directories(stick.root.parent_path());
    fs::copy(g_fixture / "stick", stick.root, fs::copy_options::recursive);
    return stick;
}

// The library as Browse lists it now, whatever the cache held.
std::vector<Track> browse(const Stick &stick, const QString &format)
{
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
    return LibraryCatalogCache::instance().tracksFor(format.toStdString(), stick.library(format).toStdString(),
                                                     LibraryCatalogCache::Detail::Cues);
}

struct Row
{
    QString format;
    QString id;
    QString file;
};

Row rowOf(const Stick &stick, const QString &format, const std::string &fileName)
{
    for (const Track &track : browse(stick, format)) {
        if (pathToUtf8(pathFromUtf8(track.filePath).filename()) == fileName) {
            const Row row{format, QString::fromStdString(track.sourceId), QString::fromStdString(track.filePath)};
            check(QFile::exists(row.file), format.toStdString() + "'s " + fileName + " is there to be played");
            return row;
        }
    }
    check(false, format.toStdString() + " lists " + fileName);
    return {};
}

const std::string Lavc = "beats-B-lavc-44100.mp3";
const std::string Lame = "beats-D-lame-44100.mp3";

// The row's cues as a page hands them to the player.
QVariantList listedCues(const Stick &stick, const Row &row)
{
    for (const Track &track : browse(stick, row.format)) {
        if (track.sourceId == row.id.toStdString()) {
            return seabass::gui::cuesToVariant(track.cues);
        }
    }
    check(false, "the row is listed");
    return {};
}

void load(PlaybackController &player, const Stick &stick, const Row &row, const QVariantList &cues, bool plays = false)
{
    player.load(row.format, stick.library(row.format), row.id, row.file, QStringLiteral("title"),
                QStringLiteral("artist"), QString(), cues, QString(), plays);
}

// What the player holds for the row loaded afresh from Browse.
QVariantList freshCues(const Stick &stick, const Row &row)
{
    PlaybackController fresh;
    load(fresh, stick, row, listedCues(stick, row));
    return fresh.cues();
}

// Cues no library has, so that nothing but a read can put the right ones in.
const QVariantList Stale{QVariantMap{{QStringLiteral("kind"), QStringLiteral("hot")},
                                     {QStringLiteral("hotCueNumber"), 7},
                                     {QStringLiteral("positionMs"), 4321.0},
                                     {QStringLiteral("isLoop"), false},
                                     {QStringLiteral("loopEndMs"), 0.0},
                                     {QStringLiteral("color"), QString()},
                                     {QStringLiteral("comment"), QStringLiteral("stale")}}};

// The same cues in the same order: everything exact but the times, which
// one of the two may have from a lead-in kept in the metadata cache.
bool sameCues(const QVariantList &a, const QVariantList &b)
{
    if (a.size() != b.size()) {
        return false;
    }
    for (qsizetype i = 0; i < a.size(); ++i) {
        const QVariantMap x = a[i].toMap();
        const QVariantMap y = b[i].toMap();
        for (const char *exact : {"kind", "hotCueNumber", "isLoop", "color", "comment"}) {
            if (x.value(QLatin1String(exact)) != y.value(QLatin1String(exact))) {
                return false;
            }
        }
        for (const char *time : {"positionMs", "loopEndMs"}) {
            if (std::abs(x.value(QLatin1String(time)).toDouble() - y.value(QLatin1String(time)).toDouble()) > 0.001) {
                return false;
            }
        }
    }
    return true;
}

void checkBecomes(PlaybackController &player, const QVariantList &expected, const std::string &what)
{
    checkComes([&] { return sameCues(player.cues(), expected); }, what);
}

// Everything of the row but its cues, as the player shows it.
struct Shown
{
    QList<qreal> beats;
    QList<int> numbers;
    QVariantList ticks;
    QVariantList waveform;
    QString look;
    double bpm = 0.0;
    QString key;
    QVariantMap detail;
};

Shown shownBy(const PlaybackController &player)
{
    return {player.beatTimesMs(), player.beatNumbers(), player.beatTicksAt(60000, 1200), player.waveform(),
            player.waveformLook(), player.bpm(), player.musicKey(), player.detailWaveform()};
}

// An overview kept on the computer has its levels in 255 steps, one read
// from the stick has not.
bool sameOverview(const Shown &a, const Shown &b)
{
    bool same = a.look == b.look && a.waveform.size() == b.waveform.size();
    for (qsizetype i = 0; same && i < a.waveform.size(); ++i) {
        const QVariantMap x = a.waveform[i].toMap();
        const QVariantMap y = b.waveform[i].toMap();
        same = x.size() == y.size() && !x.isEmpty();
        for (auto band = x.cbegin(); same && band != x.cend(); ++band) {
            same = std::abs(band.value().toDouble() - y.value(band.key()).toDouble()) < 0.003;
        }
    }
    return same;
}

bool sameGrid(const Shown &a, const Shown &b)
{
    return a.beats == b.beats && a.numbers == b.numbers && a.ticks == b.ticks;
}

bool sameShown(const Shown &a, const Shown &b)
{
    return sameGrid(a, b) && sameOverview(a, b) && a.bpm == b.bpm && a.key == b.key && a.detail == b.detail;
}

std::string partsThatDiffer(const Shown &a, const Shown &b)
{
    std::string parts;
    for (const auto &[same, part] : {std::pair{a.beats == b.beats, " beats"}, std::pair{a.numbers == b.numbers, " numbers"},
                                     std::pair{a.ticks == b.ticks, " ticks"}, std::pair{sameOverview(a, b), " overview"},
                                     std::pair{a.bpm == b.bpm, " bpm"}, std::pair{a.key == b.key, " key"},
                                     std::pair{a.detail == b.detail, " detail"}}) {
        parts += same ? "" : part;
    }
    return parts;
}

// Each beat drawn is one kept time by.
void checkOneGrid(const PlaybackController &player, const std::string &what)
{
    const QList<qreal> beats = player.beatTimesMs();
    const QVariantList ticks = player.beatTicksAt(60000, 1200);
    const bool one = std::all_of(ticks.begin(), ticks.end(), [&beats](const QVariant &tick) {
        return beats.contains(tick.toMap().value(QStringLiteral("timeMs")).toDouble());
    });
    check(!beats.isEmpty() && !ticks.isEmpty() && one, what + ": the grid drawn is the one kept time by");
}

// Loaded as Browse loads it, tempo and key as well.
void loadListed(PlaybackController &player, const Stick &stick, const Row &row, bool plays = false)
{
    for (const Track &track : browse(stick, row.format)) {
        if (track.sourceId == row.id.toStdString()) {
            player.load(row.format, stick.library(row.format), row.id, row.file, QStringLiteral("title"),
                        QStringLiteral("artist"), QString(), seabass::gui::cuesToVariant(track.cues), QString(), plays,
                        track.bpm, QString::fromStdString(track.key));
            return;
        }
    }
    check(false, "the row is listed");
}

void askForDetail(PlaybackController &player)
{
    int told = 0;
    QObject context;
    QObject::connect(&player, &PlaybackController::detailWaveformChanged, &context, [&told] { ++told; });
    player.requestDetailWaveform();
    checkComes([&told] { return told > 0; }, "the popup's detail");
}

Shown freshShown(const Stick &stick, const Row &row)
{
    PlaybackController fresh;
    loadListed(fresh, stick, row);
    checkComes([&fresh] { return !fresh.analysisPending(); }, "the row's analysis");
    askForDetail(fresh);
    return shownBy(fresh);
}

void checkShows(PlaybackController &player, const Shown &expected, const std::string &what)
{
    if (!waitUntil([&] { return sameShown(shownBy(player), expected); }, testing::AnswerLimitMs)) {
        check(false, what + ", but for:" + partsThatDiffer(shownBy(player), expected));
    }
    check(true, what);
}

// What the player says of the analysis from here on, and that it loads
// nothing meanwhile.
struct Told
{
    explicit Told(PlaybackController &player)
        : tempoAndKey(&player, player.metaObject()->property(player.metaObject()->indexOfProperty("bpm")).notifySignal())
    {
        QObject::connect(&player, &PlaybackController::loadedAnalysisChanged, &context, [this] { ++analysis; });
        QObject::connect(&player, &PlaybackController::detailWaveformChanged, &context, [this, &player] {
            ++detail;
            emptied += player.detailWaveform().value(QStringLiteral("columns")).toByteArray().isEmpty() ? 1 : 0;
        });
        QObject::connect(&player, &PlaybackController::trackAboutToChange, &context, [this] { ++loads; });
        QObject::connect(&player, &PlaybackController::trackChanged, &context, [this] { ++loads; });
    }
    QSignalSpy tempoAndKey;
    int analysis = 0;
    int detail = 0;
    int emptied = 0;
    int loads = 0;
    QObject context;
};

// Whatever was being read has been, and its answer is in.
void settle()
{
    check(seabass::gui::AsyncWorkers::instance().waitForAll(testing::AnswerLimit),
          "the reads are over within " + std::to_string(testing::AnswerLimit.count()) + " s");
    waitUntil([] { return false; }, 200);
}

// A loop, a memory cue, names and colours: every part of a cue. `atMs`
// tells one writing from the next.
std::vector<CuePoint> dressed(double atMs)
{
    CuePoint drop;
    drop.kind = CuePoint::Kind::Hot;
    drop.hotCueNumber = 1;
    drop.positionMs = atMs;
    drop.color = "#E62828";
    drop.comment = "Drop";
    CuePoint loop = drop;
    loop.hotCueNumber = 2;
    loop.positionMs = atMs + 4000;
    loop.isLoop = true;
    loop.loopEndMs = atMs + 6000;
    loop.comment = "Round";
    CuePoint memory;
    memory.kind = CuePoint::Kind::Memory;
    memory.positionMs = atMs + 1000;
    return {drop, loop, memory};
}

// Written straight to the stick: DeviceLibrary's file is OneLibrary's too.
void writeCues(const Stick &stick, const Row &row, double atMs, const std::vector<CuePoint> &more = {})
{
    std::vector<CuePoint> cues = dressed(atMs);
    cues.insert(cues.end(), more.begin(), more.end());
    if (row.format == Engine) {
        LibdjinteropEngineCueWriter(stick.engine().toStdString()).writeHotCues(row.id.toStdString(), cues);
        return;
    }
    RekordboxCueWriter writer(stick.pioneer().toStdString());
    writer.setWritesCueNames(true);
    const std::string file = pathToUtf8(pathFromUtf8(row.file.toStdString()).filename());
    writer.writeHotCues(rowOf(stick, Rekordbox, file).id.toStdString(), cues);
}

std::string bytesOf(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

void putBytes(const fs::path &file, const std::string &bytes)
{
    std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
    seabass::infrastructure::noteAnalysisFileWritten(pathToUtf8(file));
}

std::uint32_t u32At(const std::string &bytes, std::size_t at)
{
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        value = value << 8 | static_cast<unsigned char>(bytes.at(at + i));
    }
    return value;
}

void putU32(std::string &bytes, std::size_t at, std::uint32_t value)
{
    for (std::size_t i = 0; i < 4; ++i) {
        bytes.at(at + i) = static_cast<char>(value >> (24 - 8 * i) & 0xff);
    }
}

// Where the section begins, and where the next one does.
std::pair<std::size_t, std::size_t> sectionOf(const std::string &file, const std::string &tag)
{
    for (std::size_t at = u32At(file, 4); at + 12 <= file.size(); at += u32At(file, at + 8)) {
        if (file.compare(at, 4, tag) == 0) {
            return {at, at + u32At(file, at + 8)};
        }
    }
    check(false, "the analysis file has a " + tag);
    return {};
}

// The levels of an overview or a detail, each a little other than it was.
void changeLevels(std::string &file, const std::string &tag)
{
    const auto [begin, end] = sectionOf(file, tag);
    for (std::size_t at = begin + u32At(file, begin + 4); at < end; ++at) {
        file[at] = static_cast<char>(file[at] ^ 0x0c);
    }
}

fs::path analysisFileOf(const Stick &stick, const Row &row, const std::string &extension)
{
    for (const Track &track : browse(stick, Rekordbox)) {
        if (track.sourceId == row.id.toStdString()) {
            return stick.root / pathFromUtf8(track.analysisFile.substr(1, track.analysisFile.size() - 4) + extension);
        }
    }
    check(false, "the row names its analysis file");
    return {};
}

void execute(const Stick &stick, const std::string &sql)
{
    sqlite3 *db = nullptr;
    check(sqlite3_open(pathToUtf8(stick.root / "Engine Library" / "Database2" / "m.db").c_str(), &db) == SQLITE_OK,
          "the Engine library opens");
    const int done = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr);
    check(done == SQLITE_OK && sqlite3_changes(db) == 1, sql);
    sqlite3_close(db);
}

// Another grid, overview, tempo and key straight to the stick, and in
// rekordbox's files another detail: Engine's is made from the audio.
void writeAnalysis(const Stick &stick, const Row &row, std::uint32_t laterMs)
{
    if (row.format == Engine) {
        // beats-B-noencoder-44100.mp3's: the same length, its beats elsewhere.
        const std::string where = " WHERE trackId = " + row.id.toStdString();
        execute(stick, "UPDATE PerformanceData SET beatData = (SELECT beatData FROM PerformanceData WHERE trackId = 92), "
                       "overviewWaveFormData = (SELECT overviewWaveFormData FROM PerformanceData WHERE trackId = 92)" + where);
        execute(stick, "UPDATE Track SET bpm = 124, bpmAnalyzed = 124.5, key = 7 WHERE id = " + row.id.toStdString());
        return;
    }
    const fs::path dat = analysisFileOf(stick, row, "DAT");
    std::string file = bytesOf(dat);
    const auto [begin, end] = sectionOf(file, "PQTZ");
    for (std::size_t at = begin + u32At(file, begin + 4); at + 8 <= end; at += 8) {
        file[at + 1] = static_cast<char>(file[at + 1] % 4 + 1);
        putU32(file, at + 4, u32At(file, at + 4) + laterMs);
    }
    changeLevels(file, "PWAV");
    putBytes(dat, file);
    const fs::path ex2 = analysisFileOf(stick, row, "2EX");
    file = bytesOf(ex2);
    changeLevels(file, "PWV6");
    changeLevels(file, "PWV7");
    putBytes(ex2, file);
    PdbRowWriter rows(pathToUtf8(stick.root / "PIONEER" / "rekordbox" / "export.pdb"));
    PdbRowWriter::TrackTempoAndKeyPutBack values;
    values.tempo = 12450;
    values.key = PdbRowWriter::TrackTempoAndKeyPutBack::Key::Named;
    values.keyName = "Bbm";
    check(rows.putBackTrackTempoAndKey(row.id.toUInt(), values) && rows.commit(), "another tempo and key");
}

// One write on the stick, as the registry tells the player of it.
void writeUnder(PlaybackController &player, const Stick &stick, const std::function<void()> &write)
{
    player.setWritePlaces({stick.rootPath()});
    write();
    player.setWritePlaces({});
}

void testFormats()
{
    const Stick stick = copyStick("cues_after_write_formats");
    double at = 1234;
    for (const QString &format : {Rekordbox, OneLibrary, Engine}) {
        const std::string name = format.toStdString();
        const Row row = rowOf(stick, format, Lavc);
        const QVariantList before = freshCues(stick, row);
        PlaybackController player;
        load(player, stick, row, listedCues(stick, row));
        check(sameCues(player.cues(), before), name + ": loaded as listed");
        int told = 0;
        QObject context;
        QObject::connect(&player, &PlaybackController::cuesChanged, &context, [&] { ++told; });
        writeUnder(player, stick, [&] { writeCues(stick, row, at); });
        at += 100;
        // The read is another thread's: its answer comes with the events.
        check(sameCues(player.cues(), before) && told == 0, name + ": nothing read on this thread");
        const QVariantList after = freshCues(stick, row);
        check(!sameCues(before, after), name + ": the stick has other cues");
        const auto any = [&after](const std::function<bool(const QVariantMap &)> &is) {
            return std::any_of(after.begin(), after.end(), [&is](const QVariant &cue) { return is(cue.toMap()); });
        };
        check(any([](const QVariantMap &c) { return c.value("isLoop").toBool() && c.value("loopEndMs").toDouble() > 0; }),
              name + ": a loop among them");
        check(any([](const QVariantMap &c) { return c.value("kind").toString() == QLatin1String("memory"); }),
              name + ": and a memory cue");
        check(any([](const QVariantMap &c) {
                  return c.value("comment").toString() == QLatin1String("Drop") && !c.value("color").toString().isEmpty();
              }), name + ": and a name and a colour");
        checkBecomes(player, after, name + ": as the row loaded afresh");
        check(told == 1, name + ": told once");
        // Written again with nothing changed: nothing to tell.
        writeUnder(player, stick, [] {});
        settle();
        check(sameCues(player.cues(), after) && told == 1, name + ": the same cues are no news");
    }
}

void testUntouched()
{
    const Stick stick = copyStick("cues_after_write_untouched");
    double at = 1100;
    for (const QString &format : {Rekordbox, OneLibrary, Engine}) {
        const Row row = rowOf(stick, format, Lavc);
        for (const bool plays : {true, false}) {
            const std::string name = format.toStdString() + (plays ? ", playing" : ", paused");
            PlaybackController player;
            load(player, stick, row, listedCues(stick, row), plays);
            testing::settleAt(player, 5000, plays);
            testing::Heard heard(player);
            const int serial = player.trackSerial();
            const QUrl source = heard.media->source();
            int loads = 0;
            QObject context;
            QObject::connect(&player, &PlaybackController::trackAboutToChange, &context, [&] { ++loads; });
            QObject::connect(&player, &PlaybackController::trackChanged, &context, [&] { ++loads; });
            const qint64 before = player.position();
            at += 50;
            writeUnder(player, stick, [&] { writeCues(stick, row, at); });
            checkBecomes(player, freshCues(stick, row), name + ": the new cues");
            if (plays) {
                const qint64 then = player.position();
                check(then >= before, name + ": did not go back");
                checkComes([&] { return player.position() >= then + 300; }, name + ": plays on");
            } else {
                waitUntil([] { return false; }, 200);
                check(player.position() == before, name + ": stays where it was");
            }
            check(player.playing() == plays && heard.media->source() == source && heard.nothing(),
                  name + ": the audio heard nothing");
            check(loads == 0 && player.trackSerial() == serial, name + ": nothing was loaded");
        }
    }
}

void testLate()
{
    const Stick stick = copyStick("cues_after_write_late");
    const Row row = rowOf(stick, Rekordbox, Lavc);
    const Row other = rowOf(stick, Rekordbox, Lame);
    const Row engineSide = rowOf(stick, Engine, Lavc);
    const std::vector<std::pair<std::string, std::function<void(PlaybackController &)>>> changes{
        {"another track loaded", [&](PlaybackController &p) { load(p, stick, other, Stale); }},
        {"the same track loaded again", [&](PlaybackController &p) { load(p, stick, row, Stale); }},
        {"the other library's side shown", [&](PlaybackController &p) {
             check(p.switchSide(Engine, stick.engine(), engineSide.id, engineSide.file, QString(), QString(),
                                QString(), Stale), "switched");
         }},
        {"a plain file played", [&](PlaybackController &p) {
             p.loadFile(Rekordbox, stick.pioneer(), other.file, QString(), QString());
         }},
        {"stopped", [&](PlaybackController &p) { p.stop(); }},
    };
    for (const auto &[what, change] : changes) {
        PlaybackController player;
        load(player, stick, row, listedCues(stick, row));
        testing::settleAt(player, 0, false);
        player.setWritePlaces({stick.rootPath()});
        writeCues(stick, row, 1234);
        player.setWritePlaces({});
        change(player);
        const QVariantList has = player.cues();
        const Shown shown = shownBy(player);
        settle();
        check(player.cues() == has && sameShown(shownBy(player), shown), what + ": the late answer is dropped");
    }
}

void testWrites()
{
    const Stick stick = copyStick("cues_after_write_writes");
    const QString here = stick.rootPath();
    const QString elsewhere = seabass::gui::pathToQString(testing::scratchRoot() / "another_stick");
    for (const QString &format : {Rekordbox, Engine}) {
        const std::string name = format.toStdString();
        const Row row = rowOf(stick, format, Lavc);
        PlaybackController player;

        load(player, stick, row, Stale);
        const QVariantList stale = player.cues();
        for (const double at : {1200.0, 1300.0, 1400.0}) {
            writeUnder(player, stick, [&] { writeCues(stick, row, at); });
        }
        checkBecomes(player, freshCues(stick, row), name + ": three writes in a row, the last one's cues");
        settle();
        check(sameCues(player.cues(), freshCues(stick, row)), name + ": and they stay");

        load(player, stick, row, Stale);
        player.setWritePlaces({elsewhere});
        player.setWritePlaces({});
        settle();
        check(player.cues() == stale, name + ": a write on another stick is not this track's");

        player.setWritePlaces({here, elsewhere});
        player.setWritePlaces({elsewhere});
        checkBecomes(player, freshCues(stick, row), name + ": read while another stick is still written");
        player.setWritePlaces({});

        // A write that names no stick may be on this one.
        load(player, stick, row, Stale);
        player.setWritePlaces({QString(), here});
        player.setWritePlaces({QString()});
        settle();
        check(player.cues() == stale, name + ": not read while it may be written");
        player.setWritePlaces({});
        checkBecomes(player, freshCues(stick, row), name + ": read when that write ends too");

        load(player, stick, row, Stale);
        player.setLibraryBusy(true);
        player.setWritePlaces({here});
        player.setWritePlaces({});
        settle();
        check(player.cues() == stale, name + ": not read while a library is busy");
        player.setLibraryBusy(false);
        checkBecomes(player, freshCues(stick, row), name + ": read when it is free");

        // A write that begins ends the read before it.
        load(player, stick, row, Stale);
        player.setWritePlaces({here});
        player.setWritePlaces({});
        player.setWritePlaces({here});
        settle();
        check(player.cues() == stale, name + ": a new write stops the read under way");
        player.setWritePlaces({});
        checkBecomes(player, freshCues(stick, row), name + ": and it is read after that one");
    }
}

// Loaded with cues no library has, then a write: they stay.
void checkKept(const Stick &stick, const Row &row, const std::string &what, const std::function<void()> &write = [] {})
{
    PlaybackController player;
    load(player, stick, row, Stale);
    const QVariantList has = player.cues();
    const QString error = player.errorMessage();
    writeUnder(player, stick, write);
    settle();
    check(player.cues() == has && player.errorMessage() == error, what);
}

void testKept()
{
    for (const QString &format : {Rekordbox, OneLibrary, Engine}) {
        const Stick stick = copyStick("cues_after_write_kept");
        const std::string name = format.toStdString();
        const Row row = rowOf(stick, format, Lavc);
        const Row other = rowOf(stick, format, Lame);
        checkKept(stick, {format, QStringLiteral("99999"), row.file}, name + ": no such row");
        checkKept(stick, {format, QStringLiteral("no number"), row.file}, name + ": no row's id");
        checkKept(stick, {format, other.id, row.file}, name + ": the id is another track's");

        PlaybackController player;
        player.load(format, QString(), row.id, row.file, QString(), QString(), QString(), Stale, QString(), false);
        const QVariantList has = player.cues();
        writeUnder(player, stick, [] {});
        // One that names no stick is on any library, or on none.
        player.setWritePlaces({QString()});
        player.setWritePlaces({});
        settle();
        check(player.cues() == has, name + ": a track of no library");
        player.loadFile(format, stick.library(format), row.file, QString(), QString());
        writeUnder(player, stick, [] {});
        settle();
        check(player.cues().isEmpty(), name + ": a recording");

        check(seabass::infrastructure::local::writeBrowsedBackupMarker(stick.root, stick.root / "backup.zip", stick.root),
              "marked as a browsed backup");
        checkKept(stick, row, name + ": a browsed backup");
        fs::remove(stick.root / seabass::infrastructure::local::BrowsedBackupMarkerName);

        if (format == Engine) {
            execute(stick, "UPDATE PerformanceData SET quickCues = x'0102' WHERE trackId = " + row.id.toStdString());
            checkKept(stick, row, name + ": damaged cues");
        } else {
            // A folder where the .DAT was: hot cues 1 to 3 are in that file
            // alone, and the .EXT read without it would seem to have none.
            std::vector<fs::path> dats;
            for (const auto &entry : fs::recursive_directory_iterator(stick.root / "PIONEER" / "USBANLZ")) {
                if (entry.path().extension() == ".DAT") {
                    dats.push_back(entry.path());
                }
            }
            for (const fs::path &dat : dats) {
                fs::remove(dat);
                fs::create_directory(dat);
            }
            checkKept(stick, row, name + ": one of the two analysis files unreadable");
            for (const auto &entry : fs::recursive_directory_iterator(stick.root / "PIONEER" / "USBANLZ")) {
                if (entry.path().extension() == ".EXT") {
                    std::ofstream(entry.path(), std::ios::binary | std::ios::trunc) << "not an analysis file";
                }
            }
            checkKept(stick, row, name + ": a damaged analysis file");
        }
    }
    // No rate in the row, and no file to ask: a time would be a guess.
    const Stick stick = copyStick("cues_after_write_guess");
    const Row row = rowOf(stick, Engine, Lavc);
    execute(stick, "UPDATE PerformanceData SET trackData = NULL WHERE trackId = " + row.id.toStdString());
    fs::remove(pathFromUtf8(row.file.toStdString()));
    checkKept(stick, row, "engine: cues at a guessed rate");
}

void testGone()
{
    for (const QString &format : {Rekordbox, OneLibrary, Engine}) {
        const Stick stick = copyStick("cues_after_write_gone");
        const std::string name = format.toStdString();
        const Row row = rowOf(stick, format, Lavc);
        const fs::path library = format == Engine ? stick.root / "Engine Library" : stick.root / "PIONEER";

        // Said to be gone while it is read.
        PlaybackController player;
        load(player, stick, row, Stale);
        const QVariantList has = player.cues();
        writeUnder(player, stick, [] {});
        seabass::gui::StickEvents::instance().announceStickGone(stick.rootPath());
        settle();
        check(player.cues() == has && player.errorMessage().isEmpty(), name + ": gone while read, the cues stay");

        // Gone before anyone says so.
        QElapsedTimer took;
        player.setWritePlaces({stick.rootPath()});
        fs::rename(library, stick.root / "pulled");
        took.start();
        player.setWritePlaces({});
        const qint64 ms = took.elapsed();
        settle();
        check(player.cues() == has && player.errorMessage().isEmpty(), name + ": gone before, the cues stay");
        check(ms < 1000, name + ": and nothing waited for it (" + std::to_string(ms) + " ms)");
    }
}

// The player as Main.qml binds it.
void followSaves(PlaybackController &player)
{
    auto *registry = EditSessionRegistry::instance();
    QObject::connect(registry, &EditSessionRegistry::stateChanged, &player,
                     [&player, registry] { player.setWritePlaces(registry->writePlaces()); });
}

LibraryEditSession *sessionOf(const Stick &stick)
{
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(stick.pioneer()));
    check(session != nullptr, "a session");
    session->setLibraryPaths(stick.pioneer(), stick.engine());
    return session;
}

// The listed cues of these rows on their beats, staged.
void stage(CueAlignmentController &c, const Stick &stick, const QStringList &keys)
{
    c.setToleranceMs(100);
    c.scan(stick.pioneer(), stick.engine());
    checkComes([&] { return !c.busy() && c.checked(); }, "the stick is measured");
    for (const QString &key : keys) {
        for (int i = 0; i < c.tracks()->count(); ++i) {
            if (c.tracks()->get(i).value(QStringLiteral("key")).toString() == key) {
                c.setTicked(i, true);
            }
        }
    }
    check(c.stagedCount() == keys.size(), "staged: " + keys.join(QLatin1Char(' ')).toStdString());
}

QVariantMap run(LibraryEditSession *session, const std::function<void()> &start)
{
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    start();
    checkComes([&] { return !finished.isEmpty(); }, "it finished");
    return finished.takeFirst().at(0).toMap();
}

void testSave()
{
    const Stick stick = copyStick("cues_after_write_save");
    struct Open
    {
        Row row;
        QVariantList before;
        std::unique_ptr<PlaybackController> player = std::make_unique<PlaybackController>();
    };
    // One file, open in each of the libraries that list it.
    std::vector<Open> open;
    for (const QString &format : {Rekordbox, OneLibrary, Engine}) {
        Open &one = open.emplace_back();
        one.row = rowOf(stick, format, Lavc);
        one.before = freshCues(stick, one.row);
        load(*one.player, stick, one.row, listedCues(stick, one.row));
        followSaves(*one.player);
    }
    CueAlignmentController c;
    // DeviceLibrary's row alone, then Engine's alone.
    for (const QString &saved : {Rekordbox, Engine}) {
        const QString key = saved + QLatin1Char(':') + open[saved == Engine ? 2 : 0].row.id;
        stage(c, stick, {key});
        LibraryEditSession *session = sessionOf(stick);
        const QVariantMap summary = run(session, [&] { session->save(); });
        check(summary.value("error").toString().isEmpty() && summary.value("written").toInt() == 1,
              "saved: " + summary.value("error").toString().toStdString());
        settle();
        for (Open &one : open) {
            const std::string name = saved.toStdString() + " saved, open in " + one.row.format.toStdString();
            const QVariantList now = freshCues(stick, one.row);
            check(sameCues(one.before, now) == ((one.row.format == Engine) != (saved == Engine)),
                  name + ": moved on the stick in its own library alone");
            checkBecomes(*one.player, now, name + ": where the stick has them");
        }
        checkComes([&] { return !c.busy(); }, "read again");
        check(session->canUndo(), "it can be undone");
        QVariantMap undone = run(session, [&] { session->undoLastSave(); });
        if (!undone.value("undoQuestion").toString().isEmpty()) {
            undone = run(session, [&] { session->undoLastSaveOverAsked(); });
        }
        check(undone.value("error").toString().isEmpty(), "undone: " + undone.value("error").toString().toStdString());
        for (Open &one : open) {
            const std::string name = saved.toStdString() + " undone, open in " + one.row.format.toStdString();
            check(sameCues(freshCues(stick, one.row), one.before), name + ": back on the stick");
            checkBecomes(*one.player, one.before, name + ": and in the player");
        }
        checkComes([&] { return !c.busy(); }, "read again");
    }
}

void testFailed()
{
    const Stick stick = copyStick("cues_after_write_failed");
    const Row row = rowOf(stick, Rekordbox, Lavc);
    const Row oneLibrary = rowOf(stick, OneLibrary, Lavc);
    const QVariantList before = freshCues(stick, row);
    CueAlignmentController c;
    stage(c, stick, {QStringLiteral("rekordbox:") + row.id});
    // Loaded with stale cues: only a read of the stick after the failure
    // gives the ones that were there.
    PlaybackController player;
    PlaybackController inOneLibrary;
    load(player, stick, row, Stale);
    load(inOneLibrary, stick, oneLibrary, Stale);
    followSaves(player);
    followSaves(inOneLibrary);
    // The analysis file does not read back as written: put back.
    int damaged = 0;
    RekordboxCueWriter::setAfterWriteForTesting([&damaged](const std::string &path) {
        if (damaged++ == 0) {
            std::ofstream(pathFromUtf8(path), std::ios::binary | std::ios::app) << "damage";
        }
    });
    LibraryEditSession *session = sessionOf(stick);
    const QVariantMap summary = run(session, [&] { session->save(); });
    RekordboxCueWriter::setAfterWriteForTesting({});
    check(damaged > 0 && summary.value("written").toInt() == 0 && !summary.value("error").toString().isEmpty(),
          "the save failed: " + summary.value("error").toString().toStdString());
    check(sameCues(freshCues(stick, row), before), "the stick is as it was");
    checkBecomes(player, before, "the cues the stick has, as before the save");
    checkBecomes(inOneLibrary, freshCues(stick, oneLibrary), "OneLibrary's row of that file too");
}

void testAnother()
{
    const Stick stick = copyStick("cues_after_write_another");
    const Row row = rowOf(stick, Rekordbox, Lavc);
    const Row other = rowOf(stick, Rekordbox, Lame);
    CueAlignmentController c;
    stage(c, stick, {QStringLiteral("rekordbox:") + row.id});
    PlaybackController player;
    load(player, stick, row, listedCues(stick, row));
    followSaves(player);
    int loaded = 0;
    QObject context;
    QObject::connect(&player, &PlaybackController::writePlacesChanged, &context, [&] {
        if (!player.writePlaces().isEmpty() && loaded++ == 0) {
            load(player, stick, other, Stale);
        }
    });
    LibraryEditSession *session = sessionOf(stick);
    const QVariantMap summary = run(session, [&] { session->save(); });
    check(summary.value("written").toInt() == 1 && loaded > 0, "saved, another track loaded meanwhile");
    checkBecomes(player, freshCues(stick, other), "that track's own cues");
    settle();
    check(player.currentSourceId() == other.id && sameCues(player.cues(), freshCues(stick, other)), "and they stay");
    check(!sameCues(player.cues(), freshCues(stick, row)), "never the saved track's");
}

void testGrid()
{
    const Stick stick = copyStick("cues_after_write_grid");
    for (const QString &format : {Rekordbox, Engine}) {
        const Row row = rowOf(stick, format, Lavc);
        const Shown before = freshShown(stick, row);
        PlaybackController player;
        loadListed(player, stick, row, true);
        askForDetail(player);
        const std::string name = format.toStdString();
        check(sameShown(shownBy(player), before), name + ": loaded as listed");
        checkOneGrid(player, name);
        testing::settleAt(player, 5000, true);
        {
            const testing::Heard heard(player);
            const Told told(player);
            const int serial = player.trackSerial();
            writeUnder(player, stick, [&] { writeAnalysis(stick, row, 37); });
            check(sameShown(shownBy(player), before) && told.analysis + told.detail == 0 && told.tempoAndKey.isEmpty(),
                  name + ": all there until the new one is in");
            const Shown after = freshShown(stick, row);
            check(!sameGrid(before, after) && !sameOverview(before, after) && after.bpm == 124.5 && after.key != before.key,
                  name + ": the stick has another analysis");
            check((after.detail != before.detail) == (format == Rekordbox), name + ": the detail with it, but for Engine's");
            checkShows(player, after, name + ": as the row loaded afresh");
            checkOneGrid(player, name + ", written");
            settle();
            const int details = format == Rekordbox ? 1 : 0;
            check(told.analysis == 1 && told.tempoAndKey.count() == 1 && told.detail == details && told.emptied == 0,
                  name + ": told once");
            // As a rating saved: the row is read, and is as it was.
            writeUnder(player, stick, [] {});
            settle();
            check(told.analysis == 1 && told.tempoAndKey.count() == 1 && told.detail == details, name + ": the same is no news");
            check(sameShown(shownBy(player), after), name + ": and it stays");
            check(told.loads == 0 && player.trackSerial() == serial, name + ": nothing was loaded");
            check(player.playing() && heard.nothing(), name + ": the audio heard nothing");
        }
    }
    // The player draws no grid for a OneLibrary track. Its tempo and key
    // are its row's, not what a page said once.
    const Row row = rowOf(stick, OneLibrary, Lavc);
    const Shown listed = [&] {
        PlaybackController fresh;
        loadListed(fresh, stick, row);
        return shownBy(fresh);
    }();
    PlaybackController player;
    player.load(row.format, stick.library(row.format), row.id, row.file, QString(), QString(), QString(),
                listedCues(stick, row), QString(), false, 99.0, QStringLiteral("stale"));
    const Told told(player);
    writeUnder(player, stick, [] {});
    checkShows(player, listed, "onelibrary: the row's tempo and key");
    settle();
    check(player.beatTimesMs().isEmpty() && player.waveform().isEmpty() && told.analysis == 0 && told.tempoAndKey.count() == 1,
          "onelibrary: and still no grid");
}

void testGridWrites()
{
    for (const QString &format : {Rekordbox, Engine}) {
        const Stick stick = copyStick("cues_after_write_grid_writes");
        const std::string name = format.toStdString();
        const Row row = rowOf(stick, format, Lavc);
        const QStringList here{stick.rootPath()};
        PlaybackController player;
        loadListed(player, stick, row);
        askForDetail(player);
        const Shown before = shownBy(player);
        player.setWritePlaces(here);
        writeAnalysis(stick, row, 37);
        player.setWritePlaces({});
        player.setWritePlaces(here);
        settle();
        check(sameShown(shownBy(player), before), name + ": a new write stops the read under way");

        // One loaded while it goes on has no analysis until it ends.
        PlaybackController during;
        during.setWritePlaces(here);
        loadListed(during, stick, row);
        check(during.analysisPending() && during.beatTimesMs().isEmpty(), name + ": loaded during a write");
        during.requestDetailWaveform();
        during.setWritePlaces({});
        player.setWritePlaces({});
        const Shown after = freshShown(stick, row);
        check(!sameGrid(before, after), name + ": the stick has another grid");
        checkShows(player, after, name + ": read after that one");
        checkShows(during, after, name + ": and so is the one loaded meanwhile");
        settle();
        check(sameShown(shownBy(player), after) && sameShown(shownBy(during), after) && !during.analysisPending(),
              name + ": and it stays");

        // With the popup closed the detail waits for it to open again.
        player.releaseDetailWaveform();
        writeUnder(player, stick, [] {});
        settle();
        check(player.detailWaveform().value(QStringLiteral("columns")).toByteArray().isEmpty(),
              name + ": no detail read for a closed popup");
        askForDetail(player);
        check(sameShown(shownBy(player), after), name + ": and read when it opens");
    }
}

// What the player has with the popup open, then the write: it stays.
void checkShownKept(const Stick &stick, const Row &row, const std::string &what, const std::function<void()> &write)
{
    PlaybackController player;
    loadListed(player, stick, row);
    askForDetail(player);
    const Shown before = shownBy(player);
    check(!before.beats.isEmpty() && !before.waveform.isEmpty(), what + ": an analysis to keep");
    writeUnder(player, stick, write);
    settle();
    const Shown now = shownBy(player);
    check(sameShown(now, before), what + (sameShown(now, before) ? "" : ", lost:" + partsThatDiffer(now, before)));
}

void testGridKept()
{
    {
        const Stick stick = copyStick("cues_after_write_grid_kept");
        const Row row = rowOf(stick, Rekordbox, Lavc);
        const fs::path dat = analysisFileOf(stick, row, "DAT");
        const fs::path ex2 = analysisFileOf(stick, row, "2EX");
        const std::string datBytes = bytesOf(dat);
        const std::string ex2Bytes = bytesOf(ex2);
        const auto kept = [&](const std::string &what, const std::function<void()> &write) {
            checkShownKept(stick, row, "rekordbox: " + what, write);
            putBytes(dat, datBytes);
            fs::remove(ex2);  // the folder of one case below
            putBytes(ex2, ex2Bytes);
        };
        kept("a damaged .DAT", [&] { putBytes(dat, "not an analysis file"); });
        // Cut between two sections: what is left parses.
        kept("a .DAT cut short", [&] { putBytes(dat, datBytes.substr(0, sectionOf(datBytes, "PQTZ").first)); });
        kept("no .DAT", [&] { fs::remove(dat); });
        kept("a damaged .2EX", [&] { putBytes(ex2, "not an analysis file"); });
        // There by its name, and nothing to be read from it.
        kept("a .2EX that cannot be read", [&] {
            fs::remove(ex2);
            fs::create_directory(ex2);
        });

        // Files that are whole and say there is less: that is the news.
        PlaybackController player;
        loadListed(player, stick, row);
        askForDetail(player);
        writeUnder(player, stick, [&] {
            const auto [begin, end] = sectionOf(datBytes, "PQTZ");
            std::string without = datBytes.substr(0, begin) + datBytes.substr(end);
            putU32(without, 8, static_cast<std::uint32_t>(without.size()));
            putBytes(dat, without);
            fs::remove(ex2);
        });
        const Shown less = freshShown(stick, row);
        check(less.beats.isEmpty() && !less.waveform.isEmpty() && less.look == QLatin1String("rekordbox-blue"),
              "rekordbox: the row has no grid and no 3Band waveform now");
        checkShows(player, less, "rekordbox: nor has the player");
        putBytes(dat, datBytes);
        putBytes(ex2, ex2Bytes);

        // The row is another track's by then, or nobody's.
        const Row other = rowOf(stick, Rekordbox, Lame);
        for (const QString &id : {other.id, QStringLiteral("99999")}) {
            PlaybackController wrong;
            loadListed(wrong, stick, row);
            wrong.load(Rekordbox, stick.pioneer(), id, row.file, QString(), QString(), QString(), {}, QString(), false,
                       99.0, QStringLiteral("stale"));
            const Shown has = shownBy(wrong);
            writeUnder(wrong, stick, [&] {
                putBytes(analysisFileOf(stick, other, "DAT"), datBytes);
            });
            settle();
            check(sameShown(shownBy(wrong), has), "rekordbox: not that of row " + id.toStdString());
        }
    }
    {
        const Stick stick = copyStick("cues_after_write_grid_kept");
        const Row row = rowOf(stick, Rekordbox, Lavc);
        PlaybackController player;
        loadListed(player, stick, row);
        askForDetail(player);
        const Shown before = shownBy(player);
        writeAnalysis(stick, row, 37);
        check(seabass::infrastructure::local::writeBrowsedBackupMarker(stick.root, stick.root / "backup.zip", stick.root),
              "marked as a browsed backup");
        writeUnder(player, stick, [] {});
        settle();
        check(sameShown(shownBy(player), before), "rekordbox: a browsed backup");
    }
    for (const std::string column : {"beatData", "overviewWaveFormData", "trackData"}) {
        const Stick stick = copyStick("cues_after_write_grid_kept");
        const Row row = rowOf(stick, Engine, Lavc);
        checkShownKept(stick, row, "engine: a damaged " + column, [&] {
            execute(stick, "UPDATE PerformanceData SET " + column + " = x'0102' WHERE trackId = " + row.id.toStdString());
        });
    }
    // As an undo leaves a row the player never analysed.
    const Stick stick = copyStick("cues_after_write_grid_kept");
    const Row row = rowOf(stick, Engine, Lavc);
    PlaybackController player;
    loadListed(player, stick, row);
    askForDetail(player);
    writeUnder(player, stick, [&] {
        execute(stick, "UPDATE PerformanceData SET beatData = NULL, overviewWaveFormData = NULL, trackData = NULL "
                       "WHERE trackId = " + row.id.toStdString());
    });
    const Shown none = freshShown(stick, row);
    check(none.beats.isEmpty() && none.waveform.isEmpty(), "engine: the row has no analysis now");
    checkShows(player, none, "engine: nor has the player");
}

void testAnalysed()
{
    const Stick stick = copyStick("cues_after_write_analysed");
    // The audio is another encode than rekordbox and Engine analysed, padded
    // to the size the rows record, so a new analysis differs from theirs.
    const std::string name = "beats-B-noencoder-44100.mp3";
    const Row audio = rowOf(stick, Rekordbox, name);
    const fs::path file = pathFromUtf8(audio.file.toStdString());
    const auto recorded = fs::file_size(file);
    fs::copy_file(file.parent_path() / "beats-A-notag-44100.mp3", file, fs::copy_options::overwrite_existing);
    fs::resize_file(file, recorded);

    struct Open
    {
        Row row;
        Shown original;
        std::unique_ptr<PlaybackController> player = std::make_unique<PlaybackController>();
        std::unique_ptr<Told> told;
    };
    std::vector<Open> open;
    for (const QString &format : {Rekordbox, OneLibrary, Engine}) {
        Open &one = open.emplace_back();
        one.row = rowOf(stick, format, name);
        one.original = freshShown(stick, one.row);
        loadListed(*one.player, stick, one.row);
        askForDetail(*one.player);
        followSaves(*one.player);
        one.told = std::make_unique<Told>(*one.player);
    }
    TrackImportController importer;
    OriginalAnalysisController restorer;
    importer.setExperimentalEnabled(true);
    LibraryEditSession *session = sessionOf(stick);
    const auto wentWell = [](const QVariantMap &summary, const std::string &what) {
        check(summary.value("error").toString().isEmpty(), what + ": " + summary.value("error").toString().toStdString());
    };
    const auto analyse = [&] {
        check(importer.analyseTrackAgain(stick.pioneer(), stick.engine(), audio.file), "Analyse Again starts");
        checkComes([&] { return !importer.busy(); }, "it is analysed");
        check(importer.errorMessage().isEmpty() && importer.lastReanalysis().value("analysed").toInt() == 1,
              "one track: " + importer.errorMessage().toStdString());
        importer.setMoveCuesForAll(true);
        wentWell(run(session, [&] { session->save(); }), "Analyse Again saved");
    };
    const auto undo = [&] {
        QVariantMap undone = run(session, [&] { session->undoLastSave(); });
        if (!undone.value("undoQuestion").toString().isEmpty()) {
            undone = run(session, [&] { session->undoLastSaveOverAsked(); });
        }
        wentWell(undone, "undone");
    };
    // The players as the stick is now: the first analysis or another.
    const auto follow = [&](const std::string &what, bool original) {
        for (Open &one : open) {
            const std::string where = what + ", open in " + one.row.format.toStdString();
            const Shown now = freshShown(stick, one.row);
            // The player draws no grid for a OneLibrary track.
            if (one.row.format != OneLibrary) {
                check(sameGrid(now, one.original) == original, where + (original ? ": the first grid" : ": another grid"));
            }
            checkShows(*one.player, now, where + ": as the stick has it");
            check(one.told->loads == 0, where + ": without a load");
        }
    };
    analyse();
    follow("analysed again", false);
    undo();
    follow("Analyse Again undone", true);
    analyse();
    follow("analysed again once more", false);
    check(restorer.restoreOriginalAnalysisOfTrack(stick.pioneer(), stick.engine(), audio.file), "the restore starts");
    checkComes([&] { return !restorer.busy(); }, "it is looked up");
    check(restorer.errorMessage().isEmpty() && restorer.lastRestore().value("staged").toInt() == 1,
          "staged: " + restorer.errorMessage().toStdString());
    restorer.setMoveCuesBackForAll(true);
    wentWell(run(session, [&] { session->save(); }), "Restore Original Analysis saved");
    follow("the original restored", true);
    undo();
    follow("the restore undone", false);
}

// Where the player is when the cue is set, and the pad, which is free in
// every library. The place written ends on a fraction above a half for each
// of the files, so that cutting it off is not rounding it.
constexpr double PressedMs = 5000.6;
constexpr int Pad = 6;

// Where that sound is, worked out by hand from the file's lead-in and not by
// the code under test.
struct Placed
{
    std::string file;
    double ms;             // on rekordbox's timeline, whole
    double engineSamples;  // as m.db stores it, on Engine's
};

// 2257 samples between the two timelines: a silent first frame of 1152, an
// encoder delay of 576 and the decoder's 529. rekordbox skips that frame of a
// file FFmpeg wrote, so 1105 there. Without a tag none.
const Placed Lame44100{Lame, 5052.0, 5052.0 * 44.1 - 2257};
const Placed Lame48000{"beats-D-lame-48000.mp3", 5048.0, 5048.0 * 48.0 - 2257};
const Placed Lavc44100{Lavc, 5026.0, 5026.0 * 44.1 - 1105};
const Placed NoTag44100{"beats-A-notag-44100.mp3", 5001.0, 5001.0 * 44.1};

std::string analysisPathOf(const Stick &stick, const Row &row)
{
    for (const Track &track : browse(stick, row.format)) {
        if (track.sourceId == row.id.toStdString()) {
            return track.analysisFile;
        }
    }
    return {};
}

void checkAt(double is, double expected, double within, const std::string &what)
{
    check(std::abs(is - expected) <= within,
          what + ": at " + std::to_string(is) + ", expected " + std::to_string(expected));
}

// Each file loaded in the player as `loaded` lists it and a cue set there,
// all in one save, then looked for in every library: as it is stored, and as
// the player has it with that library's row loaded.
void checkPlaces(const QString &loaded, const std::vector<Placed> &files, const std::string &name)
{
    const Stick stick = copyStick(name);
    LibraryEditSession *session = sessionOf(stick);
    for (const Placed &placed : files) {
        const Row row = rowOf(stick, loaded, placed.file);
        PlaybackController player;
        load(player, stick, row, listedCues(stick, row));
        const QVariant at = player.cuePositionAt(PressedMs);
        check(at.isValid(), placed.file + ": the place pressed is known");
        checkAt(at.toDouble(), placed.ms, 0.0, placed.file + ": the place pressed, as the write side holds it");
        seabass::gui::PadEdit edit;
        edit.pad = Pad;
        edit.positionMs = at.toDouble();
        const std::string file = row.file.toStdString();
        check(session->stage(std::make_unique<CuePadChange>(
                  stick.pioneer(), stick.engine(), file, placed.file, edit,
                  seabass::gui::findTrackRows(stick.pioneer(), stick.engine(), file), seabass::gui::PadHeld{})),
              placed.file + ": staged");
    }
    const QVariantMap summary = run(session, [&] { session->save(); });
    check(summary.value("error").toString().isEmpty() && summary.value("written").toInt() == static_cast<int>(files.size()),
          "every cue saved, written " + std::to_string(summary.value("written").toInt()) + ": "
              + summary.value("error").toString().toStdString());

    for (const Placed &placed : files) {
        for (const QString &format : {Rekordbox, OneLibrary, Engine}) {
            const Row row = rowOf(stick, format, placed.file);
            const std::string where = placed.file + " in " + format.toStdString();
            if (format == Engine) {
                const auto track =
                    djinterop::engine::load_database(stick.engine().toStdString()).track_by_id(row.id.toLongLong());
                const auto pads = track->hot_cues();
                check(pads.size() >= Pad && pads[Pad - 1], where + ": the pad has a cue");
                checkAt(pads[Pad - 1]->sample_offset, placed.engineSamples, 0.01, where + ": the sample stored");
            } else {
                // Whole milliseconds, in the list of newer and of older players.
                const auto lists = seabass::infrastructure::rekordbox::hotCuePadOf(stick.pioneer().toStdString(),
                                                                                   analysisPathOf(stick, row), Pad);
                check(lists && lists->newer && lists->older, where + ": the pad has a cue");
                checkAt(lists->newer->positionMs, placed.ms, 0.0, where + ": the millisecond stored");
                checkAt(lists->older->positionMs, placed.ms, 0.0, where + ": and for older players");
            }
            // The sound pressed: half a millisecond is the rounding.
            bool shown = false;
            for (const QVariant &value : freshCues(stick, row)) {
                const QVariantMap cue = value.toMap();
                if (cue.value("kind").toString() == QLatin1String("hot") && cue.value("hotCueNumber").toInt() == Pad) {
                    shown = true;
                    checkAt(cue.value("positionMs").toDouble(), PressedMs, 0.501, where + ": where it was pressed");
                }
            }
            check(shown, where + ": the player has it");
        }
    }
}

void testRekordboxMp3Place()
{
    checkPlaces(Rekordbox, {Lame44100, Lame48000, Lavc44100, NoTag44100}, "rekordbox_mp3_place");
}

void testEngineMp3Place()
{
    checkPlaces(Engine, {Lame44100, Lame48000, Lavc44100, NoTag44100}, "engine_mp3_place");
}

void testSettingOffPlace()
{
    MatchingPolicy::setCorrectMp3CueTiming(false);
    checkPlaces(Rekordbox, {{Lame, 5001.0, 5001.0 * 44.1}}, "setting_off_place");
}

void testPlaceKnown()
{
    const Stick stick = copyStick("place_known");
    PlaybackController player;
    const auto place = [&player](double ms) { return player.cuePositionAt(ms); };
    const auto checkIs = [&](double ms, const std::string &what) {
        const QVariant at = place(PressedMs);
        check(at.isValid() && at.toDouble() == ms,
              what + ": " + (at.isValid() ? std::to_string(at.toDouble()) : "not known") + ", expected " + std::to_string(ms));
    };
    const auto checkUnknown = [&](const std::string &what) {
        const QVariant at = place(PressedMs);
        check(!at.isValid(), what + ": not known" + (at.isValid() ? ", but given as " + std::to_string(at.toDouble()) : ""));
    };
    checkUnknown("nothing loaded");

    const Row lame = rowOf(stick, Engine, Lame);
    load(player, stick, lame, {});
    checkIs(5052.0, "an MP3 with a lead-in");
    check(place(-100.0) == QVariant(0.0), "never before the start");
    // Preferences changed while it is loaded: a save goes by the new choice.
    MatchingPolicy::setCorrectMp3CueTiming(false);
    checkIs(5001.0, "the correction switched off after it was loaded");
    load(player, stick, lame, {});
    checkIs(5001.0, "loaded with the correction off");
    MatchingPolicy::setCorrectMp3CueTiming(true);
    checkIs(5052.0, "the correction switched on after it was loaded");

    player.loadFile(Engine, stick.engine(), lame.file, QStringLiteral("recording"), QString());
    checkUnknown("a file no library lists");

    // The fixture's catalogs list a WAV whose file it leaves out; only its
    // name is asked for.
    const fs::path folder = pathFromUtf8(lame.file.toStdString()).parent_path();
    std::ofstream(folder / "beats-ref-44100.wav", std::ios::binary) << "RIFF";
    load(player, stick, rowOf(stick, Rekordbox, "beats-ref-44100.wav"), {});
    checkIs(5001.0, "a file that is no MP3");

    // After one whose shift is known, which must not stand in for its own.
    const Row unreadable = rowOf(stick, Rekordbox, Lavc);
    load(player, stick, lame, {});
    std::ofstream(folder / Lavc, std::ios::binary | std::ios::trunc) << std::string(20000, 'x');
    load(player, stick, unreadable, {});
    checkUnknown("an MP3 whose start cannot be read");
    MatchingPolicy::setCorrectMp3CueTiming(false);
    checkIs(5001.0, "that MP3 with the correction off");
    MatchingPolicy::setCorrectMp3CueTiming(true);

    load(player, stick, lame, {});
    Row gone = lame;
    gone.file += QStringLiteral(".gone.mp3");
    load(player, stick, gone, {});
    checkUnknown("a file that is not there");

    load(player, stick, lame, {});
    player.stop();
    checkUnknown("stopped");
}

// The first beat from the start on, and the last.
std::pair<double, double> beatsWithin(const PlaybackController &player)
{
    const QList<qreal> beats = player.beatTimesMs();
    const auto first = std::find_if(beats.begin(), beats.end(), [](double ms) { return ms >= 0.0; });
    check(first != beats.end(), "a beat in the track");
    const auto end = std::find_if(first, beats.end(), [&](double ms) { return ms > static_cast<double>(player.duration()); });
    return {*first, *std::prev(end)};
}

void checkSnaps(PlaybackController &player, const std::string &what)
{
    checkComes([&player] { return !player.analysisPending() && player.durationSerial() == player.trackSerial(); },
               what + ": loaded");
    check(player.hasDrawnBeats(), what + ": a grid to snap to");
    // Each place in the bar, from both sides of it.
    const QList<qreal> beats = player.beatTimesMs();
    check(beats.size() > 20, what + ": beats");
    for (int i = 10; i < 14; ++i) {
        const double before = beats[i] - beats[i - 1];
        const double after = beats[i + 1] - beats[i];
        for (const double at : {beats[i] - 0.4 * before, beats[i], beats[i] + 0.4 * after}) {
            const QVariant beat = player.nearestBeat(at);
            check(beat.isValid() && beat.toDouble() == beats[i],
                  what + ": beat " + std::to_string(i) + " from " + std::to_string(at));
        }
    }
    const auto [first, last] = beatsWithin(player);
    check(player.nearestBeat(first) == QVariant(first) && player.nearestBeat(last) == QVariant(last),
          what + ": the first beat and the last");
    check(!player.nearestBeat(first - 1.0).isValid(), what + ": free before the first beat");
    check(!player.nearestBeat(last + 1.0).isValid(), what + ": free after the last");
}

void testSnapOnDrawnGrid()
{
    const Stick stick = copyStick("snap_on_drawn_grid");
    const Row row = rowOf(stick, Rekordbox, Lavc);
    const Row engineSide = rowOf(stick, Engine, Lavc);
    // Engine's beats elsewhere than DeviceLibrary's.
    writeAnalysis(stick, engineSide, 0);
    PlaybackController player;
    check(!player.hasDrawnBeats() && !player.nearestBeat(5000).isValid(), "nothing loaded");
    loadListed(player, stick, row);
    checkSnaps(player, "rekordbox");
    const double rekordboxBeat = player.nearestBeat(5000).toDouble();
    check(player.switchSide(Engine, stick.engine(), engineSide.id, engineSide.file, QString(), QString(), QString(), {}),
          "the other side shown");
    checkSnaps(player, "engine");
    check(std::abs(player.nearestBeat(5000).toDouble() - rekordboxBeat) > 1.0, "engine: its own beat, not DeviceLibrary's");

    loadListed(player, stick, rowOf(stick, OneLibrary, Lavc));
    check(!player.hasDrawnBeats() && !player.nearestBeat(5000).isValid(), "onelibrary: no grid is drawn");

    // No sample rate recorded: the player keeps time by a grid at the rate it
    // worked out, and draws none.
    const Row withoutRate = rowOf(stick, Engine, Lame);
    execute(stick, "UPDATE PerformanceData SET trackData = NULL WHERE trackId = " + withoutRate.id.toStdString());
    PlaybackController guessed;
    loadListed(guessed, stick, withoutRate);
    checkComes([&guessed] { return !guessed.analysisPending(); }, "the row without a rate");
    check(!guessed.beatTimesMs().isEmpty() && guessed.beatTicksAt(60000, 1200).isEmpty(), "a grid that is not drawn");
    check(!guessed.hasDrawnBeats() && !guessed.nearestBeat(5000).isValid(), "is none to snap to");

    loadListed(player, stick, row);
    player.stop();
    check(!player.hasDrawnBeats() && !player.nearestBeat(5000).isValid(), "stopped");
}

QVariantMap padEdit(int pad, const char *kind)
{
    return {{QStringLiteral("pad"), pad}, {QStringLiteral("kind"), QString::fromLatin1(kind)}};
}

QVariantMap padEdit(int pad, const char *kind, double positionMs)
{
    QVariantMap edit = padEdit(pad, kind);
    edit.insert(QStringLiteral("positionMs"), positionMs);
    return edit;
}

QVariantMap named(QVariantMap edit, const char *name, const char *color)
{
    edit.insert(QStringLiteral("name"), QString::fromLatin1(name));
    edit.insert(QStringLiteral("color"), QString::fromLatin1(color));
    return edit;
}

// The cue on the pad, or its loop; empty for none.
QVariantMap onPad(const QVariantList &cues, int pad, bool loop = false)
{
    for (const QVariant &value : cues) {
        const QVariantMap cue = value.toMap();
        if (cue.value("kind").toString() == QLatin1String("hot") && cue.value("hotCueNumber").toInt() == pad
            && cue.value("isLoop").toBool() == loop) {
            return cue;
        }
    }
    return {};
}

bool unsaved(const QVariantMap &cue)
{
    return cue.value(QStringLiteral("unsaved")).toBool();
}

// How far the player has a cue of the Lavc file from where it is held (see
// Lavc44100): 1105 samples earlier.
constexpr double LavcShiftMs = -1105.0 / 44.1;

void testOverlayNeverWritten()
{
    const Stick stick = copyStick("overlay_never_written");
    for (const QString &format : {Rekordbox, OneLibrary, Engine}) {
        const std::string name = format.toStdString();
        const Row row = rowOf(stick, format, Lavc);
        writeCues(stick, row, 1234);
        const QVariantList before = freshCues(stick, row);
        PlaybackController player;
        loadListed(player, stick, row);
        checkComes([&player] { return !player.analysisPending(); }, name + ": its analysis");
        testing::settleAt(player, 0, false);
        askForDetail(player);
        const QVariantList stickHas = player.cues();
        const QVariant place = player.cuePositionAt(5000.6);
        const QVariantMap first = onPad(stickHas, 1);
        check(sameCues(stickHas, before) && first.value("comment").toString() == QLatin1String("Drop")
                  && onPad(stickHas, 3).isEmpty() && !onPad(stickHas, 2, true).isEmpty(),
              name + ": a cue on pad 1, a loop on 2, 3 free");

        const Told told(player);
        QSignalSpy cuesTold(&player, &PlaybackController::cuesChanged);
        QSignalSpy seeked(&player, &PlaybackController::seeked);
        const int serial = player.trackSerial();
        const auto lay = [&](const QVariantList &pads) { return player.setStagedPads(row.file, pads); };
        const auto jumpsTo = [&](int pad, qint64 ms, const std::string &what) {
            seeked.clear();
            check(player.jumpToHotCue(pad) && seeked.count() == 1 && seeked.first().first().toLongLong() == ms,
                  what + ": the key goes there");
        };

        const QVariantList edits{padEdit(1, "move", 2000), named(padEdit(3, "set", 3000), "New", "#00FF00")};
        check(lay(edits), name + ": laid over the loaded track");
        check(cuesTold.count() == 1, name + ": told once");
        const QVariantMap moved = onPad(player.cues(), 1);
        const QVariantMap added = onPad(player.cues(), 3);
        checkAt(moved.value("positionMs").toDouble(), 2000 + LavcShiftMs, 0.01, name + ": the moved cue");
        check(unsaved(moved) && moved.value("comment") == first.value("comment") && moved.value("color") == first.value("color"),
              name + ": unsaved, its name and colour kept");
        checkAt(added.value("positionMs").toDouble(), 3000 + LavcShiftMs, 0.01, name + ": the new cue");
        check(unsaved(added) && added.value("comment").toString() == QLatin1String("New")
                  && added.value("color").toString() == QLatin1String("#00FF00"), name + ": with its name and colour");
        check(added.keys() == moved.keys(), name + ": a new cue has every part one of the stick's has");
        check(player.cues().size() == stickHas.size() + 1 && onPad(player.cues(), 2, true) == onPad(stickHas, 2, true),
              name + ": every other cue as it was");
        jumpsTo(1, 1975, name + ": pad 1");
        jumpsTo(3, 2975, name + ": pad 3");
        check(player.stickCues() == stickHas, name + ": the stick's cues are untouched underneath");
        check(player.cuePositionAt(5000.6) == place, name + ": and so is where a cue is written");
        check(lay(edits) && cuesTold.count() == 1, name + ": the same pads are no news");

        // Name and colour alone, then a colour left to the library.
        check(lay({named(padEdit(1, "label"), "Again", "#0000FF")}) && cuesTold.count() == 2, name + ": other pads instead");
        const QVariantMap label = onPad(player.cues(), 1);
        check(label.value("positionMs") == first.value("positionMs") && label.value("comment").toString() == QLatin1String("Again")
                  && label.value("color").toString() == QLatin1String("#0000FF") && unsaved(label),
              name + ": a new name where the cue is");
        check(onPad(player.cues(), 3).isEmpty(), name + ": the pads before are gone");
        check(lay({padEdit(3, "set", 3000)}), name + ": no colour chosen");
        check(onPad(player.cues(), 3).value("color").toString()
                  == (format == Engine ? QStringLiteral("#AA55C4") : QString()), name + ": the one the save gives it");

        // Engine has a loop and a cue side by side on one pad.
        if (format == Engine) {
            check(lay({padEdit(2, "set", 3000)}), name + ": a cue on the loop's pad");
            check(onPad(player.cues(), 2, true) == onPad(stickHas, 2, true), name + ": beside it");
            jumpsTo(2, 2975, name + ": the cue before the loop");
        }
        check(lay({padEdit(2, "clear")}) && player.cues() == stickHas, name + ": no loop is cleared");
        check(lay({padEdit(1, "clear")}) && onPad(player.cues(), 1).isEmpty() && !player.jumpToHotCue(1),
              name + ": a cleared pad is free");

        // What there is nothing to show for.
        QVariantMap nowhere = padEdit(3, "set");
        nowhere.insert(QStringLiteral("positionMs"), QVariant());
        check(lay({padEdit(3, "move", 3000), padEdit(3, "label"), nowhere, padEdit(9, "set", 3000), padEdit(3, "other", 3000)})
                  && player.cues() == stickHas, name + ": no cue to move or name, no place, no such pad");

        // The page's cues come in under the pads.
        check(lay(edits), name + ": laid again");
        cuesTold.clear();
        check(player.takeCues(format, stick.library(format), row.id, {}) && cuesTold.count() == 1
                  && player.stickCues().isEmpty() && player.cues().size() == 1 && unsaved(onPad(player.cues(), 3)),
              name + ": over the stick's new cues too");
        check(player.takeCues(format, stick.library(format), row.id, listedCues(stick, row)) && cuesTold.count() == 2,
              name + ": and over those that were there");
        check(lay({}) && cuesTold.count() == 3 && player.cues() == player.stickCues() && sameCues(player.cues(), before),
              name + ": taken off, the stick's are there");
        settle();
        check(told.analysis + told.detail + told.loads == 0 && told.tempoAndKey.isEmpty() && player.trackSerial() == serial,
              name + ": nothing else changed or was read");
        check(sameCues(freshCues(stick, row), before), name + ": nor on the stick");
    }
}

void testOverlayFile()
{
    const Stick stick = copyStick("overlay_file");
    const Row row = rowOf(stick, Rekordbox, Lavc);
    const Row engineSide = rowOf(stick, Engine, Lavc);
    const Row other = rowOf(stick, Rekordbox, Lame);
    writeCues(stick, row, 1234);
    writeCues(stick, engineSide, 1234);
    const QVariantList pads{padEdit(3, "set", 3000)};
    const auto shows = [](const PlaybackController &p) { return unsaved(onPad(p.cues(), 3)); };
    const auto show = [&](PlaybackController &p, const Stick &on, const Row &side) {
        // The file stays the one that plays, whichever library lists it.
        check(p.switchSide(side.format, on.library(side.format), side.id, row.file, QString(), QString(), QString(),
                           listedCues(stick, side)), "a side shown: " + side.format.toStdString());
    };
    PlaybackController player;
    check(!player.setStagedPads(row.file, pads), "nothing loaded");
    load(player, stick, row, listedCues(stick, row));
    check(!player.setStagedPads(other.file, pads) && !shows(player), "pads of another file are not taken");
    check(player.setStagedPads(row.file, pads) && shows(player), "laid over");
    testing::settleAt(player, 0, false);

    QSignalSpy cuesTold(&player, &PlaybackController::cuesChanged);
    show(player, stick, engineSide);
    check(shows(player) && cuesTold.count() == 1, "still there on the other side, told once");
    checkAt(onPad(player.cues(), 3).value("positionMs").toDouble(), 3000 + LavcShiftMs, 0.01, "at the same sound");
    check(!unsaved(onPad(player.stickCues(), 1)) && onPad(player.stickCues(), 3).isEmpty(), "over that side's own cues");

    // A browsed backup's side of the same audio.
    const Stick backup = copyStick("overlay_file_backup");
    check(seabass::infrastructure::local::writeBrowsedBackupMarker(backup.root, backup.root / "backup.zip", backup.root),
          "marked as a browsed backup");
    show(player, backup, row);
    check(!shows(player) && !player.stickCues().isEmpty() && player.cues() == player.stickCues(), "a backup shows its own cues");
    check(player.setStagedPads(row.file, pads) && !shows(player), "and no pads laid meanwhile");
    show(player, stick, row);
    check(shows(player), "back on the stick they are there");

    load(player, stick, row, listedCues(stick, row));
    check(shows(player), "the same file loaded again");
    load(player, stick, other, listedCues(stick, other));
    check(!shows(player) && player.cues() == player.stickCues(), "another track has none");
    load(player, stick, row, listedCues(stick, row));
    check(!shows(player), "and they do not come back by themselves");

    // Laid by one who hears of the new track: part of that change.
    cuesTold.clear();
    {
        QObject context;
        QObject::connect(&player, &PlaybackController::trackChanged, &context,
                         [&] { player.setStagedPads(row.file, pads); });
        load(player, stick, row, listedCues(stick, row));
    }
    check(shows(player) && cuesTold.count() == 1, "laid as the track is told: told once");

    player.loadFile(Rekordbox, stick.pioneer(), row.file, QString(), QString());
    check(player.cues().isEmpty() && !player.setStagedPads(row.file, pads) && player.cues().isEmpty(),
          "a file no library lists has none");
    load(player, stick, row, listedCues(stick, row));
    check(player.setStagedPads(row.file, pads), "laid over");
    player.stop();
    check(player.cues().isEmpty() && !player.setStagedPads(row.file, pads), "none when stopped");
    load(player, stick, row, listedCues(stick, row));
    check(!shows(player), "nor after it");
}

void testOverlayAfterWrite()
{
    const Stick stick = copyStick("overlay_after_write");
    double at = 1234;
    for (const QString &format : {Rekordbox, OneLibrary, Engine}) {
        const std::string name = format.toStdString();
        const Row row = rowOf(stick, format, Lavc);
        CuePoint added;
        added.kind = CuePoint::Kind::Hot;
        added.hotCueNumber = 3;
        added.positionMs = 3000;
        added.color = "#E62828";
        added.comment = "New";
        writeCues(stick, row, at);
        const QVariantList pads{named(padEdit(3, "set", 3000), "New", "#E62828")};
        PlaybackController player;
        load(player, stick, row, listedCues(stick, row));
        check(player.setStagedPads(row.file, pads), name + ": laid over");

        // Every time the cues are told, whether the pad is taken.
        QList<bool> taken;
        QObject context;
        QObject::connect(&player, &PlaybackController::cuesChanged, &context,
                         [&] { taken.append(!onPad(player.cues(), 3).isEmpty()); });
        QSignalSpy readAgain(&player, &PlaybackController::rowReadAgain);

        // As after a save that failed: nobody takes them off.
        at += 100;
        writeUnder(player, stick, [&] { writeCues(stick, row, at); });
        settle();
        check(readAgain.count() == 1 && readAgain.first().first().toBool() && taken == QList<bool>{true},
              name + ": read again, told once");
        check(unsaved(onPad(player.cues(), 3)) && sameCues(player.stickCues(), freshCues(stick, row)),
              name + ": the pads stay over the new cues");
        writeUnder(player, stick, [] {});
        settle();
        check(readAgain.count() == 2 && taken.size() == 1, name + ": read again with nothing new: said, the cues are no news");

        // Saved: off as the stick's cue is in.
        QObject saved;
        QObject::connect(&player, &PlaybackController::rowReadAgain, &saved, [&](bool cuesRead) {
            check(cuesRead && player.setStagedPads(row.file, {}), name + ": taken off");
        });
        taken.clear();
        writeUnder(player, stick, [&] { writeCues(stick, row, at, {added}); });
        check(unsaved(onPad(player.cues(), 3)) && taken.isEmpty(), name + ": there until the new cues are in");
        settle();
        const QVariantMap now = onPad(player.cues(), 3);
        check(taken == QList<bool>{true}, name + ": one change, and the pad never free");
        check(!unsaved(now) && now.value("comment").toString() == QLatin1String("New")
                  && player.cues() == player.stickCues() && sameCues(player.cues(), freshCues(stick, row)),
              name + ": the stick's own cue");
        checkAt(now.value("positionMs").toDouble(), 3000 + LavcShiftMs, 0.51, name + ": where the pad was");
        at += 100;
    }

    // An answer comes also where there are no cues in it.
    const Row row = rowOf(stick, Rekordbox, Lavc);
    const Row engineSide = rowOf(stick, Engine, Lavc);
    {
        PlaybackController player;
        load(player, stick, Row{Rekordbox, QStringLiteral("99999"), row.file}, Stale);
        QSignalSpy readAgain(&player, &PlaybackController::rowReadAgain);
        writeUnder(player, stick, [] {});
        settle();
        check(readAgain.count() == 1 && !readAgain.first().first().toBool(), "a row that is gone: said, not read");
    }
    {
        PlaybackController player;
        load(player, stick, row, listedCues(stick, row));
        testing::settleAt(player, 0, false);
        QSignalSpy readAgain(&player, &PlaybackController::rowReadAgain);
        writeUnder(player, stick, [] {});
        check(player.switchSide(Engine, stick.engine(), engineSide.id, engineSide.file, QString(), QString(), QString(),
                                listedCues(stick, engineSide)), "the side changed while it is read");
        settle();
        check(readAgain.count() == 1 && !readAgain.first().first().toBool(), "the last side's answer: said, not taken");
    }
    {
        PlaybackController player;
        load(player, stick, row, listedCues(stick, row));
        QSignalSpy readAgain(&player, &PlaybackController::rowReadAgain);
        writeUnder(player, stick, [] {});
        load(player, stick, rowOf(stick, Rekordbox, Lame), {});
        settle();
        check(readAgain.isEmpty(), "another track loaded: nothing said of the last");
    }
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    const std::vector<std::pair<std::string, void (*)()>> cases{
        {"formats", testFormats}, {"untouched", testUntouched}, {"late", testLate},
        {"writes", testWrites}, {"kept", testKept}, {"gone", testGone},
        {"save", testSave}, {"failed", testFailed}, {"another", testAnother},
        {"grid", testGrid}, {"grid-writes", testGridWrites}, {"grid-kept", testGridKept},
        {"analysed", testAnalysed},
        {"rekordbox-mp3-place", testRekordboxMp3Place}, {"engine-mp3-place", testEngineMp3Place},
        {"setting-off-place", testSettingOffPlace}, {"place-known", testPlaceKnown},
        {"snap-on-drawn-grid", testSnapOnDrawnGrid},
        {"overlay-never-written", testOverlayNeverWritten}, {"overlay-file", testOverlayFile},
        {"overlay-after-write", testOverlayAfterWrite}};
    if (argc < 3) {
        std::cerr << "usage: playback_cues_after_write_test FIXTURE_DIR CASE\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    std::cout << std::unitbuf;
    g_fixture = pathFromUtf8(argv[1]);
    const std::string which = argv[2];
    const fs::path scratch = testing::scratchRoot() / ("playback_cues_after_write_" + which);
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
