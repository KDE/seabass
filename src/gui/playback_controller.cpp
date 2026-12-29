// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "playback_controller.hpp"
#include "gui/track_analysis_cache.hpp"
#include "infrastructure/paths/file_times.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <limits>
#include <mutex>
#include <optional>

#include <QAudioBuffer>
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
#include <QAudioBufferOutput>
#include <QAudioOutput>
#include <QMediaPlayer>
#endif
#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QThreadPool>
#include <QUrl>
#include <QVariantMap>

#include "beat_grid_display.hpp"
#include "application/path_key.hpp"
#include "domain/track.hpp"
#include "domain/beat_grid.hpp"
#include "domain/engine_pad_colours.hpp"
#include "domain/matching_policy.hpp"
#include "gui/cue_variants.hpp"
#include "gui/stick_events.hpp"
#include "gui/edit/write_places.hpp"
#if defined(Q_OS_LINUX)
#include "mpris_service.hpp"
#endif
#ifdef SEABASS_HAVE_TAGLIB
#include "gui/local_file_url.hpp"
#include "gui/player_cover_file.hpp"
#include "infrastructure/audio/embedded_artwork.hpp"
#include "infrastructure/audio/taglib_metadata_probe.hpp"
#endif
#include "infrastructure/audio/default_output_follower.hpp"
#include "infrastructure/audio/playback_timeline.hpp"
#include "infrastructure/audio/player_start_guard.hpp"
#include "infrastructure/audio/silent_sound.hpp"
#include "infrastructure/local/browsed_backup_file.hpp"
#include "infrastructure/long_paths.hpp"
#ifdef SEABASS_HAVE_QT_AUDIO
#include "infrastructure/audio/analysis_pcm_source.hpp"
#include "infrastructure/audio/qt_multimedia_detail_waveform.hpp"
#include "domain/audio_detail_waveform.hpp"
#endif
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/engine/libdjinterop_waveform_reader.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/online_only.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_path_index.hpp"
#include "infrastructure/rekordbox/anlz_source_for_root.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/rekordbox_waveform_reader.hpp"
#include "infrastructure/rekordbox/track_files.hpp"
#include <utility>

namespace seabass::gui
{

// What the player was asked and what it did, one line each (#397): a
// trace for a jump no test reproduces, off unless asked for with
// QT_LOGGING_RULES="seabass.playback.info=true". Names a file by its name
// only, never its folders.
Q_LOGGING_CATEGORY(lcPlayback, "seabass.playback", QtWarningMsg)

namespace
{

QString audioNotFoundMessage(const QString &filePath)
{
    if (filePath.isEmpty()) {
        return QStringLiteral("audio file not found");
    }
    // A browsed backup's path is an internal one, and says nothing.
    if (infrastructure::local::BrowsedBackupRoot::atOrAbove(pathFromUtf8(filePath.toStdString()).parent_path())) {
        return QStringLiteral("This track's audio is not in the backup, or the backup cannot be read.");
    }
    return QStringLiteral("audio file not found: ") + filePath;
}

// The format of a track from a folder of this computer (#458): no library,
// so no cues and no analysis, and a file that may be on a sleeping server.
bool isFolder(const QString &format)
{
    return format == QLatin1String("folder");
}

// How long to look for the next file that is there when one is not: a drive
// that has gone takes every file along.
constexpr std::chrono::seconds StepOverTime{5};

bool folderFileExists(const std::string &filePath)
{
    std::error_code ec;
    return std::filesystem::is_regular_file(infrastructure::longPathSafe(pathFromUtf8(filePath)), ec);
}

std::vector<domain::WaveformColumn> decodeForWaveform([[maybe_unused]] const std::string &filePath,
                                                      [[maybe_unused]] const std::function<bool()> &cancelled,
                                                      [[maybe_unused]] const std::function<bool()> &playerWaits)
{
#ifdef SEABASS_HAVE_QT_AUDIO
    constexpr std::size_t Columns = 1000;  // as many as Engine keeps, about
    return domain::overviewOf(infrastructure::audio::audioDetailWaveformBesidePlayback(filePath, cancelled, {.playerWaits = playerWaits}), Columns);
#else
    return {};
#endif
}

QString folderFileNotFoundMessage(const QString &filePath)
{
    return QStringLiteral("This file cannot be opened: %1. It may have been moved or deleted, or its drive may not be "
                          "connected. Open the folder again to list what is there now.")
        .arg(filePath.section(QLatin1Char('/'), -1));  // path-ok: a file's path
}

// A whole list of files that will not play is not tried to its end: with no
// connection, a folder that is only online is one.
constexpr qsizetype MostUnplayableInARow = 20;

QString folderFileUnplayableMessage(const QString &filePath, qsizetype tried)
{
    if (tried > 1) {
        return QStringLiteral("The last %1 files could not be played, so the music stopped here. They may be damaged, or "
                              "of a kind Seabass cannot play, or only online without a connection. Choose another track "
                              "in the list.")
            .arg(tried);
    }
    return QStringLiteral("This file cannot be played: %1. It may be damaged, or of a kind Seabass cannot play. Choose "
                          "another track in the list.")
        .arg(filePath.section(QLatin1Char('/'), -1));  // path-ok: a file's path
}

// For tests: the extract worker's decode check answers "could not check",
// as an error or the decoder stall timeout in the decoder would, and as a
// build with no decoder at all does.
std::atomic<bool> g_forceExtractCheckCouldNotCheck{false};

// Whether this build has a decoder that can check an extract at all: the
// one on FFmpeg's libraries, or Qt Multimedia's (#226). The test hook
// answers false as well, so it forces the whole no-decoder path: the
// availability here and the check's "could not check" alike.
bool extractCheckAvailable()
{
    if (g_forceExtractCheckCouldNotCheck.load()) {
        return false;
    }
#ifdef SEABASS_HAVE_QT_AUDIO
    return infrastructure::audio::analysisDecodingAvailable();
#else
    return false;
#endif
}

// What the app's own decoder gets out of `file` (#226), three-way. The
// player cannot tell the first two apart from the third: Qt's FFmpeg player
// loads an MP3 of a tag plus zeros, zeros as .flac, AND a playable FLAC
// whose STREAMINFO states no length (a piped encoder's) all with a length
// of 0, no error and hasAudio(). The first two decode nothing, the third
// decodes. An error in the decoder, the stall timeout among them, is
// "could not check", not "nothing decodes". A build with no decoder to
// check with says "could not check" as well: the length-0 refusal at the
// player then catches a damaged extract whose load ends with no length,
// a playable one without a stated length among them; an intact one is not
// checked at all and plays.
ExtractDecode extractDecodes(const std::filesystem::path &file)
{
    // The test hook first: it forces the answer a build with no decoder
    // gives, whatever this build has.
    if (g_forceExtractCheckCouldNotCheck.load()) {
        return ExtractDecode::CouldNotCheck;
    }
#ifdef SEABASS_HAVE_QT_AUDIO
    if (!extractCheckAvailable()) {
        return ExtractDecode::CouldNotCheck;
    }
    try {
        const std::unique_ptr<domain::PcmSource> source =
            infrastructure::audio::openAnalysisPcmSource(pathToUtf8(file));
        // A no-frames MP3 the decoder rejects counts as "could not check",
        // and the length-0 refusal catches it.
        if (!source) {
            return ExtractDecode::CouldNotCheck;
        }
        std::vector<float> samples(4096);
        const std::size_t read = source->read(samples);
        if (!source->error().empty() || source->sampleRate() <= 0) {
            return ExtractDecode::CouldNotCheck;
        }
        return read > 0 ? ExtractDecode::Decodes
                        : ExtractDecode::NothingDecodes;
    } catch (const std::exception &) {
        return ExtractDecode::CouldNotCheck;
    }
#else
    (void)file;
    return ExtractDecode::CouldNotCheck;
#endif
}

// The track's analysis -- waveform and beat grid -- from one read of the
// library. See domain::TrackAnalysis for why one.
//
// `pathIndex` is export.pdb's analysis paths for a rekordbox library,
// or null to look the one track up in the database itself.
// The cues as a page hands them, every position moved by `shiftMs` (see
// infrastructure/audio/playback_timeline.hpp): 0 leaves the list as it
// came, so takeCues() still sees an unchanged list as unchanged. A loop's
// end moves with it, and only a loop's: another cue's loopEndMs means
// nothing and is left as it came. Nothing moves before the start of the
// file: a cue inside an MP3's lead-in plays from 0.
QVariantList shiftedCues(const QVariantList &cues, double shiftMs)
{
    if (shiftMs == 0.0) {
        return cues;
    }
    QVariantList shifted;
    shifted.reserve(cues.size());
    for (const QVariant &value : cues) {
        QVariantMap cue = value.toMap();
        const auto move = [&](const QString &key) {
            const auto it = cue.find(key);
            if (it != cue.end() && it->canConvert<double>()) {
                *it = std::max(0.0, it->toDouble() + shiftMs);
            }
        };
        move(QStringLiteral("positionMs"));
        if (cue.value(QStringLiteral("isLoop")).toBool()) {
            move(QStringLiteral("loopEndMs"));
        }
        shifted.append(cue);
    }
    return shifted;
}

// Whether the cue is the one on hot cue pad `pad`. Engine keeps a loop on the
// same pad beside it, which no pad edit touches.
bool isCueOnPad(const QVariant &value, int pad)
{
    const QVariantMap cue = value.toMap();
    return cue.value(QStringLiteral("kind")).toString() == QLatin1String("hot")
        && cue.value(QStringLiteral("hotCueNumber")).toInt() == pad && !cue.value(QStringLiteral("isLoop")).toBool();
}

// A detail waveform as detailWaveform hands it to QML: three bytes a
// column, low, mid and high, 0 to 255. Made in the worker that read it.
QByteArray columnBytes(const domain::DetailWaveform &detail)
{
    QByteArray columns;
    columns.reserve(static_cast<qsizetype>(detail.columns.size() * 3));
    const auto toByte = [](double v) {
        return static_cast<char>(static_cast<unsigned char>(std::lround(std::clamp(v, 0.0, 1.0) * 255.0)));
    };
    for (const domain::WaveformColumn &column : detail.columns) {
        columns.append(toByte(column.low));
        columns.append(toByte(column.mid));
        columns.append(toByte(column.high));
    }
    return columns;
}

domain::TrackAnalysis readAnalysis(const QString &format, const QString &libraryPath, const QString &sourceId,
                                   const infrastructure::rekordbox::AnlzPathIndex *pathIndex = nullptr,
                                   std::size_t detailUpTo = 0)
{
    try {
        if (format == "rekordbox") {
            // Drawn, so rekordbox's 3Band overview where the stick has it;
            // from the computer's cache where the analysis files are as
            // they were (TrackAnalysisCache), so a row costs no stick read.
            return TrackAnalysisCache::shared().rekordboxAnalysis(libraryPath.toStdString(), sourceId.toStdString(),
                                                                  pathIndex);
        }
        if (format == "engine") {
            return infrastructure::engine::readTrackAnalysis(libraryPath.toStdString(), sourceId.toStdString(),
                                                             detailUpTo);
        }
        // Any other format (currently just "onelibrary") has no waveform
        // reader of its own -- stays empty rather than falling into
        // either branch above by default, which used to silently treat
        // an unrecognized format as Engine and could throw trying to
        // open a differently-shaped database as one.
    } catch (const std::exception &) {
        // Called directly on the UI thread (see load()/waveformFor()),
        // not through a background task's own try/catch -- an exception
        // escaping here would crash the app outright instead of just
        // leaving the waveform blank for this one track.
    }
    return {};
}

QVariantList toVariantList(const std::vector<domain::WaveformColumn> &points)
{
    QVariantList waveform;
    for (const auto &col : points) {
        QVariantMap m;
        m["low"] = col.low;
        m["mid"] = col.mid;
        m["high"] = col.high;
        waveform.append(m);
    }
    return waveform;
}

}  // namespace

struct PlaybackController::LandedExtract
{
    infrastructure::local::BrowsedBackupExtract extract;
    // Damaged, and what the app's own decoder found in it (only checked
    // for damaged ones).
    ExtractDecode decode = ExtractDecode::Decodes;
};

// One row as Browse lists it, its cues on rekordbox's timeline, read by the
// readers the catalogs are read with. Nothing when the row is gone or is
// `audioPath`'s no more; a part that cannot be told for certain is left
// out (cues damaged or placed at a guessed sample rate). Throws when the
// library cannot be read. Reads the stick, so never on the GUI thread.
std::optional<PlaybackController::LoadedRow> PlaybackController::readRow(const QString &format,
                                                                         const std::string &libraryPath,
                                                                         const std::string &sourceId,
                                                                         const std::string &audioPath,
                                                                         const application::CancellationToken &cancel)
{
    // A browsed backup is never written.
    if (cancel.cancelled() || infrastructure::local::BrowsedBackupRoot::atOrAbove(pathFromUtf8(libraryPath))) {
        return std::nullopt;
    }
    LoadedRow read;
    if (format == QLatin1String("engine")) {
        infrastructure::engine::LibdjinteropEngineReader reader(libraryPath);
        reader.setSampleRateSource([](const std::string &file) -> std::optional<double> {
            const std::optional<int> rate = infrastructure::audio::sampleRateOfTrack(file);
            return rate ? std::optional<double>(*rate) : std::nullopt;
        });
        const std::optional<domain::Track> row = reader.readTrack(sourceId);
        if (!row || !application::samePath(row->filePath, audioPath) || cancel.cancelled()) {
            return std::nullopt;
        }
        if (!row->cuesDamaged && !domain::anyCueAtAGuess(row->cues)) {
            read.cues = cuesToVariant(row->cues);
        }
        read.analysis = infrastructure::engine::readTrackAnalysis(libraryPath, sourceId, MaximumKeptDetailColumns);
        // Out of a row that is whole, none is what it has.
        if (row->bpm > 0.0 || read.analysis->complete) {
            read.bpm = row->bpm;
        }
        if (!row->key.empty() || read.analysis->complete) {
            read.key = QString::fromStdString(row->key);
        }
        return read;
    }
    const bool oneLibrary = format == QLatin1String("onelibrary");
    const std::optional<infrastructure::rekordbox::TrackFiles> files = oneLibrary
        ? infrastructure::onelibrary::oneLibraryTrackFiles(libraryPath, std::stoll(sourceId))
        : infrastructure::rekordbox::findTrackFiles(libraryPath, static_cast<std::uint32_t>(std::stoul(sourceId)),
                                                    /*tempoAndKey=*/true);
    if (!files || !application::samePath(files->filePath, audioPath) || cancel.cancelled()) {
        return std::nullopt;
    }
    const auto source = infrastructure::rekordbox::anlzSourceForPioneerRoot(libraryPath);
    bool damaged = false;
    const auto cues = infrastructure::rekordbox::readAnalysisFileCues(*source, files->analysisFile, nullptr, &damaged);
    if (cues && !damaged) {
        read.cues = cuesToVariant(*cues);
    }
    // As load(), which reads none for a OneLibrary track.
    if (!oneLibrary) {
        read.analysis = infrastructure::rekordbox::readTrackAnalysis(*source, files->analysisFile,
                                                                     /*threeBandOverview=*/true);
        read.analysisFile = files->analysisFile;
    }
    read.bpm = files->bpm;
    if (files->key) {
        read.key = QString::fromStdString(*files->key);
    }
    return read;
}

PlaybackController::PlaybackController(QObject *parent)
    : QObject(parent), m_folderFileExists(folderFileExists), m_folderWaveformDecoder(decodeForWaveform)
{
    m_folderFileOnlineOnly = [](const std::string &path) { return infrastructure::isOnlineOnly(pathFromUtf8(path)); };
    connect(&m_playerWatch, &QTimer::timeout, this, &PlaybackController::watchPlayer);
    // A little later: a list whose tags are being read changes often.
    m_prepareSoon.setSingleShot(true);
    m_prepareSoon.setInterval(300);
    connect(&m_prepareSoon, &QTimer::timeout, this, &PlaybackController::prepareNextWaveforms);
    connect(this, &PlaybackController::queueChanged, this, [this] {
        if (!m_waveformWantedFor.isEmpty() && !m_prepareSoon.isActive()) {
            m_prepareSoon.start();
        }
    });
    // First of all that listen, so that they find it told already.
    connect(this, &PlaybackController::trackChanged, this, &PlaybackController::tempoAndKeyChanged);
    connect(&StickEvents::instance(), &StickEvents::fileGoing, this, [this](const QString &path) {
        if (!m_preparing.isEmpty() && application::samePath(m_preparing.toStdString(), path.toStdString())) {
            m_notPrepared.append(m_preparing);
            m_folderWaveform.cancel();
            m_preparing.clear();
        }
        if (m_hasTrack && !m_currentFilePath.isEmpty()
            && application::samePath(m_currentFilePath.toStdString(), path.toStdString())) {
            stop();
        }
    });
    // Its extract would play on, and its waveform open the closed backup again.
    connect(&StickEvents::instance(), &StickEvents::browsedBackupClosing, this, [this](const QString &root) {
        if (m_hasTrack && !readRefusedPlaceOf({root}, m_currentFilePath, m_currentLibraryPath).isEmpty()) {
            stop();
        }
    });
}

PlaybackController::~PlaybackController()
{
    dropExtractedAudioFile();
}

void PlaybackController::dropExtractedAudioFile()
{
    m_extractRequest.cancel();
    m_folderCheck.cancel();
    m_folderDetails.cancel();
    endFolderWaveform();
    // Paths that could not be removed the last time (on Windows the
    // player's decoder may still have held the file open): tried again
    // now -- every track change and stop() come through here, and so does
    // the destructor at quit.
    retryPendingExtractRemovals();
    // Whatever the cancelled extract left behind: its worker registers
    // the files it writes in the flight, and a cancel that lands after
    // the worker's last check finds them still registered here, so no
    // completed extract outlives the cancel either (#226). The worker
    // removes its own files when it sees the token; this is the window
    // in between.
    if (m_extractFlight) {
        std::lock_guard<std::mutex> lock(m_extractFlight->mutex);
        m_extractFlight->cancelled = true;
        for (const auto &path : m_extractFlight->files) {
            removeExtractFile(path);
        }
        m_extractFlight->files.clear();
    }
    if (m_extractedAudioFile) {
        // The player may still hold the file open, and on Windows a
        // remove of an open file fails, leaving the extract behind: the
        // source is cleared first, which releases the handle (see
        // stop()). A path that still will not go is kept and retried at
        // the next track change and at quit.
        if (m_player) {
            m_player->setSource(QUrl());
        }
        removeExtractFile(*m_extractedAudioFile);
        m_extractedAudioFile.reset();
    }
    m_playableFilePath.clear();
    // The extract that was loaded is gone: so is the fact that it was
    // damaged, and what its check found (the warning went with the track
    // change or stop).
    m_loadedExtractDamaged = false;
    m_loadedExtractDecode = ExtractDecode::Decodes;
    m_firstLoadedMediaPending = false;
    m_extractRefused = false;
}

void PlaybackController::removeExtractFile(const std::filesystem::path &path)
{
    std::error_code ec;
    std::filesystem::remove(path, ec);
    if (ec) {
        // Already gone is not a failure: only a path that is still there
        // is kept for the next try.
        std::error_code existsEc;
        if (std::filesystem::exists(path, existsEc)) {
            m_extractRemovalsPending.push_back(path);
        }
    }
}

void PlaybackController::retryPendingExtractRemovals()
{
    for (const auto &path : std::exchange(m_extractRemovalsPending, {})) {
        removeExtractFile(path);
    }
}

void PlaybackController::startAudioExtract(const infrastructure::local::BrowsedBackupEntry &entry, bool startPlaying)
{
    m_extractFlight = std::make_shared<infrastructure::local::BrowsedBackupExtractFlight>();
    const auto flight = m_extractFlight;
    // The load's own wish seeds the flag, so the result callback reads one
    // place: a pause() or togglePlay() pressed while the extract runs
    // changes what the extract lands as (#226).
    setPlayWhenExtracted(startPlaying);
    m_extractRequest.start(
        QString::number(m_trackSerial), QString(),
        [entry, flight](application::CancellationToken cancel) {
            LandedExtract landed{infrastructure::local::extractBrowsedBackupFile(entry, cancel, flight)};
            // A damaged extract the player would load with a length of 0
            // and play at 0:00 for ever, or end at once and move the
            // queue on: decoded here first, off the GUI thread. An
            // intact one is not decoded (#226).
            if (landed.extract.damaged && !cancel.cancelled()) {
                landed.decode = extractDecodes(landed.extract.file);
            }
            return landed;
        },
        // Every change of track cancels this request first
        // (dropExtractedAudioFile()), so an answer is the loaded track's.
        {[this, flight](LandedExtract &&landed) {
             auto &extract = landed.extract;
             // The file is this track's now: the flight no longer owns it.
             {
                 std::lock_guard<std::mutex> lock(flight->mutex);
                 flight->files.erase(extract.file);
             }
             // The fact about the file that is loaded, kept until the
             // extract is dropped, apart from the warning (#226).
             m_loadedExtractDamaged = extract.damaged;
             m_loadedExtractDecode = landed.decode;
             m_playableFilePath = QString::fromStdString(pathToUtf8(extract.file));
             m_extractedAudioFile = std::move(extract.file);
             if (landed.decode == ExtractDecode::NothingDecodes) {
                 // Nothing playable in it: refused, not played. The
                 // extract stays this track's until it is dropped, so the
                 // popup's decode of it is still not kept (#226).
                 refuseDamagedExtract();
             } else {
                 // Damaged in the backup but unpacked: it plays, and the
                 // bar warns while this track is loaded (#226).
                 setDamagedInBackup(extract.damaged);
                 // A play() pressed while the extract was still running
                 // is not lost: the extract lands, and it starts. A
                 // pause() pressed meanwhile is not lost either: it lands
                 // paused. The wish stands until the player, which loads
                 // the file first, reports playing: no Play on the key in
                 // between.
                 beginPlayback(m_playableFilePath, m_playWhenExtracted);
             }
             // The popup asked while the extract was still being written
             // and so saw no audio file. Forget that audio-less answer --
             // what is shown stays until the new answer arrives -- and
             // cancel the request that produced it: both asks use this
             // track's serial as their key, so without the cancel the new
             // ask would be served by the still-running one, whose worker
             // captured the empty audio path and would answer audio-less
             // again. An Engine track's detail is made from its audio, so
             // this is done for Engine only; a rekordbox one comes whole
             // from the analysis files. Asking again depends on the popup
             // still wanting it.
             if (m_currentFormat == QLatin1String("engine")) {
                 m_detailRequest.cancel();
                 m_detailSerial = -1;
             }
             if (m_detailWanted) {
                 requestDetailWaveform();
             }
         },
         [this](const QString &message) { audioExtractFailed(message); }, [] {}});
}

void PlaybackController::setPlayWhenExtracted(bool play)
{
    if (m_playWhenExtracted != play) {
        m_playWhenExtracted = play;
        emit playWhenExtractedChanged();
    }
}

void PlaybackController::setDamagedInBackup(bool damaged)
{
    if (m_damagedInBackup != damaged) {
        m_damagedInBackup = damaged;
        emit damagedInBackupChanged();
    }
}

void PlaybackController::audioExtractFailed(const QString &message)
{
    setPlayWhenExtracted(false);
    setErrorMessage(message);
    if (m_player) {
        m_player->setSource(QUrl());
    }
    // No length will come: that is this track's answer.
    markDurationKnown();
}

void PlaybackController::startFolderCheck(const QString &filePath, bool startPlaying, int step)
{
    setPlayWhenExtracted(startPlaying);
    m_folderCheck.restart(
        QString::number(m_trackSerial), QString(),
        [exists = m_folderFileExists, path = filePath.toStdString()](const application::CancellationToken &) {
            FolderCheck check;
            check.found = exists(path);
            // Reads the start of an MP3, which waits for the drive as well.
            check.startMs = check.found ? infrastructure::audio::playerStartMs(path) : 0;
            return check;
        },
        {[this, filePath, step](FolderCheck &&check) {
             if (check.found) {
                 m_playableFilePath = filePath;
                 m_folderWantsPlay = m_playWhenExtracted;
                 beginPlayback(filePath, m_playWhenExtracted, check.startMs);
                 readFolderDetails(filePath);
                 makeFolderWaveform(filePath);
             } else if (step != 0) {
                 stepOverMissingFiles(filePath, step);
             } else {
                 audioExtractFailed(folderFileNotFoundMessage(filePath));
             }
         },
         [this](const QString &message) { audioExtractFailed(message); }, {}});
}

void PlaybackController::readFolderDetails([[maybe_unused]] const QString &filePath)
{
#ifdef SEABASS_HAVE_TAGLIB
    m_folderDetails.restart(
        QString::number(m_trackSerial), QString(),
        [path = filePath.toStdString(), coverAsFile = m_wantsArtworkFile](const application::CancellationToken &cancel) {
            FolderDetails details;
            if (const auto tags = infrastructure::audio::TagLibMetadataProbe().read(path)) {
                details.title = QString::fromStdString(tags->title).trimmed();
                details.artist = QString::fromStdString(tags->artist).trimmed();
                details.hasArtwork = tags->hasArtwork;
            }
            cancel.throwIfCancelled();
            if (details.hasArtwork && coverAsFile) {
                const QString file =
                    writePlayerCover(QByteArray::fromStdString(infrastructure::audio::readEmbeddedArtwork(path)));
                details.coverFile = file.isEmpty() ? QString() : toLocalFileUrl(file.toStdString());
            }
            return details;
        },
        {[this, filePath](FolderDetails &&details) {
             const QString title = details.title.isEmpty() ? m_title : details.title;
             const QString artist = details.artist.isEmpty() ? m_artist : details.artist;
             const QString artwork = details.hasArtwork ? toLocalFileUrl(filePath.toStdString()) : QString();
             // Told apart: the bar blends over to what trackChanged() names.
             if (details.coverFile != m_playerCoverFile) {
                 m_playerCoverFile = details.coverFile;
                 emit artworkFileChanged();
             }
             if (title == m_title && artist == m_artist && artwork == m_artworkPath) {
                 return;
             }
             emit trackAboutToChange();
             m_title = title;
             m_artist = artist;
             m_artworkPath = artwork;
             // The same audio, playing on.
             m_switchingSide = true;
             emit trackChanged();
             m_switchingSide = false;
         },
         // What the list said stands.
         [](const QString &) {}, {}});
#endif
}

bool PlaybackController::waitsForData(int status, bool playing, bool moved)
{
    return status == QMediaPlayer::LoadingMedia || status == QMediaPlayer::StalledMedia
        || status == QMediaPlayer::BufferingMedia || (playing && !moved);
}

void PlaybackController::watchPlayer()
{
    if (!m_folderWaveform.busy() || !m_player) {
        m_playerWatch.stop();
        return;
    }
    // What its buffer holds is not told alike by every backend; that the
    // music does not move on is.
    const QMediaPlayer::MediaStatus status = m_player->mediaStatus();
    const bool playing = m_player->playbackState() == QMediaPlayer::PlayingState;
    const qint64 at = m_player->position();
    const bool moved = m_watchedPosition >= 0 && at != m_watchedPosition;
    m_playerWaits->store(waitsForData(status, playing, moved));
    m_watchedPosition = at;
}

void PlaybackController::makeFolderWaveform(const QString &filePath)
{
    m_waveformWantedFor = filePath;
    m_notPrepared.clear();
    m_watchedPosition = -1;
    m_playerWaits->store(true);  // until it has been seen to play, or to be paused
    m_playerWatch.start(500);
    // Being prepared already: it goes on, for the track loaded now.
    if (m_folderWaveform.busy() && m_preparing == filePath) {
        m_preparing.clear();
        return;
    }
    m_preparing.clear();
    decodeFolderWaveform(filePath);
}

void PlaybackController::endFolderWaveform()
{
    m_waveformWantedFor.clear();
    m_prepareSoon.stop();
    // The one about to be loaded is left to it: see load().
    if (m_preparing.isEmpty() || m_preparing != m_loadingFile) {
        m_folderWaveform.cancel();
        m_preparing.clear();
    }
}

void PlaybackController::prepareNextWaveforms()
{
    // The loaded track's own comes first.
    if (m_waveformWantedFor.isEmpty() || !isFolder(followed().format)
        || (m_folderWaveform.busy() && m_preparing.isEmpty())) {
        return;
    }
    QStringList wanted;
    for (int row = playableRowFrom(currentQueueRow(), +1); row >= 0 && wanted.size() < WaveformsAhead;
         row = playableRowFrom(row, +1)) {
        const QString path = queueValue(row, "filePath").toString();
        if (!m_unplayable.contains(path) && readRefusedPlaceOf(m_readRefusedPlaces, path, {}).isEmpty()) {
            wanted.append(path);
        }
    }
    if (m_folderWaveform.busy() && wanted.contains(m_preparing)) {
        return;
    }
    m_folderWaveform.cancel();
    m_preparing.clear();
    for (const QString &path : std::as_const(wanted)) {
        const bool kept = std::any_of(m_folderWaveforms.begin(), m_folderWaveforms.end(),
                                      [&](const FolderWaveform &one) { return one.path == path; });
        if (!kept && !m_notPrepared.contains(path)) {
            m_preparing = path;
            m_playerWatch.start(500);
            decodeFolderWaveform(path);
            return;
        }
    }
}

void PlaybackController::decodeFolderWaveform(const QString &filePath)
{
    m_folderWaveform.restart(
        filePath, QString(),
        [filePath, ahead = !m_preparing.isEmpty(), onlineOnly = m_folderFileOnlineOnly, decode = m_folderWaveformDecoder,
         kept = m_folderWaveforms, waits = m_playerWaits,
         oneDecode = m_oneDecode](const application::CancellationToken &cancel) {
            // Before the decode: one rewritten during it is made again.
            const QFileInfo info(filePath);
            FolderWaveform made;
            made.path = filePath;
            made.size = info.size();
            made.modifiedMs = info.lastModified().toMSecsSinceEpoch();
            for (const FolderWaveform &one : kept) {
                if (one.path == made.path && one.size == made.size && one.modifiedMs == made.modifiedMs) {
                    return one;
                }
            }
            // Reading it would have it downloaded, for a track that may
            // never be played.
            if (ahead && onlineOnly(filePath.toStdString())) {
                return made;
            }
            // The one before stops within moments of being given up. One that
            // hangs in a read is not waited for for good.
            std::unique_lock<std::timed_mutex> alone(*oneDecode, std::defer_lock);
            for (int tries = 0; tries < 200 && !alone.try_lock_for(std::chrono::milliseconds(10)); ++tries) {
                cancel.throwIfCancelled();
            }
            made.columns = decode(filePath.toStdString(), [&cancel] { return cancel.cancelled(); }, [waits] { return waits->load(); });
            cancel.throwIfCancelled();
            made.decoded = true;
            return made;
        },
        {[this](FolderWaveform &&made) {
             m_preparing.clear();
             m_folderWaveformDecodes += made.decoded ? 1 : 0;
             made.decoded = false;
             std::erase_if(m_folderWaveforms, [&](const FolderWaveform &one) { return one.path == made.path; });
             // None may be the drive's doing, not the file's: tried again
             // the next time.
             if (made.columns.empty()) {
                 m_notPrepared.append(made.path);
             } else {
                 m_folderWaveforms.push_front(made);
             }
             if (m_folderWaveforms.size() > MaximumFolderWaveforms) {
                 m_folderWaveforms.pop_back();
             }
             m_prepareSoon.start();
             if (made.path != m_waveformWantedFor || made.columns.empty()) {
                 return;
             }
             m_waveform = toVariantList(made.columns);
             m_waveformLook = QString::fromLatin1(domain::waveformLookName(domain::WaveformLook::Engine));
             emit loadedAnalysisChanged();
         },
         // It plays without one.
         [this, filePath](const QString &) {
             m_preparing.clear();
             m_notPrepared.append(filePath);
             m_prepareSoon.start();
         },
         {}});
}

void PlaybackController::stepOverMissingFiles(const QString &missingPath, int step)
{
    // The queue as it is now: sorted another way meanwhile, that order counts.
    std::vector<std::pair<QString, std::string>> rows;
    for (int row = playableRowFrom(currentQueueRow(), step); row >= 0; row = playableRowFrom(row, step)) {
        const QString path = queueValue(row, "filePath").toString();
        if (!m_unplayable.contains(path)) {
            rows.emplace_back(queueValue(row, "sourceId").toString(), path.toStdString());
        }
    }
    m_folderCheck.restart(
        QString::number(m_trackSerial), QString(),
        [exists = m_folderFileExists, rows = std::move(rows)](const application::CancellationToken &cancel) {
            const auto until = std::chrono::steady_clock::now() + StepOverTime;
            FolderCheck check;
            for (const auto &[id, path] : rows) {
                cancel.throwIfCancelled();
                if (exists(path)) {
                    check.found = true;
                    check.sourceId = id;
                    break;
                }
                if (std::chrono::steady_clock::now() >= until) {
                    break;
                }
            }
            return check;
        },
        {[this, missingPath, step](FolderCheck &&check) {
             const int row = check.found ? queueRowOf(check.sourceId) : -1;
             if (row < 0) {
                 audioExtractFailed(folderFileNotFoundMessage(missingPath));
                 return;
             }
             m_folderStep = step;
             loadQueueRow(row, m_playWhenExtracted);
             m_folderStep = 0;
         },
         [this](const QString &message) { audioExtractFailed(message); }, {}});
}

void PlaybackController::folderFileFailed(const QString &message)
{
    if (m_folderFailureOf == m_trackSerial) {
        return;  // the player tells of one failure in two signals
    }
    m_folderFailureOf = m_trackSerial;
    // Queued: this runs inside the player's own signals, and what follows
    // loads another file. The status is the final one by then.
    QMetaObject::invokeMethod(
        this,
        [this, serial = m_trackSerial, message] {
            if (serial != m_trackSerial || !m_hasTrack || !m_player) {
                return;
            }
            m_folderFailureOf = -1;
            if (m_player->mediaStatus() == QMediaPlayer::InvalidMedia) {
                stepOverUnplayableFile();
            } else if (!message.isEmpty()) {
                setErrorMessage(message);
            }
        },
        Qt::QueuedConnection);
}

void PlaybackController::stepOverUnplayableFile()
{
    const QString failed = m_currentFilePath;
    const int step = m_loadedFolderStep;
    const bool wantsPlay = m_folderWantsPlay;
    m_unplayable.insert(failed);
    // Picked by hand it stays, and says why. So does the last of a list:
    // it is not begun again from the other end.
    const bool goesOn = step != 0 && isFolder(followed().format) && m_unplayable.size() < MostUnplayableInARow;
    int row = !goesOn ? -1 : playableRowFrom(currentQueueRow(), step);
    while (row >= 0 && m_unplayable.contains(queueValue(row, "filePath").toString())) {
        row = playableRowFrom(row, step);
    }
    if (row < 0) {
        audioExtractFailed(folderFileUnplayableMessage(failed, m_unplayable.size()));
        return;
    }
    m_folderStep = step;
    loadQueueRow(row, wantsPlay);
    m_folderStep = 0;
}

void PlaybackController::beginPlayback(const QString &playablePath, bool startPlaying, std::optional<qint64> startMs)
{
    const QUrl source = QUrl::fromLocalFile(playablePath);
    const bool sameFile = player()->source() == source;
    if (startMs) {
        m_startGuard->setStartMs(*startMs);
    } else {
        m_startGuard->setFile(playablePath);
    }
    // A new load: its first LoadedMedia is the one a length-0 refusal may
    // act on (markDurationKnown() clears this again).
    m_firstLoadedMediaPending = true;
    qCInfo(lcPlayback) << "source" << QFileInfo(playablePath).fileName() << (sameFile ? "(the same file)" : "")
                       << (startPlaying ? "playing" : "paused") << "from status" << m_player->mediaStatus();
    player()->setSource(source);
    // The same file again: setSource() changes nothing and no length
    // is reported again; the one it has is this track's. Only then:
    // for another file the status read here can still be the old
    // one's (stop() left it LoadedMedia, and a backend that loads
    // asynchronously has not moved it to LoadingMedia yet), and the
    // length with it.
    const auto status = m_player->mediaStatus();
    if (sameFile
        && (status == QMediaPlayer::LoadedMedia || status == QMediaPlayer::BufferedMedia
            || status == QMediaPlayer::BufferingMedia || status == QMediaPlayer::EndOfMedia
            || status == QMediaPlayer::InvalidMedia)) {
        markDurationKnown();
    }
    if (startPlaying) {
        m_startGuard->play();
    } else {
        m_player->pause();
    }
}

QMediaPlayer *PlaybackController::player()
{
    if (m_player) {
        return m_player;
    }
    m_player = new QMediaPlayer(this);
    m_audioOutput = new QAudioOutput(this);
    m_audioOutput->setVolume(static_cast<float>(m_volume));
    m_audioOutput->setMuted(infrastructure::audio::soundSilenced());
    m_player->setAudioOutput(m_audioOutput);
    // A speaker or headphones connected later: play on those (#374).
    new infrastructure::audio::DefaultOutputFollower(m_player, m_audioOutput);
    // First on the player's signals: a file is moved past its cut first
    // frame before anything else hears it has loaded (#109).
    m_startGuard = new infrastructure::audio::PlayerStartGuard(m_player, this);

    connect(m_player, &QMediaPlayer::durationChanged, this, &PlaybackController::durationChanged);
    connect(m_player, &QMediaPlayer::durationChanged, this, [this](qint64 duration) {
        qCInfo(lcPlayback) << "length" << duration << "at" << m_player->position();
    });
    connect(m_player, &QMediaPlayer::mediaStatusChanged, this, [this](QMediaPlayer::MediaStatus status) {
        qCInfo(lcPlayback) << "status" << status << "at" << m_player->position();
    });
    connect(m_player, &QMediaPlayer::playbackStateChanged, this, [this](QMediaPlayer::PlaybackState state) {
        qCInfo(lcPlayback) << "state" << state << "at" << m_player->position();
    });
    // The loaded track's length has been reported: a length, or a file
    // that will not give one.
    connect(m_player, &QMediaPlayer::durationChanged, this, [this](qint64 duration) {
        if (duration > 0) {
            markDurationKnown();
        }
    });
    connect(m_player, &QMediaPlayer::mediaStatusChanged, this, [this](QMediaPlayer::MediaStatus status) {
        // Read before markDurationKnown() clears it: the length-0 refusal
        // below covers only the first LoadedMedia after the load, not one
        // after stop() or the end of a track (#226).
        const bool firstLoadedMedia = m_firstLoadedMediaPending;
        if (status == QMediaPlayer::InvalidMedia || status == QMediaPlayer::LoadedMedia) {
            markDurationKnown();
        }
        // Nothing playable in the loaded file: a damaged extract is
        // refused then, not only warned about. A load of one that ended
        // with a length of 0 while its check could not run is that too; a
        // length of 0 alone is not: a FLAC without total_samples loads so
        // and plays, and the extract's worker has already refused one
        // that decodes nothing (#226).
        if (status == QMediaPlayer::InvalidMedia
            || (status == QMediaPlayer::LoadedMedia && firstLoadedMedia && m_player->duration() == 0
                && m_loadedExtractDecode == ExtractDecode::CouldNotCheck)) {
            refuseDamagedExtractIfUnplayable();
        }
        if (status == QMediaPlayer::InvalidMedia && isFolder(m_currentFormat)) {
            folderFileFailed({});
        }
    });
    connect(m_player, &QMediaPlayer::positionChanged, this, &PlaybackController::positionChanged);
    connect(m_player, &QMediaPlayer::playbackStateChanged, this, &PlaybackController::playingChanged);
    // Paused or stopped, no more audio arrives to bring the levels down:
    // without this a display would freeze on the last kick.
    connect(m_player, &QMediaPlayer::playbackStateChanged, this, [this](QMediaPlayer::PlaybackState state) {
        if (state != QMediaPlayer::PlayingState) {
            clearLevels();
        } else {
            setPlayWhenExtracted(false);
        }
    });
    // On to the next track by itself when one ends.
    connect(m_player, &QMediaPlayer::mediaStatusChanged, this, [this](QMediaPlayer::MediaStatus status) {
        // A refused track never "ended": the queue stays on it, with its
        // message, rather than skip it (#226).
        if (status != QMediaPlayer::EndOfMedia || m_extractRefused) {
            return;
        }
        if (libraryBusyAt(followed().libraryPath)) {
            m_advanceWhenLibraryFree = true;   // see writePlaces
        } else if (hasNext()) {
            next();
        }
    });
#if QT_VERSION < QT_VERSION_CHECK(6, 11, 0)
    // Qt 6.8.3's FFmpeg player loads some files and then never starts
    // them: play() reports playing, the position stays at 0, and only a
    // seek sets it going. Every MP3 on a real stick that carries cover art
    // did it, which on the macOS 12 build (Qt 6.8, see
    // tools/macos-monterey-dmg.sh) made Play do nothing. 6.11 plays them
    // as they are. One seek to where the player already is, once the file
    // has loaded, is the same seek a click in the waveform made by hand.
    connect(m_player, &QMediaPlayer::mediaStatusChanged, this, [this](QMediaPlayer::MediaStatus status) {
        // Not only while playing: when a file finishes loading the player
        // has not reported play() back yet, and a seek in place changes
        // nothing for a paused one.
        if (status == QMediaPlayer::LoadedMedia) {
            m_startGuard->seek(m_player->position());
        }
    });
#endif
    // A seek made while the file loaded, made now that it has: the Beat
    // Grids & Waveforms popup's switch to the other library's copy seeks
    // as soon as the length is known, before the file has loaded, and the
    // player started that copy from 0 (#397). After the seek in place
    // above, so the place asked for is the one kept. seeked() is said
    // then, once it has landed. A play pressed while the file loaded the
    // player starts by itself after this, from that place.
    connect(m_player, &QMediaPlayer::mediaStatusChanged, this, [this](QMediaPlayer::MediaStatus status) {
        if (status == QMediaPlayer::LoadedMedia || status == QMediaPlayer::BufferedMedia) {
            if (m_seekWhenLoadedMs >= 0) {
                const qint64 at = m_startGuard->seek(std::exchange(m_seekWhenLoadedMs, -1));
                qCInfo(lcPlayback) << "kept seek made" << at;
                emit seeked(at);
            }
        } else if (status == QMediaPlayer::InvalidMedia || status == QMediaPlayer::NoMedia) {
            m_seekWhenLoadedMs = -1;
        }
    });
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    m_bufferOutput = new QAudioBufferOutput(this);
    m_player->setAudioBufferOutput(m_bufferOutput);
    // Queued onto this thread by the context object: the player hands
    // buffers over from its own.
    connect(m_bufferOutput, &QAudioBufferOutput::audioBufferReceived, this, &PlaybackController::meterBuffer);
#endif
    connect(m_player, &QMediaPlayer::errorOccurred, this, [this](QMediaPlayer::Error, const QString &message) {
        setPlayWhenExtracted(false);
        if (isFolder(m_currentFormat)) {
            folderFileFailed(message);
        } else if (!refuseDamagedExtractIfUnplayable()) {
            setErrorMessage(message);
        }
    });
    return m_player;
}

bool PlaybackController::refuseDamagedExtractIfUnplayable()
{
    // A damaged extract the player finds nothing playable in (length 0,
    // only zero bytes, for example) is refused with the message the track
    // had before a damaged entry was played, instead of only warned about,
    // in every build: where no decoder could check the extract, this is
    // the only refusal (#226).
    if (!m_loadedExtractDamaged || !m_player || m_player->duration() > 0) {
        return false;
    }
    if (!m_extractRefused) {
        refuseDamagedExtract();
    }
    return true;
}

void PlaybackController::forceExtractCheckCouldNotCheckForTesting(bool force)
{
    g_forceExtractCheckCouldNotCheck.store(force);
}

void PlaybackController::refuseDamagedExtract()
{
    m_extractRefused = true;
    setPlayWhenExtracted(false);
    // Only the warning goes: the extract stays marked damaged until it is
    // dropped, so a popup decode of it is not kept under the intact
    // entry's key (#226).
    setDamagedInBackup(false);
    setErrorMessage(QString::fromStdString(infrastructure::local::browsedBackupAudioUnreadableMessage()));
    // No length will come: that is this track's answer.
    markDurationKnown();
    // Stopped and unloaded, as audioExtractFailed() does: a refusal beside
    // a Pause key "playing" at 0:00 is no refusal. Queued, because this
    // runs inside the player's own status and error signals; dropped when
    // the track has changed by then.
    const int serial = m_trackSerial;
    QMetaObject::invokeMethod(
        this,
        [this, serial] {
            if (serial != m_trackSerial || !m_extractRefused || !m_player) {
                return;
            }
            m_player->stop();
            m_player->setSource(QUrl());
        },
        Qt::QueuedConnection);
}

qint64 PlaybackController::duration() const
{
    return m_player ? m_player->duration() : 0;
}

qint64 PlaybackController::position() const
{
    return m_player ? m_player->position() : 0;
}

bool PlaybackController::playing() const
{
    return m_player && m_player->playbackState() == QMediaPlayer::PlayingState;
}

void PlaybackController::setVolume(qreal volume)
{
    const qreal bounded = qBound(0.0, volume, 1.0);
    if (bounded == m_volume) {
        return;
    }
    m_volume = bounded;
    if (m_audioOutput) {
        m_audioOutput->setVolume(static_cast<float>(m_volume));
    }
    emit volumeChanged();
}

void PlaybackController::load(const QString &format, const QString &libraryPath, const QString &sourceId,
                               const QString &filePath, const QString &title, const QString &artist,
                               const QString &artworkPath, const QVariantList &cues,
                               const QString &fallbackArtworkPath, bool startPlaying, double bpm, const QString &key)
{
    // Nothing from a stick a restore is replacing (#342): its files are
    // being overwritten. What plays now plays on.
    if (refusedByRestore(filePath, libraryPath)) {
        return;
    }
    // A row of the queue that stands for no track the library has read (a
    // track an import has not saved yet, or one it saved before the stick
    // was read again) is nothing to play: its id is no library's.
    // Asked of both lists: a library's own waits while a kept one plays.
    for (const Queue *queue : {&m_kept, &m_queue}) {
        if (!queue->of(format, libraryPath)) {
            continue;
        }
        const QHash<int, QByteArray> roles = queue->model->roleNames();
        const int role = roles.key("sourceId", -1);
        const int unreadable = roles.key("unreadable", -1);
        const int rows = queue->model->rowCount();
        for (int row = 0; role >= 0 && unreadable >= 0 && row < rows; ++row) {
            const QModelIndex at = queue->model->index(row, 0);
            if (queue->model->data(at, role).toString() == sourceId) {
                if (queue->model->data(at, unreadable).toBool()) {
                    return;
                }
                break;
            }
        }
    }
    qCInfo(lcPlayback) << "load" << format << sourceId << QFileInfo(filePath).fileName()
                       << (startPlaying ? "playing" : "paused") << "was at" << position();
    emit trackAboutToChange();
    if (m_player) {
        m_player->stop();
    }
    setErrorMessage({});
    setDamagedInBackup(false);
    // The queue belongs to one library; a track from another ends it.
    // A list kept ends with a track that is not of it, and the queue
    // offered meanwhile, if any, is what counts again.
    if (m_kept.model && !m_kept.of(format, libraryPath)) {
        dropKeptQueue();
    }
    if (!m_kept.model && m_queue.model && !m_queue.of(format, libraryPath)) {
        dropQueue();
    }
    m_advanceWhenLibraryFree = false;
    m_seekWhenLoadedMs = -1;
    m_analysisPending = false;
    setPlayWhenExtracted(false);
    // Of a folder, its waveform may be in the making: that goes on.
    m_loadingFile = isFolder(format) ? filePath : QString();
    clearLoadedAnalysis();
    ++m_trackSerial;
    dropDetailWaveform();
    // The previous track's archive extract, if it had one, is not needed
    // any more (#226).
    dropExtractedAudioFile();
    m_loadingFile.clear();

    m_loadedAs = {{format, libraryPath, sourceId}};
    if (!m_hasTrack || !application::samePath(m_currentFilePath.toStdString(), filePath.toStdString())) {
        m_stagedPads.clear();
    }
    takeTrackInfo(format, libraryPath, sourceId, filePath, title, artist, artworkPath, fallbackArtworkPath, bpm, key);
    m_cueShiftMs = 0.0;
    m_cueShiftFrom.reset();
    m_beatShiftMs = 0.0;
    takeStickCues(cues);

    if (isFolder(format)) {
        // Looked at in the background (#458): a sleeping server answers
        // when it likes. No source until then, as for an extract below.
        m_playableFilePath.clear();
        if (m_player) {
            m_player->setSource(QUrl());
        }
        m_loadedFolderStep = m_folderStep;
        if (m_folderStep == 0) {
            m_unplayable.clear();
        }
        startFolderCheck(filePath, startPlaying, m_folderStep);
        m_cuesUntold = true;
        emit loadedAnalysisChanged();
        emit trackChanged();
        tellOfCues();
        emit queueChanged();
        return;
    }

    // A track of a browsed stick backup has its audio only in the
    // backup's archive: extract the one file off the GUI thread and play
    // from the extract when it lands (#226). The extract goes to the
    // app's extracts folder and is removed when this track changes,
    // stops, or the controller goes away; nothing is ever written into
    // the archive.
    std::optional<infrastructure::local::BrowsedBackupEntry> audioEntry;
    if (!filePath.isEmpty() && !QFile::exists(filePath)) {
        audioEntry = infrastructure::local::browsedBackupEntryFor(pathFromUtf8(filePath.toStdString()));
    }
    m_playableFilePath.clear();
    if (audioEntry) {
        // The extract starts now and the source is set only when it
        // lands: until then the player holds no source, so a play(),
        // togglePlay() or seek() in between cannot play the previous
        // track's file under this track's title (#226).
        if (m_player) {
            m_player->setSource(QUrl());
        }
        startAudioExtract(*audioEntry, startPlaying);
    }

    if (!audioEntry && (filePath.isEmpty() || !QFile::exists(filePath))) {
        setErrorMessage(audioNotFoundMessage(filePath));
        // Nothing left of the old track: stopped is not enough, its
        // source would still give the old length, and play() would play
        // the old file under the new title.
        if (m_player) {
            m_player->setSource(QUrl());
        }
        // No length will come: that is this track's answer.
        markDurationKnown();
    } else {
        placeOnTimeline(cues);
        // An archive-only track starts when its extract lands (see
        // startAudioExtract()); a file on disk starts now.
        if (!audioEntry) {
            // The popup's audio detail decodes from the file itself; an
            // archive-only track's extract sets this when it lands.
            m_playableFilePath = filePath;
            beginPlayback(filePath, startPlaying);
        }
    }

    m_cuesUntold = true;
    emit loadedAnalysisChanged();
    emit trackChanged();
    tellOfCues();
    emit queueChanged();
}

void PlaybackController::clearLoadedAnalysis()
{
    endFolderWaveform();
    m_waveform.clear();
    m_waveformLook.clear();
    m_beatTimesMs.clear();
    m_beatNumbers.clear();
    m_drawnBeats.clear();
    m_loadedAnalysis = {};
    m_loadedAnalysisFile.clear();
}

void PlaybackController::takeTrackInfo(const QString &format, const QString &libraryPath, const QString &sourceId,
                                       const QString &filePath, const QString &title, const QString &artist,
                                       const QString &artworkPath, const QString &fallbackArtworkPath, double bpm,
                                       const QString &key)
{
    m_hasTrack = true;
    m_currentFormat = format;
    m_currentSourceId = sourceId;
    m_currentLibraryPath = libraryPath;
    m_currentFilePath = filePath;
    m_title = title;
    m_artist = artist;
    m_artworkPath = artworkPath;
    // Only of a queue of this side's library: another's row has the other
    // library's tempo and key.
    const int row = followed().format == format && followed().libraryPath == libraryPath ? queueRowOf(sourceId) : -1;
    m_fallbackArtworkPath = fallbackArtworkPath.isEmpty()
        ? queueValue(row, "fallbackArtworkPath").toString() : fallbackArtworkPath;
    m_bpm = bpm > 0.0 ? bpm : queueValue(row, "bpm").toDouble();
    m_musicKey = key.isEmpty() ? queueValue(row, "key").toString() : key;
    m_playerCoverFile.clear();
    if (isFolder(format)) {
        // Inside the audio file, which is looked at in the background.
        m_artworkIsFile = false;
        return;
    }
    // A catalog names its artwork without checking it is on the stick
    // (that check is a stage of the catalog cache no page asks for just
    // to play a track). Settled here, once, with one stat: the player
    // bar, the ring and the watermark read artworkPath through the cover
    // cache and fall back on their own. A browsed stick backup keeps its
    // artwork in the archive, so a path under its cache counts as there
    // when the archive holds the entry (#226); the MPRIS art URL, which
    // must name a real file, asks artworkIsFile().
    const auto isThere = [this](const QString &artwork) {
        m_artworkIsFile = false;
        if (artwork.isEmpty()) {
            return false;
        }
        const QUrl url(artwork);
        const QString local = url.isLocalFile() ? url.toLocalFile() : artwork;
        const bool there = QFile::exists(local);
        // The cover inside the song itself (#644) is no picture file.
        m_artworkIsFile = there && url != QUrl(toLocalFileUrl(m_currentFilePath.toStdString()));
        return there
            || infrastructure::local::browsedBackupEntryFor(pathFromUtf8(local.toStdString())).has_value();
    };
    if (!isThere(m_artworkPath)) {
        m_artworkPath = isThere(m_fallbackArtworkPath) ? m_fallbackArtworkPath : QString();
        m_fallbackArtworkPath.clear();
    }
}

void PlaybackController::placeOnTimeline(const QVariantList &cues)
{
    // An MP3 is played on Engine's timeline; the cues and a rekordbox
    // grid are not on it (#50). Out of the audio file: no library.
    // A browsed backup's track is read in the archive, a few kilobytes
    // like a file on a stick: the extract has not landed yet.
    const auto shift = infrastructure::audio::playbackShiftFor(
        m_currentFilePath.toStdString(), m_currentFormat == QLatin1String("rekordbox")
            ? infrastructure::audio::GridTimeline::Rekordbox : infrastructure::audio::GridTimeline::Engine);
    m_cueShiftMs = shift.cuesMs;
    m_cueShiftFrom = CueShiftFrom{domain::MatchingPolicy::correctMp3CueTiming(), shift.known};
    m_beatShiftMs = shift.beatsMs;
    takeStickCues(shiftedCues(cues, m_cueShiftMs));
    // No library path, no analysis to read: a stored backup row plays
    // a file no catalog row stands behind, and an empty path would
    // resolve against the working directory.
    // Not while a library is being written, the rule cachedAnalysis()
    // keeps: Engine's analysis is read through libdjinterop, which
    // opens m.db, and this read and the save's writer would then wait
    // for each other's locks, this one on the GUI thread
    // (export.pdb, read for a rekordbox track, is being rewritten
    // too). The audio plays now; the analysis is read when the write
    // ends.
    if (!m_currentLibraryPath.isEmpty()) {
        if (libraryBusyAt(m_currentLibraryPath)) {
            m_analysisPending = true;
        } else {
            readLoadedAnalysis();
        }
    }
}

bool PlaybackController::isLoadedAudio(const QString &filePath) const
{
    if (!m_hasTrack || filePath.isEmpty() || m_extractRefused) {
        return false;
    }
    const bool extracted = m_extractRequest.busy() || m_extractedAudioFile.has_value();
    // A file the player could not open is loaded again, as it always was.
    if (!m_extractRequest.busy()
        && (!m_player || m_playableFilePath.isEmpty() || m_player->mediaStatus() == QMediaPlayer::NoMedia
            || m_player->mediaStatus() == QMediaPlayer::InvalidMedia)) {
        return false;
    }
    if (QFile::exists(filePath)) {
        // Asked of the file system, not samePath(): two names that differ
        // only by case can be two files on the computer's own disk.
        std::error_code ec;
        return !extracted
            && std::filesystem::equivalent(pathFromUtf8(filePath.toStdString()),
                                           pathFromUtf8(m_playableFilePath.toStdString()), ec);
    }
    // Only in a browsed backup's archive: the player has an extract of it,
    // so the entry is what is compared (#226).
    return extracted && application::samePath(filePath.toStdString(), m_currentFilePath.toStdString());
}

bool PlaybackController::switchSide(const QString &format, const QString &libraryPath, const QString &sourceId,
                                    const QString &filePath, const QString &title, const QString &artist,
                                    const QString &artworkPath, const QVariantList &cues,
                                    const QString &fallbackArtworkPath, double bpm, const QString &key)
{
    // On a stick a restore is replacing: left to load(), which refuses it
    // and says so (#342).
    if (!isLoadedAudio(filePath) || !readRefusedPlaceOf(m_readRefusedPlaces, filePath, libraryPath).isEmpty()) {
        return false;
    }
    qCInfo(lcPlayback) << "switch side" << format << sourceId << QFileInfo(filePath).fileName() << "at" << position();
    emit trackAboutToChange();
    // The length known is this side's too: the player reports none again.
    const bool lengthKnown = m_durationSerial == m_trackSerial;
    ++m_trackSerial;
    if (lengthKnown) {
        m_durationSerial = m_trackSerial;
    }
    clearLoadedAnalysis();
    // The row being read after a write is the last side's: that read ends here.
    const bool readingRow = m_rowRequest.busy();
    dropDetailWaveform();
    m_analysisPending = false;
    if (loadedIdIn(format, libraryPath).isEmpty()) {
        m_loadedAs.push_back({format, libraryPath, sourceId});
    }
    takeTrackInfo(format, libraryPath, sourceId, filePath, title, artist, artworkPath, fallbackArtworkPath, bpm, key);
    placeOnTimeline(cues);
    m_cuesUntold = true;
    emit loadedAnalysisChanged();
    m_switchingSide = true;
    emit trackChanged();
    m_switchingSide = false;
    if (lengthKnown) {
        emit durationSerialChanged();
    }
    if (readingRow) {
        // Nobody else would say so, and no other answer comes.
        emit rowReadAgain(false);
    }
    tellOfCues();
    emit queueChanged();
    return true;
}

QString PlaybackController::loadedIdIn(const QString &format, const QString &libraryPath) const
{
    for (const LibraryTrack &track : m_loadedAs) {
        if (track.format == format && track.libraryPath == libraryPath) {
            return track.sourceId;
        }
    }
    return {};
}

void PlaybackController::readLoadedAnalysis()
{
    clearLoadedAnalysis();
    const auto index = m_currentFormat == QLatin1String("rekordbox") ? anlzIndexFor(m_currentLibraryPath) : nullptr;
    // Not const: its detail is moved out below.
    domain::TrackAnalysis analysis;
    if (m_currentFormat == QLatin1String("engine")) {
        // As a row's (cachedAnalysis()): no database copied on this
        // thread (#110). Without a read copy ready the analysis waits for
        // it, as it waits for a write, and is read when it is made.
        std::optional<domain::TrackAnalysis> ready = infrastructure::engine::readTrackAnalysisIfReady(
            m_currentLibraryPath.toStdString(), m_currentSourceId.toStdString(), MaximumKeptDetailColumns);
        if (!ready) {
            m_analysisPending = true;
            prepareReadCopy(m_currentLibraryPath);
            return;
        }
        analysis = std::move(*ready);
    } else {
        analysis = readAnalysis(m_currentFormat, m_currentLibraryPath, m_currentSourceId, index.get(),
                                MaximumKeptDetailColumns);
        if (index) {
            m_loadedAnalysisFile = index->pathFor(m_currentSourceId.toUInt()).value_or(std::string());
        }
    }
    takeAnalysis(std::move(analysis));
}

void PlaybackController::takeAnalysis(domain::TrackAnalysis &&analysis)
{
    m_waveform = toVariantList(analysis.waveform);
    m_waveformLook = QString::fromLatin1(domain::waveformLookName(analysis.waveformLook));
    // Kept for the popup only where it is overview-sized (Engine 2.x
    // and 3.x, about a thousand entries); a 1.x high-resolution
    // waveform (ten megabytes for an hour) is read again off the GUI
    // thread if the popup asks.
    // Built by the read only when it is that small: a larger one is not
    // built here at all.
    m_loadedDetailKept = !analysis.detail.columns.empty();
    m_loadedDetail = std::exchange(analysis.detail, {});
    // The beats kept time by and those drawn are one grid, always set
    // together.
    const std::vector<domain::Beat> &beats = analysis.beats;
    m_beatTimesMs.clear();
    m_beatNumbers.clear();
    m_drawnBeats.clear();
    m_beatTimesMs.reserve(static_cast<qsizetype>(beats.size()));
    m_beatNumbers.reserve(static_cast<qsizetype>(beats.size()));
    m_drawnBeats.reserve(beats.size());
    for (const domain::Beat &beat : beats) {
        m_beatTimesMs.append(beat.timeMs + m_beatShiftMs);
        m_beatNumbers.append(beat.beatInBar);
        m_drawnBeats.push_back({beat.timeMs + m_beatShiftMs, beat.beatInBar});
    }
    m_drawnBeatsRateRecorded = analysis.beatRateRecorded;
    m_loadedAnalysis = std::move(analysis);
}

void PlaybackController::loadFile(const QString &format, const QString &libraryPath, const QString &filePath,
                                  const QString &title, const QString &artist)
{
    if (refusedByRestore(filePath, libraryPath)) {  // as load()
        return;
    }
    emit trackAboutToChange();
    if (m_player) {
        m_player->stop();
    }
    setErrorMessage({});
    setDamagedInBackup(false);
    dropKeptQueue();
    dropQueue();
    m_advanceWhenLibraryFree = false;
    m_seekWhenLoadedMs = -1;
    m_analysisPending = false;
    setPlayWhenExtracted(false);
    clearLoadedAnalysis();
    ++m_trackSerial;
    dropDetailWaveform();
    dropExtractedAudioFile();

    m_currentFormat = format;
    m_currentSourceId = QStringLiteral("recording:") + filePath;
    m_currentLibraryPath = libraryPath;
    m_loadedAs = {{format, libraryPath, m_currentSourceId}};
    m_currentFilePath = filePath;
    m_title = title;
    m_artist = artist;
    m_artworkPath.clear();
    m_playerCoverFile.clear();
    m_fallbackArtworkPath.clear();
    m_bpm = 0.0;
    m_musicKey.clear();
    m_stagedPads.clear();
    takeStickCues({});
    m_cueShiftMs = 0.0;
    m_cueShiftFrom.reset();
    m_beatShiftMs = 0.0;
    m_hasTrack = true;

    // A track of a browsed stick backup has its audio only in the
    // backup's archive: extract it off the GUI thread and play from the
    // extract when it lands (#226).
    std::optional<infrastructure::local::BrowsedBackupEntry> audioEntry;
    if (!filePath.isEmpty() && !QFile::exists(filePath)) {
        audioEntry = infrastructure::local::browsedBackupEntryFor(pathFromUtf8(filePath.toStdString()));
    }
    m_playableFilePath.clear();

    // Never readAnalysis(): no catalog knows this file.
    if (audioEntry) {
        // No source until the extract lands, so nothing of the previous
        // file plays under this one's title (#226).
        if (m_player) {
            m_player->setSource(QUrl());
        }
        startAudioExtract(*audioEntry, true);
    } else if (filePath.isEmpty() || !QFile::exists(filePath)) {
        setErrorMessage(audioNotFoundMessage(filePath));
        if (m_player) {
            m_player->setSource(QUrl());
        }
        markDurationKnown();
    } else {
        m_playableFilePath = filePath;
        beginPlayback(filePath, true);
    }

    m_cuesUntold = true;
    emit loadedAnalysisChanged();
    emit trackChanged();
    tellOfCues();
    emit queueChanged();
}

bool PlaybackController::takeCues(const QString &format, const QString &libraryPath, const QString &sourceId,
                                  const QVariantList &cues)
{
    if (!m_hasTrack || format != m_currentFormat || libraryPath != m_currentLibraryPath ||
        sourceId != m_currentSourceId) {
        return false;
    }
    takeStickCues(shiftedCues(cues, m_cueShiftMs));
    tellOfCues();
    return true;
}

QVariantList PlaybackController::withStagedPads(const QVariantList &stick) const
{
    // A stored backup's row (no library) and a browsed backup have none to
    // save to.
    if (m_stagedPads.isEmpty() || m_currentLibraryPath.isEmpty()
        || infrastructure::local::BrowsedBackupRoot::atOrAbove(pathFromUtf8(m_currentLibraryPath.toStdString()))) {
        return stick;
    }
    return layPads(stick, m_stagedPads, m_cueShiftMs, m_currentFormat);
}

QVariantList PlaybackController::layPads(const QVariantList &cues, const QVariantList &pads, double shiftMs,
                                         const QString &format)
{
    QVariantList shown = cues;
    for (const QVariant &value : pads) {
        const QVariantMap edit = value.toMap();
        const QString kind = edit.value(QStringLiteral("kind")).toString();
        const int pad = edit.value(QStringLiteral("pad")).toInt();
        const auto at = std::find_if(shown.begin(), shown.end(), [pad](const QVariant &cue) { return isCueOnPad(cue, pad); });
        const bool taken = at != shown.end();
        if (kind == QLatin1String("clear")) {
            if (taken) {
                shown.erase(at);
            }
            continue;
        }
        const bool sets = kind == QLatin1String("set");
        const bool moves = kind == QLatin1String("move");
        if (pad < 1 || pad > 8 || (!sets && !(taken && (moves || kind == QLatin1String("label"))))) {
            continue;
        }
        // No place (cuePositionAt() knew none) is not 0:00.
        bool placed = false;
        const double positionMs = edit.value(QStringLiteral("positionMs")).toDouble(&placed);
        if ((sets || moves) && !(placed && std::isfinite(positionMs))) {
            continue;
        }
        // A new cue in the shape every other has (cuesToVariant()).
        QVariantMap cue;
        if (sets) {
            domain::CuePoint fresh;
            fresh.kind = domain::CuePoint::Kind::Hot;
            fresh.hotCueNumber = pad;
            cue = cuesToVariant({fresh}).first().toMap();
        } else {
            cue = at->toMap();
        }
        if (sets || moves) {
            // Where load() puts a cue of that place.
            const QVariantMap place{{QStringLiteral("positionMs"), positionMs}};
            cue.insert(QStringLiteral("positionMs"),
                       shiftedCues({place}, shiftMs).first().toMap().value(QStringLiteral("positionMs")));
        }
        if (const QVariant name = edit.value(QStringLiteral("name")); name.isValid()) {
            cue.insert(QStringLiteral("comment"), name.toString());
        }
        if (const QVariant color = edit.value(QStringLiteral("color")); color.isValid()) {
            cue.insert(QStringLiteral("color"), color.toString());
        }
        // The colour the save gives an Engine cue without one.
        if (format == QLatin1String("engine") && cue.value(QStringLiteral("color")).toString().isEmpty()) {
            const domain::PadColour own = domain::engineDefaultPadColour(pad);
            cue.insert(QStringLiteral("color"), QString::asprintf("#%02X%02X%02X", own.r, own.g, own.b));
        }
        cue.insert(QStringLiteral("unsaved"), true);
        if (taken) {
            *at = cue;
        } else {
            // Ahead of a loop on its pad, as the readers list them: the first
            // of a pad is the one jumpToHotCue() goes to.
            const auto loop = std::find_if(shown.begin(), shown.end(), [pad](const QVariant &other) {
                const QVariantMap map = other.toMap();
                return map.value(QStringLiteral("kind")).toString() == QLatin1String("hot")
                    && map.value(QStringLiteral("hotCueNumber")).toInt() == pad;
            });
            shown.insert(loop, cue);
        }
    }
    return shown;
}

void PlaybackController::takeStickCues(const QVariantList &cues)
{
    const QVariantList shown = withStagedPads(cues);
    m_cuesUntold = m_cuesUntold || cues != m_cues || shown != m_shownCues;
    m_cues = cues;
    m_shownCues = shown;
}

void PlaybackController::tellOfCues()
{
    if (std::exchange(m_cuesUntold, false)) {
        emit cuesChanged();
    }
}

bool PlaybackController::setStagedPads(const QString &filePath, const QVariantList &pads)
{
    if (!m_hasTrack || m_currentSourceId.startsWith(QLatin1String("recording:"))
        || !application::samePath(filePath.toStdString(), m_currentFilePath.toStdString())) {
        return false;
    }
    m_stagedPads = pads;
    takeStickCues(m_cues);
    tellOfCues();
    return true;
}

PlaybackController::CachedAnalysis PlaybackController::cachedAnalysis(const QString &format,
                                                                     const QString &libraryPath,
                                                                     const QString &sourceId) const
{
    // No library, no analysis: a stored backup row names none (see load()).
    if (libraryPath.isEmpty()) {
        return {};
    }
    const QString key = format + QLatin1Char('\x1f') + libraryPath + QLatin1Char('\x1f') + sourceId;
    if (const CachedAnalysis *cached = m_analysisCache.object(key)) {
        return *cached;
    }
    // Not while a library is being written, the rule the popup's detail
    // read keeps. Engine's analysis is read through libdjinterop, which
    // opens m.db: this read and the save's writer would then wait for each
    // other's locks, this one on the GUI thread.
    // A list's rows ask here as they are built, which a save's
    // changes to the list make happen in the middle of it. Nothing is
    // kept, so the row asks again when the write ends (analysisRevision).
    // Only a write on this row's own library: a restore onto another
    // stick changes nothing here (writePlaces).
    if (libraryBusyAt(libraryPath)) {
        return {};
    }
    const auto index = format == QLatin1String("rekordbox") ? anlzIndexFor(libraryPath) : nullptr;
    domain::TrackAnalysis analysis;
    if (format == QLatin1String("engine")) {
        // A row never copies a database on this thread (#110): an m.db
        // read from a copy waits for the copy, made off this thread once
        // for the library, and the row shows nothing until then, as it
        // does during a write. analysisRevision asks again when it is.
        std::optional<domain::TrackAnalysis> ready = infrastructure::engine::readTrackAnalysisIfReady(
            libraryPath.toStdString(), sourceId.toStdString());
        if (!ready) {
            prepareReadCopy(libraryPath);
            return {};
        }
        analysis = std::move(*ready);
    } else {
        analysis = readAnalysis(format, libraryPath, sourceId, index.get());
    }
    CachedAnalysis read{toVariantList(analysis.waveform), std::move(analysis.beats), analysis.beatRateRecorded,
                        QString::fromLatin1(domain::waveformLookName(analysis.waveformLook))};
    m_analysisCache.insert(key, new CachedAnalysis(read));
    return read;
}

void PlaybackController::prepareReadCopy(const QString &engineLibraryPath) const
{
    if (m_readCopiesFailed.count(engineLibraryPath) > 0 || !m_readCopiesPreparing.insert(engineLibraryPath).second) {
        return;
    }
    const QPointer<PlaybackController> self(const_cast<PlaybackController *>(this));
    QThreadPool::globalInstance()->start([self, engineLibraryPath]() {
        const bool made = infrastructure::engine::prepareReadCopy(engineLibraryPath.toStdString());
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [self, engineLibraryPath, made]() {
                if (!self) {
                    return;
                }
                self->m_readCopiesPreparing.erase(engineLibraryPath);
                if (!made) {
                    self->m_readCopiesFailed.insert(engineLibraryPath);
                    return;
                }
                self->forgetAnalyses();  // the rows that waited ask again
                // And the loaded track, when its analysis waited too.
                if (self->m_analysisPending && !self->libraryBusyAt(engineLibraryPath) && self->m_hasTrack
                    && self->m_currentLibraryPath == engineLibraryPath) {
                    self->m_analysisPending = false;
                    self->readLoadedAnalysis();
                    emit self->loadedAnalysisChanged();
                }
            },
            Qt::QueuedConnection);
    });
}

void PlaybackController::setCurrentTrackForTest(const QString &format, const QString &sourceId)
{
    m_hasTrack = !sourceId.isEmpty();
    m_currentFormat = format;
    m_currentSourceId = sourceId;
    m_loadedAs = {{format, m_currentLibraryPath, sourceId}};
    Q_EMIT trackChanged();
}

void PlaybackController::forgetAnalyses()
{
    // A library whose read copy could not be made is tried again: the
    // rows ask anew after a stick change or a write, which call this.
    m_readCopiesFailed.clear();
    m_analysisCache.clear();
    ++m_analysisRevision;
    emit analysisRevisionChanged();
}

QVariantList PlaybackController::waveformFor(const QString &format, const QString &libraryPath,
                                              const QString &sourceId) const
{
    return cachedAnalysis(format, libraryPath, sourceId).waveform;
}

QString PlaybackController::waveformLookFor(const QString &format, const QString &libraryPath,
                                           const QString &sourceId) const
{
    return cachedAnalysis(format, libraryPath, sourceId).look;
}

QVariantList PlaybackController::beatGridFor(const QString &format, const QString &libraryPath,
                                              const QString &sourceId) const
{
    const CachedAnalysis analysis = cachedAnalysis(format, libraryPath, sourceId);
    return beatGridForDisplay(analysis.beats, analysis.beatRateRecorded);
}

QVariantList PlaybackController::beatTicksFor(const QString &format, const QString &libraryPath,
                                               const QString &sourceId, double durationMs, double widthPx) const
{
    if (!(durationMs > 0.0) || !(widthPx > 0.0)) {
        return {};
    }
    const CachedAnalysis analysis = cachedAnalysis(format, libraryPath, sourceId);
    return beatTicksForDisplay(analysis.beats, analysis.beatRateRecorded, durationMs, widthPx);
}

QVariantList PlaybackController::beatTicksAt(double durationMs, double widthPx) const
{
    return beatTicksForDisplay(m_drawnBeats, m_drawnBeatsRateRecorded, durationMs, widthPx);
}

void PlaybackController::markDurationKnown()
{
    // The load's first LoadedMedia has been answered (or the track is
    // stopped or gone): no length-0 refusal after that.
    m_firstLoadedMediaPending = false;
    if (m_durationSerial != m_trackSerial) {
        m_durationSerial = m_trackSerial;
        emit durationSerialChanged();
    }
}

QVariantMap PlaybackController::detailWaveform() const
{
    if (m_detailSerial == m_trackSerial) {
        return m_detailWaveform;
    }
    return {{QStringLiteral("columns"), QByteArray()},
            {QStringLiteral("msPerColumn"), 0.0},
            {QStringLiteral("startMs"), m_beatShiftMs},
            {QStringLiteral("look"), QString()}};
}

void PlaybackController::dropDetailWaveform()
{
    m_detailRequest.cancel();
    // Called as the loaded track changes: its row is not wanted either.
    m_rowRequest.cancel();
    m_detailWanted = false;
    m_detailStale = false;
    m_loadedDetail = {};
    m_loadedDetailKept = false;
    const bool had = m_detailSerial >= 0;
    m_detailSerial = -1;
    m_detailWaveform.clear();
    if (had) {
        emit detailWaveformChanged();
    }
}

void PlaybackController::setDetailWaveform(const QByteArray &columns, double msPerColumn, const QString &look,
                                           int serial)
{
    if (serial != m_trackSerial) {
        return;   // another track has been loaded since it was asked for
    }
    const bool again = m_detailSerial == serial;
    m_detailStale = false;
    QVariantMap detail{{QStringLiteral("columns"), columns},
                       {QStringLiteral("msPerColumn"), msPerColumn},
                       {QStringLiteral("startMs"), m_beatShiftMs},
                       {QStringLiteral("look"), look}};
    // Read again after a write: the same is no news. Nothing found leaves
    // what is shown unless the track is known to have no waveform now, and
    // rekordbox's Blue one leaves its 3Band one while the overview is that.
    if (again) {
        const bool gone = m_loadedAnalysis.complete && m_loadedAnalysis.waveform.empty();
        const QString threeBand = QString::fromLatin1(domain::waveformLookName(domain::WaveformLook::RekordboxThreeBand));
        const bool lessOfIt = look == QString::fromLatin1(domain::waveformLookName(domain::WaveformLook::RekordboxBlue))
            && m_detailWaveform.value(QStringLiteral("look")).toString() == threeBand && m_waveformLook == threeBand;
        if ((columns.isEmpty() && !gone) || lessOfIt || detail == m_detailWaveform) {
            return;
        }
    }
    m_detailWaveform = std::move(detail);
    m_detailSerial = serial;
    emit detailWaveformChanged();
}

void PlaybackController::requestDetailWaveform()
{
    if (!m_hasTrack) {
        return;
    }
    // Wanted even when it is already here: a popup closed and opened
    // again finds the detail delivered, and a write ending after that
    // must still ask for it again (readAgainAfterWrite()).
    m_detailWanted = true;
    if (m_detailSerial == m_trackSerial && !m_detailStale) {
        return;
    }
    const int serial = m_trackSerial;
    const bool engine = m_currentFormat == QLatin1String("engine");
    if ((!engine && m_currentFormat != QLatin1String("rekordbox")) || m_currentLibraryPath.isEmpty()
        || m_currentSourceId.startsWith(QLatin1String("recording:"))) {
        setDetailWaveform({}, 0.0, QString(), serial);
        return;
    }
    // Not while a library is being written: an analysis file, the
    // database or an audio file's tags can be half rewritten.
    // readAgainAfterWrite() asks again. An Engine 2.x or 3.x overview
    // load() kept is handed over meanwhile, where there is nothing yet.
    if (libraryBusyAt(m_currentLibraryPath)) {
        if (engine && m_loadedDetailKept && m_detailSerial != serial) {
            setDetailWaveform(columnBytes(m_loadedDetail), m_loadedDetail.msPerColumn,
                              QString::fromLatin1(domain::waveformLookName(m_loadedDetail.look)), serial);
        }
        return;
    }
    // Nor before the row a write may have changed is in: an Engine track's
    // detail may be the overview that comes with it. It asks again.
    if (m_rowRequest.busy()) {
        return;
    }
    // Everything else is read off the GUI thread (#104). A rekordbox
    // track's from the analysis file its row names, known since load();
    // the worker looks in export.pdb only where it is not.
    const std::string path = m_currentLibraryPath.toStdString();
    const std::string sourceId = m_currentSourceId.toStdString();
    const QString audioPath = engine ? m_playableFilePath : QString();
    // The detail cache is keyed on the track's own path, not the extract's
    // unique one: reopening the popup on the same track does not decode
    // the audio again (#226).
    const QString cachePath = engine ? m_currentFilePath : QString();
    // Whether the loaded track's extract came out damaged: a decode of a
    // damaged extract is shown but not kept, so a good load of the same
    // track decodes again (#226). Held until that extract is dropped,
    // even when the player refused it and the warning is gone.
    const bool damagedExtract = engine && m_loadedExtractDamaged;
    // What this session made of the file before, checked by the worker.
    const std::shared_ptr<const AudioDetailEntry> known = engine ? audioDetailFor(cachePath) : nullptr;
    // The overview load() kept (Engine 2.x and 3.x), for when the audio
    // cannot be decoded: no second opening of the database for it.
    std::optional<domain::DetailWaveform> overview;
    if (engine && m_loadedDetailKept) {
        overview = m_loadedDetail;
    }
    // The library's stick, and the audio file's where it is elsewhere:
    // either going away ends the read.
    QStringList sticks{QFileInfo(m_currentLibraryPath).absolutePath()};
    if (!audioPath.isEmpty()) {
        sticks.append(QFileInfo(audioPath).absolutePath());
    }
    m_detailRequest.startOnSticks(
        QString::number(serial), sticks,
        [path, sourceId, engine, analysisFile = m_loadedAnalysisFile, audioPath, cachePath, known, overview,
         damagedExtract](application::CancellationToken cancel) {
            DetailRead read;
            if (cancel.cancelled()) {
                return read;
            }
            if (!engine) {
                const domain::DetailWaveform detail = analysisFile.empty()
                    ? infrastructure::rekordbox::readDetailWaveform(path, sourceId)
                    : infrastructure::rekordbox::readDetailWaveform(
                          *infrastructure::rekordbox::anlzSourceForPioneerRoot(path), analysisFile);
                read.columns = columnBytes(detail);
                read.msPerColumn = detail.msPerColumn;
                read.look = QString::fromLatin1(domain::waveformLookName(detail.look));
                return cancel.cancelled() ? DetailRead{} : read;
            }
            // Engine's, whether from the audio or from Engine's overview:
            // drawn as a Denon player draws it.
            read.look = QString::fromLatin1(domain::waveformLookName(domain::WaveformLook::Engine));
            bool fromAudio = false;
#ifdef SEABASS_HAVE_QT_AUDIO
            const QFileInfo info(audioPath);
            if (!audioPath.isEmpty() && info.isFile()) {
                qint64 size = info.size();
                qint64 modifiedMs = info.lastModified().toMSecsSinceEpoch();
                // Archive-only audio: the extract is a fresh file on every
                // load, so the freshness compared is the archive entry's
                // (size, and the archive's timestamp), not the extract's
                // own -- the cache key is the track's path, and that is
                // what is the same when the popup reopens (#226).
                if (const auto backupEntry = infrastructure::local::browsedBackupEntryFor(
                        pathFromUtf8(cachePath.toStdString()))) {
                    size = static_cast<qint64>(backupEntry->size);
                    modifiedMs = backupEntry->archiveMtimeUnix * 1000;
                }
                if (known && known->size == size && known->modifiedMs == modifiedMs) {
                    // Made before from the file as it is now: no decode,
                    // and none for a file that could not be decoded.
                    if (!known->failed) {
                        read.columns = known->columns;
                        read.msPerColumn = known->msPerColumn;
                        fromAudio = true;
                    }
                } else {
                    auto entry = std::make_shared<AudioDetailEntry>();
                    entry->path = cachePath;
                    entry->size = size;
                    entry->modifiedMs = modifiedMs;
                    {
                        const domain::DetailWaveform detail = infrastructure::audio::audioDetailWaveform(
                            audioPath.toStdString(), [&cancel] { return cancel.cancelled(); });
                        entry->columns = columnBytes(detail);
                        entry->msPerColumn = detail.msPerColumn;
                    }
                    if (cancel.cancelled()) {
                        return DetailRead{};
                    }
                    entry->failed = entry->columns.isEmpty();
                    fromAudio = !entry->failed;
                    read.columns = entry->columns;
                    read.msPerColumn = entry->msPerColumn;
                    read.audioDecoded = true;
                    if (!damagedExtract) {
                        read.decoded = std::move(entry);
                    }
                }
            }
#else
            (void)audioPath;
            (void)cachePath;
            (void)known;
#endif
            if (cancel.cancelled()) {
                return DetailRead{};
            }
            if (!fromAudio) {
                const domain::DetailWaveform detail = overview ? *overview
                    : infrastructure::engine::readTrackAnalysis(path, sourceId, std::numeric_limits<std::size_t>::max()).detail;
                read.columns = columnBytes(detail);
                read.msPerColumn = detail.msPerColumn;
            }
            return cancel.cancelled() ? DetailRead{} : read;
        },
        {[this, serial](DetailRead &&read) {
             if (read.audioDecoded) {
                 ++m_audioDetailDecodes;
             }
             if (read.decoded) {
                 keepAudioDetail(std::move(read.decoded));
             }
             setDetailWaveform(read.columns, read.msPerColumn, read.look, serial);
         },
         [](const QString &) {}, [] {}});
}

std::shared_ptr<const PlaybackController::AudioDetailEntry> PlaybackController::audioDetailFor(const QString &filePath)
{
    for (auto it = m_audioDetails.begin(); it != m_audioDetails.end(); ++it) {
        if ((*it)->path == filePath) {
            m_audioDetails.splice(m_audioDetails.begin(), m_audioDetails, it);
            return m_audioDetails.front();
        }
    }
    return nullptr;
}

void PlaybackController::keepAudioDetail(std::shared_ptr<const AudioDetailEntry> entry)
{
    std::erase_if(m_audioDetails, [&](const auto &kept) { return kept->path == entry->path; });
    m_audioDetails.push_front(std::move(entry));
    while (m_audioDetails.size() > MaximumAudioDetails) {
        m_audioDetails.pop_back();
    }
}

QVariantList PlaybackController::cuesOnGridTimeline(const QString &format, const QString &filePath,
                                                    const QVariantList &cues) const
{
    if (format != QLatin1String("engine") || filePath.isEmpty() || cues.isEmpty()) {
        return cues;
    }
    // The player's own shift for this file and an Engine grid: the cues
    // go where load() puts them, and the grid stays where it is.
    return shiftedCues(cues, infrastructure::audio::cueToGridShiftMs(filePath.toStdString(),
                                                                     infrastructure::audio::GridTimeline::Engine));
}

double PlaybackController::positionOnCueTimeline(const QString &format, const QString &filePath,
                                                 double positionMs) const
{
    if (format != QLatin1String("engine") || filePath.isEmpty()) {
        return positionMs;
    }
    // The shift cuesOnGridTimeline() adds, taken off again. Nothing before
    // the start of the file, as there.
    return std::max(0.0, positionMs
                             - infrastructure::audio::cueToGridShiftMs(filePath.toStdString(),
                                                                       infrastructure::audio::GridTimeline::Engine));
}

QVariant PlaybackController::cuePositionAt(double playerMs) const
{
    if (!m_cueShiftFrom || !std::isfinite(playerMs)) {
        return {};
    }
    double shiftMs = m_cueShiftMs;
    bool known = m_cueShiftFrom->known;
    // The setting changed while the track is loaded: the save goes by it as
    // it is now.
    if (m_cueShiftFrom->corrected != domain::MatchingPolicy::correctMp3CueTiming()) {
        const auto shift = infrastructure::audio::playbackShiftFor(m_currentFilePath.toStdString(),
                                                                   infrastructure::audio::GridTimeline::Rekordbox);
        shiftMs = shift.cuesMs;
        known = shift.known;
    }
    if (!known) {
        return {};
    }
    // Whole, as DeviceLibrary keeps it, so that every library is given the
    // same place.
    return std::max(0.0, std::round(playerMs - shiftMs));
}

QVariant PlaybackController::nearestBeat(double playerMs) const
{
    if (!hasDrawnBeats()) {
        return {};
    }
    // A beat outside the track is not drawn either (layoutBeatTicks()).
    const double endMs = m_durationSerial == m_trackSerial && duration() > 0 ? static_cast<double>(duration())
                                                                              : std::numeric_limits<double>::infinity();
    bool before = false;
    bool after = false;
    double nearest = std::numeric_limits<double>::infinity();
    for (const domain::Beat &beat : m_drawnBeats) {
        if (!(beat.timeMs >= 0.0 && beat.timeMs <= endMs)) {
            continue;
        }
        before = before || beat.timeMs <= playerMs;
        after = after || beat.timeMs >= playerMs;
        if (std::abs(beat.timeMs - playerMs) < std::abs(nearest - playerMs)) {
            nearest = beat.timeMs;
        }
    }
    return before && after ? QVariant(nearest) : QVariant();
}

void PlaybackController::releaseDetailWaveform()
{
    m_detailWanted = false;
    m_detailRequest.cancel();
}

// Rebuilt whenever export.pdb's size or modification time differs from
// the one the index was built from, which covers every rewrite that
// changes either. What it cannot see is a rewrite in place that keeps
// the size inside one tick of the filesystem's clock (two seconds on
// FAT32). That is acceptable here and nowhere else: this only picks
// which analysis file a preview is drawn from, the waveform cache above
// keeps a drawn preview for longer than that anyway, and no write ever
// asks this index anything (writers build their own, see AnlzPathIndex).
//
// Null when export.pdb cannot be read or parsed: readAnalysis() then
// looks the one track up itself, which fails the same way and leaves
// that waveform empty, as it always did.
std::shared_ptr<const infrastructure::rekordbox::AnlzPathIndex>
PlaybackController::anlzIndexFor(const QString &pioneerRoot) const
{
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path pdb = pathFromUtf8(pioneerRoot.toStdString()) / "rekordbox" / "export.pdb";
    const auto modified = seabass::infrastructure::lastWriteTime(pdb, ec);
    if (ec) {
        m_anlzIndexes.erase(pioneerRoot);
        return nullptr;
    }
    const auto size = fs::file_size(pdb, ec);
    if (ec) {
        m_anlzIndexes.erase(pioneerRoot);
        return nullptr;
    }
    if (auto found = m_anlzIndexes.find(pioneerRoot);
        found != m_anlzIndexes.end() && found->second.modified == modified && found->second.size == size) {
        return found->second.index;
    }
    try {
        auto index = std::make_shared<const infrastructure::rekordbox::AnlzPathIndex>(pioneerRoot.toStdString());
        m_anlzIndexes[pioneerRoot] = AnlzIndexEntry{modified, size, index};
        return index;
    } catch (const std::exception &) {
        m_anlzIndexes.erase(pioneerRoot);
        return nullptr;
    }
}

void PlaybackController::setQueue(QAbstractItemModel *model, const QString &format, const QString &libraryPath)
{
    dropQueue();
    m_queue = Queue{model, format, libraryPath};
    // Another library's list, offered while a track of the kept one plays,
    // waits: it counts once a track of it is played.
    if (m_kept.model && (!m_hasTrack || m_kept.of(format, libraryPath))) {
        dropKeptQueue();
    }
    listenTo(model);
    emit queueChanged();
}

void PlaybackController::keepQueue(QAbstractItemModel *list, const QString &format, const QString &libraryPath)
{
    if (!list) {
        return;
    }
    dropKeptQueue();
    list->setParent(this);
    if (m_queue.of(format, libraryPath)) {
        dropQueue();
    }
    m_kept = Queue{list, format, libraryPath};
    listenTo(list);
    emit queueChanged();
}

QString PlaybackController::queuePlaylistPath() const
{
    const QAbstractItemModel *list = followed().model;
    return list ? list->property("playlistPath").toString() : QString();
}

const PlaybackController::Queue &PlaybackController::followed() const
{
    return m_kept.model ? m_kept : m_queue;
}

void PlaybackController::listenTo(QAbstractItemModel *model)
{
    if (!model) {
        return;
    }
    // Whatever changes the list changes what comes next.
    connect(model, &QAbstractItemModel::modelReset, this, &PlaybackController::queueChanged);
    connect(model, &QAbstractItemModel::layoutChanged, this, &PlaybackController::queueChanged);
    connect(model, &QAbstractItemModel::rowsInserted, this, &PlaybackController::queueChanged);
    connect(model, &QAbstractItemModel::rowsRemoved, this, &PlaybackController::queueChanged);
    connect(model, &QAbstractItemModel::rowsMoved, this, &PlaybackController::queueChanged);
    // A page that goes takes its list with it, and with it "next".
    connect(model, &QObject::destroyed, this, &PlaybackController::queueChanged);
}

// Lets go of the queue AND of its signals. Forgetting the second made
// every return to a list connect it once more, and every change to the
// list then announce itself that many times over.
void PlaybackController::dropQueue()
{
    if (m_queue.model) {
        disconnect(m_queue.model, nullptr, this, nullptr);
    }
    m_queue.model = nullptr;
}

void PlaybackController::dropKeptQueue()
{
    if (m_kept.model) {
        disconnect(m_kept.model, nullptr, this, nullptr);
        // Later: this can run inside a signal the list's own rows are read for.
        m_kept.model->deleteLater();
    }
    m_kept = {};
}

void PlaybackController::setLibraryBusy(bool busy)
{
    if (busy == m_libraryBusy) {
        return;
    }
    m_libraryBusy = busy;
    emit libraryBusyChanged();
    if (busy) {
        // A read under way may meet a file half rewritten; asked again
        // once the write is over.
        m_detailRequest.cancel();
        m_rowRequest.cancel();
    } else {
        readAgainAfterWrite();
    }
}

bool PlaybackController::libraryBusyAt(const QString &libraryPath) const
{
    return m_libraryBusy || writePlacesCover(m_writePlaces, libraryPath);
}

void PlaybackController::setWritePlaces(const QStringList &places)
{
    if (places == m_writePlaces) {
        return;
    }
    const QStringList before = std::exchange(m_writePlaces, places);
    emit writePlacesChanged();
    // A write began on the loaded track's library: a detail read under
    // way may meet a file half rewritten, and is asked again when it ends.
    // A write on another stick leaves it alone.
    if (m_hasTrack && libraryBusyAt(m_currentLibraryPath)
        && !writePlacesCover(before, m_currentLibraryPath)) {
        m_detailRequest.cancel();
        m_rowRequest.cancel();
    }
    // A write ended somewhere: what it wrote is read again. Rows and the
    // player of a library still being written keep waiting
    // (libraryBusyAt), and are read when that one ends.
    QStringList ended;
    for (const QString &place : before) {
        if (!places.contains(place)) {
            ended.append(place);
        }
    }
    if (!ended.isEmpty() && !m_libraryBusy) {
        // The loaded track's detail is dropped only for a write that was
        // on its own library: one on another stick changed nothing it
        // shows, and reading it again would only make the popup flicker.
        readAgainAfterWrite(m_hasTrack && writePlacesCover(ended, m_currentLibraryPath));
    }
}

void PlaybackController::setReadRefusedPlaces(const QStringList &places)
{
    if (places == m_readRefusedPlaces) {
        return;
    }
    const QStringList before = std::exchange(m_readRefusedPlaces, places);
    emit readRefusedPlacesChanged();
    // The waveform of a track that comes next holds its file open too
    // (#623). Not kept as one that failed: it is made once the place is
    // read again.
    if (!m_preparing.isEmpty() && !readRefusedPlaceOf(places, m_preparing, {}).isEmpty()) {
        m_folderWaveform.cancel();
        m_preparing.clear();
    }
    if (!m_waveformWantedFor.isEmpty()) {
        m_prepareSoon.start();
    }
    if (!m_hasTrack) {
        return;
    }
    QStringList added;
    for (const QString &place : places) {
        if (!before.contains(place)) {
            added.append(place);
        }
    }
    if (const QString place = readRefusedPlaceOf(added, m_currentFilePath, m_currentLibraryPath); !place.isEmpty()) {
        stop();
        emit stoppedByRestore(place);
    }
}

QString PlaybackController::readRefusedPlaceOf(const QStringList &places, const QString &filePath,
                                               const QString &libraryPath)
{
    const std::string file = filePath.toStdString();
    const std::string library = libraryPath.toStdString();
    for (const QString &place : places) {
        if (place.isEmpty()) {
            continue;
        }
        const std::string root = place.toStdString();
        if ((!file.empty() && application::pathIsAtOrUnder(file, root))
            || (!library.empty() && application::pathIsAtOrUnder(library, root))) {
            return place;
        }
    }
    return {};
}

bool PlaybackController::refusedByRestore(const QString &filePath, const QString &libraryPath)
{
    const QString place = readRefusedPlaceOf(m_readRefusedPlaces, filePath, libraryPath);
    if (place.isEmpty()) {
        return false;
    }
    emit loadRefusedByRestore(place);
    return true;
}

bool PlaybackController::readLoadedRowAgain()
{
    // A stored backup row and a recording are no library's track.
    if (!m_hasTrack || m_currentLibraryPath.isEmpty() || m_currentSourceId.startsWith(QLatin1String("recording:"))
        || (m_currentFormat != QLatin1String("rekordbox") && m_currentFormat != QLatin1String("onelibrary")
            && m_currentFormat != QLatin1String("engine"))) {
        return false;
    }
    const int serial = m_trackSerial;
    const auto taken = [this, serial](std::optional<LoadedRow> &&row) {
        if (serial != m_trackSerial) {
            return;
        }
        const bool read = row.has_value();
        if (read) {
            takeLoadedRow(std::move(*row));
        } else if (m_detailStale && m_currentFormat == QLatin1String("rekordbox")) {
            // In doubt about the row, so about the file its detail is in.
            // An Engine track's is made from the audio it plays.
            m_detailStale = false;
        }
        if (m_detailWanted) {
            requestDetailWaveform();
        }
        if (!read) {
            emit rowReadAgain(false);
        }
    };
    // Restarted: what a read under way saw may be from before this write.
    m_rowRequest.restartOnSticks(
        QString::number(serial), QStringList{QFileInfo(m_currentLibraryPath).absolutePath()},
        [format = m_currentFormat, path = m_currentLibraryPath.toStdString(), id = m_currentSourceId.toStdString(),
         audioPath = m_currentFilePath.toStdString()](application::CancellationToken cancel) {
            return readRow(format, path, id, audioPath, cancel);
        },
        {taken,
         // A stick that is gone or cannot be read says nothing against what
         // the player has, and is no error of the player's.
         [taken](const QString &) { taken(std::nullopt); }, [] {}});
    return true;
}

void PlaybackController::takeLoadedRow(LoadedRow &&row)
{
    if (!row.analysisFile.empty()) {
        m_loadedAnalysisFile = std::move(row.analysisFile);
    }
    if (row.analysis) {
        domain::TrackAnalysis &now = *row.analysis;
        const domain::TrackAnalysis &had = m_loadedAnalysis;
        // Missing or damaged, for all that is known: that part stays.
        if (!now.complete) {
            const bool lessOfIt = now.waveformLook == domain::WaveformLook::RekordboxBlue
                && had.waveformLook == domain::WaveformLook::RekordboxThreeBand;
            if (now.waveform.empty() || lessOfIt) {
                now.waveform = had.waveform;
                now.waveformLook = had.waveformLook;
                now.detail = m_loadedDetail;
            }
            if (now.beats.empty()) {
                now.beats = had.beats;
                now.beatRateRecorded = had.beatRateRecorded;
            }
        }
        // In the form an analysis is kept in, which a list from the cache
        // went through already and one read from the stick did not.
        const bool same = TrackAnalysisCache::serialise(now) == TrackAnalysisCache::serialise(had);
        const bool waited = m_analysisPending && now.complete;
        if (same && !waited) {
            m_loadedAnalysis.complete = now.complete;
            m_loadedDetailKept = !now.detail.columns.empty();
            m_loadedDetail = std::move(now.detail);
        } else {
            m_analysisPending = m_analysisPending && !waited;
            takeAnalysis(std::move(now));
            emit loadedAnalysisChanged();
        }
    }
    const double bpm = row.bpm.value_or(m_bpm);
    const QString key = row.key.value_or(m_musicKey);
    if (bpm != m_bpm || key != m_musicKey) {
        m_bpm = bpm;
        m_musicKey = key;
        emit tempoAndKeyChanged();
    }
    if (row.cues) {
        takeStickCues(shiftedCues(*row.cues, m_cueShiftMs));
    }
    emit rowReadAgain(row.cues.has_value());
    tellOfCues();
}

void PlaybackController::readAgainAfterWrite(bool loadedTrackWritten)
{
    // A write has just finished, and its library may now say something
    // else about any track: a sample rate recorded, a grid replaced. The
    // kept analyses of every library go, which costs a read each, rather
    // than tell apart which one the write was on.
    forgetAnalyses();
    if (!libraryBusyAt(m_currentLibraryPath)) {
        if (loadedTrackWritten && m_detailWanted) {
            // What the popup shows may be what the write replaced: it
            // stays until the new one is in.
            m_detailStale = m_detailSerial == m_trackSerial;
        } else if (loadedTrackWritten && m_detailSerial >= 0) {
            // Nobody looks: read when the popup opens again.
            m_detailSerial = -1;
            m_detailWaveform.clear();
            emit detailWaveformChanged();
        }
        // A track loaded during the write: its analysis now, for the
        // player bar and the popup's overview below. Before the popup's
        // read, which hands that overview over where the audio fails.
        if (m_analysisPending) {
            m_analysisPending = false;
            if (m_hasTrack) {
                readLoadedAnalysis();
            }
            emit loadedAnalysisChanged();
        }
        if (!(loadedTrackWritten && readLoadedRowAgain()) && m_detailWanted) {
            requestDetailWaveform();
        }
    }
    if (m_advanceWhenLibraryFree && !libraryBusyAt(followed().libraryPath)) {
        m_advanceWhenLibraryFree = false;
        if (m_player && m_player->mediaStatus() == QMediaPlayer::EndOfMedia) {
            next();
        }
    }
}

QVariant PlaybackController::queueValue(int row, const QByteArray &role) const
{
    const QPointer<QAbstractItemModel> &model = followed().model;
    if (!model || row < 0 || row >= model->rowCount()) {
        return {};
    }
    // A model need not have every role, and must not be asked for one it
    // has not: QML's ListModel crashes on a role of -1.
    const int roleId = model->roleNames().key(role, -1);
    if (roleId < 0) {
        return {};
    }
    return model->data(model->index(row, 0), roleId);
}

int PlaybackController::currentQueueRow() const
{
    // By the id it has in the queue's own library: another library has an
    // id like it only by coincidence.
    return m_hasTrack ? queueRowOf(loadedIdIn(followed().format, followed().libraryPath)) : -1;
}

int PlaybackController::queueRowOf(const QString &sourceId) const
{
    const QPointer<QAbstractItemModel> &model = followed().model;
    if (!model || sourceId.isEmpty()) {
        return -1;
    }
    const int role = model->roleNames().key("sourceId", -1);
    if (role < 0) {
        return -1;
    }
    const int rows = model->rowCount();
    for (int row = 0; row < rows; ++row) {
        if (model->data(model->index(row, 0), role).toString() == sourceId) {
            // A recording among a list's rows (Browse's Own Recordings) is
            // no row of the queue: nothing comes next after one.
            return queueValue(row, "recording").toBool() ? -1 : row;
        }
    }
    return -1;
}

int PlaybackController::playableRowFrom(int row, int step) const
{
    const Queue &queue = followed();
    if (!queue.model || row < 0) {
        return -1;
    }
    const int rows = queue.model->rowCount();
    // Not asked of the disk for a folder: the check is made in the
    // background once the row is loaded, which also steps over a file that
    // has gone.
    const bool folder = isFolder(queue.format);
    // The queue's library resolved to a browsed-backup root once for the
    // whole walk: a row whose audio is only in a browsed backup's archive
    // is playable too (load() extracts it on demand, #226), and asking
    // every row's path its own walk up would read the marker per row.
    std::optional<infrastructure::local::BrowsedBackupRoot> backupRoot;
    if (!folder) {
        backupRoot =
            infrastructure::local::BrowsedBackupRoot::atOrAbove(pathFromUtf8(queue.libraryPath.toStdString()));
    }
    for (int candidate = row + step; candidate >= 0 && candidate < rows; candidate += step) {
        const QString filePath = queueValue(candidate, "filePath").toString();
        if (queueValue(candidate, "streamingSource").toString().isEmpty() && !filePath.isEmpty()
            && !queueValue(candidate, "unreadable").toBool() && !queueValue(candidate, "recording").toBool()
            && (folder || QFile::exists(filePath)
                || (backupRoot && backupRoot->entryFor(pathFromUtf8(filePath.toStdString()))))) {
            return candidate;
        }
    }
    return -1;
}

void PlaybackController::loadQueueRow(int row, bool startPlaying)
{
    const QString format = followed().format;
    const QString libraryPath = followed().libraryPath;
    if (row < 0 || libraryBusyAt(libraryPath)) {
        return;
    }
    // A row whose file is on a stick a restore is replacing (#342), also
    // in a queue of a library elsewhere: as load().
    if (refusedByRestore(queueValue(row, "filePath").toString(), libraryPath)) {
        return;
    }
    // The row left, as the queue's library names it.
    const QString previousSourceId = loadedIdIn(format, libraryPath);
    load(format, libraryPath, queueValue(row, "sourceId").toString(),
         queueValue(row, "filePath").toString(), queueValue(row, "title").toString(),
         queueValue(row, "artist").toString(), queueValue(row, "artworkPath").toString(),
         queueValue(row, "cues").toList(), queueValue(row, "fallbackArtworkPath").toString(), startPlaying);
    emit advanced(previousSourceId);
}

void PlaybackController::loadOrNext(const QString &format, const QString &libraryPath, const QString &sourceId,
                                    const QString &filePath, const QString &title, const QString &artist,
                                    const QString &artworkPath)
{
    m_unplayable.clear();
    m_folderStep = +1;
    load(format, libraryPath, sourceId, filePath, title, artist, artworkPath, {});
    m_folderStep = 0;
}

void PlaybackController::next()
{
    m_unplayable.clear();
    m_folderStep = +1;
    loadQueueRow(playableRowFrom(currentQueueRow(), +1));
    m_folderStep = 0;
}

void PlaybackController::previous()
{
    m_unplayable.clear();
    m_folderStep = -1;
    loadQueueRow(playableRowFrom(currentQueueRow(), -1));
    m_folderStep = 0;
}

void PlaybackController::skipBeats(int beats)
{
    if (!m_hasTrack || beats == 0) {
        return;
    }
    const std::vector<double> grid(m_beatTimesMs.cbegin(), m_beatTimesMs.cend());
    seek(static_cast<qint64>(domain::positionAfterSkippingBeats(
        grid, static_cast<double>(position()), beats, static_cast<double>(duration()))));
}

void PlaybackController::wantArtworkFile()
{
    m_wantsArtworkFile = true;
    // The track loaded already was read without its picture being wanted.
    if (m_hasTrack && isFolder(m_currentFormat) && !m_playableFilePath.isEmpty()) {
        readFolderDetails(m_playableFilePath);
    }
}

void PlaybackController::setDesktopMediaControls(bool enabled)
{
    if (enabled == m_desktopMediaControls) {
        return;
    }
    m_desktopMediaControls = enabled;
#if defined(Q_OS_LINUX)
    if (enabled) {
        auto *service = new MprisService(this);
        // No session bus, or no name to be had on it: then there is no
        // service, rather than one that looks alive and hears nothing.
        if (service->start()) {
            m_mpris = service;
            wantArtworkFile();
        } else {
            delete service;
        }
    } else {
        delete m_mpris;
        m_mpris = nullptr;
        m_wantsArtworkFile = false;
    }
#endif
    emit desktopMediaControlsChanged();
}

void PlaybackController::play()
{
    if (!m_hasTrack) {
        return;
    }
    if (audioOnItsWay()) {
        // The archive extract, or the look at a folder's file, has not
        // landed yet: remember the press, and start playback when it does.
        setPlayWhenExtracted(true);
        return;
    }
    if (m_player) {
        startPlaying();
    }
}

void PlaybackController::startPlaying()
{
    if (!playing() && m_seekWhenLoadedMs < 0) {
        emit aboutToPlay();
    }
    qCInfo(lcPlayback) << "play at" << m_player->position() << "in status" << m_player->mediaStatus();
    m_folderWantsPlay = true;
    m_startGuard->play();
}

void PlaybackController::pause()
{
    // While the extract runs nothing is playing: it lands paused.
    setPlayWhenExtracted(false);
    m_folderWantsPlay = false;
    if (m_hasTrack && m_player) {
        qCInfo(lcPlayback) << "pause at" << m_player->position();
        m_player->pause();
    }
}

void PlaybackController::togglePlay()
{
    if (!m_hasTrack) {
        return;
    }
    if (audioOnItsWay()) {
        // Nothing is playing yet; the press flips what the extract will
        // do when it lands.
        setPlayWhenExtracted(!m_playWhenExtracted);
        return;
    }
    if (!m_player) {
        return;
    }
    if (playing() || m_playWhenExtracted) {
        pause();
    } else {
        startPlaying();
    }
}

void PlaybackController::seek(qint64 positionMs)
{
    if (audioOnItsWay()) {
        // No audio has landed yet: there is nothing to move, and a seek
        // into a file that has not loaded is not kept for later. Not
        // reported as done either: seeked() is forwarded as MPRIS's
        // Seeked, and the seek has not happened.
        return;
    }
    // Not before the file's start on the player's timeline (#109): just
    // past the frame FFmpeg's trim cuts, 2 ms into a usual 44.1 kHz LAME
    // or Lavc MP3, 0 for anything without one (PlayerStartGuard).
    if (m_player) {
        const auto status = m_player->mediaStatus();
        positionMs = m_startGuard->seek(positionMs);
        if (status == QMediaPlayer::LoadingMedia) {
            // Made once it has loaded, and said then.
            qCInfo(lcPlayback) << "seek" << positionMs << "kept until loaded";
            m_seekWhenLoadedMs = positionMs;
            return;
        }
        qCInfo(lcPlayback) << "seek" << positionMs << "in status" << status << "now at" << m_player->position();
        m_seekWhenLoadedMs = -1;
    }
    emit seeked(positionMs);
}

bool PlaybackController::jumpToHotCue(int number)
{
    if (!m_hasTrack) {
        return false;
    }
    if (audioOnItsWay()) {
        // No audio has landed yet: there is no cue position to jump to,
        // and seek() would only report a move that never happened.
        return false;
    }
    for (const QVariant &value : std::as_const(m_shownCues)) {
        const QVariantMap cue = value.toMap();
        if (cue.value(QStringLiteral("kind")).toString() == QLatin1String("hot") &&
            cue.value(QStringLiteral("hotCueNumber")).toInt() == number) {
            // The nearest millisecond, not the one below: a rekordbox cue
            // moved onto the playback timeline rarely lands on a whole one.
            seek(std::llround(cue.value(QStringLiteral("positionMs")).toDouble()));
            return true;
        }
    }
    return false;
}

void PlaybackController::stop()
{
    qCInfo(lcPlayback) << "stop";
    emit trackAboutToChange();
    if (m_player) {
        m_player->stop();
        // Clearing the source, not just stopping playback, is what actually
        // releases the underlying file handle -- QMediaPlayer's backend (on
        // Linux, GStreamer/FFmpeg) keeps a track's file open as long as a
        // source is loaded, playing or not. Without this, ejecting a stick
        // right after playing a track from it consistently failed with
        // "target is busy": stop() left hasTrack false (so the UI correctly
        // showed no track loaded) while the real file descriptor stayed open
        // underneath, which the UI had no way to reveal.
        m_player->setSource(QUrl());
    }
    m_hasTrack = false;
    m_analysisPending = false;
    setPlayWhenExtracted(false);
    setDamagedInBackup(false);
    m_currentFormat.clear();
    m_currentSourceId.clear();
    m_loadedAs.clear();
    m_currentFilePath.clear();
    m_playerCoverFile.clear();
    dropExtractedAudioFile();
    clearLoadedAnalysis();
    ++m_trackSerial;
    dropDetailWaveform();
    dropKeptQueue();
    m_stagedPads.clear();
    takeStickCues({});
    m_cueShiftMs = 0.0;
    m_cueShiftFrom.reset();
    m_beatShiftMs = 0.0;
    m_cuesUntold = true;
    emit loadedAnalysisChanged();
    emit trackChanged();
    markDurationKnown();
    tellOfCues();
    emit queueChanged();
}

void PlaybackController::meterBuffer(const QAudioBuffer &buffer)
{
    // A buffer still in the queue from before a pause or a stop.
    if (!playing() || !buffer.isValid()) {
        return;
    }
    if (!m_buffersArrive) {
        m_buffersArrive = true;
        emit liveLevelsChanged();
    }
    const QAudioFormat format = buffer.format();
    domain::SampleFormat sampleFormat;
    switch (format.sampleFormat()) {
    case QAudioFormat::UInt8: sampleFormat = domain::SampleFormat::UInt8; break;
    case QAudioFormat::Int16: sampleFormat = domain::SampleFormat::Int16; break;
    case QAudioFormat::Int32: sampleFormat = domain::SampleFormat::Int32; break;
    case QAudioFormat::Float: sampleFormat = domain::SampleFormat::Float; break;
    default: return;
    }
    const domain::AudioLevels levels = m_meter.feed(buffer.constData<void>(),
        static_cast<std::size_t>(buffer.frameCount()), format.channelCount(), sampleFormat, format.sampleRate());
    m_levels = levels;
    emit levelsChanged();
    if (levels.beat) {
        ++m_beatCount;
        emit beatCountChanged();
    }
}

void PlaybackController::clearLevels()
{
    m_meter.reset();
    if (m_levels.low == 0.0 && m_levels.mid == 0.0 && m_levels.high == 0.0) {
        return;
    }
    m_levels = {};
    emit levelsChanged();
}

void PlaybackController::setErrorMessage(const QString &message)
{
    if (m_errorMessage == message) {
        return;
    }
    m_errorMessage = message;
    emit errorMessageChanged();
}

}  // namespace seabass::gui
