// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/original_analysis_view.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <map>
#include <optional>

#include "application/path_key.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "gui/beat_grid_display.hpp"
#include "gui/edit/analysis_restore_prepare.hpp"
#include "gui/edit/changes/kept_analysis_save.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/engine/engine_track_rows.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_beat_grid_reader.hpp"
#include "infrastructure/local/kept_engine_analysis_file.hpp"
#include "infrastructure/local/kept_rekordbox_analysis_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_analysis_merge.hpp"
#include "infrastructure/rekordbox/anlz_byte_source.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/rekordbox_waveform_reader.hpp"

namespace seabass::gui
{

namespace
{

namespace fs = std::filesystem;

// The kept analysis files of one set, served by the paths the readers ask
// for (relative to PIONEER, as anlzRelativePath() spells them): the kept
// bytes are read where they are, in memory, never put back on the stick.
class KeptAnlzSource : public infrastructure::rekordbox::AnlzByteSource
{
public:
    explicit KeptAnlzSource(const infrastructure::local::KeptAnlzFileSet &set)
    {
        using infrastructure::rekordbox::anlzSiblingRelativePath;
        const auto keep = [this](const std::string &path, const std::optional<std::string> &bytes) {
            if (bytes) {
                m_files.emplace(path, *bytes);
            }
        };
        keep(anlzSiblingRelativePath(set.datPath, ".DAT"), set.dat);
        keep(anlzSiblingRelativePath(set.datPath, ".EXT"), set.ext);
        keep(anlzSiblingRelativePath(set.datPath, ".2EX"), set.twoEx);
    }

    std::optional<std::string> read(const std::string &relativePath, bool *damaged = nullptr) override
    {
        const auto found = m_files.find(relativePath);
        return found == m_files.end() ? std::nullopt : std::optional<std::string>(found->second);
    }

private:
    std::map<std::string, std::string> m_files;
};

QByteArray columnBytes(const domain::DetailWaveform &detail)
{
    // As PlaybackController hands its detail over: three bytes a column.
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

KeptOriginalView rekordboxOriginal(const fs::path &root, const std::string &pioneerRoot, const std::string &key,
                                   const std::string &sourceId, const std::string &filePath)
{
    KeptOriginalView view;
    view.library = "rekordbox";
    const infrastructure::local::StickKeptRekordboxAnalysisStore store(root);
    auto found = store.find(key);
    if (found.status == infrastructure::local::KeptRekordboxAnalysisLookup::Status::None) {
        return view;
    }
    if (found.status == infrastructure::local::KeptRekordboxAnalysisLookup::Status::Damaged) {
        view.why = "what is kept cannot be read";
        return view;
    }
    // Of another file than the one there now: not this track's original
    // (as the restore refuses it).
    std::error_code ec;
    if (fs::file_size(pathFromUtf8(filePath), ec) != found.entry.audioFileSize || ec) {
        view.why = "kept of the audio file as it was before it changed";
        return view;
    }
    // The set of the analysis file the shown row names: two sets are the
    // two libraries' rows naming two files, and each holds the grid its
    // own rows had.
    std::optional<std::string> rowsFile;
    try {
        rowsFile = infrastructure::rekordbox::findAnlzPathForTrackId(pioneerRoot,
                                                                     static_cast<std::uint32_t>(std::stoul(sourceId)));
    } catch (const std::exception &) {
    }
    if (!rowsFile) {
        view.why = "the row's analysis file cannot be read";
        return view;
    }
    keptFollowsItsTrack(found.entry, {*rowsFile},
                        infrastructure::paths::spellingBelowStickRoot(pathToUtf8(root), filePath).value_or(std::string()),
                        pathToUtf8(root));
    const auto set = std::find_if(found.entry.files.begin(), found.entry.files.end(), [&](const auto &one) {
        return one.dat.has_value() && application::normalizedPathKey(one.datPath) == application::normalizedPathKey(*rowsFile);
    });
    if (set == found.entry.files.end()) {
        view.why = "the row names another analysis file than the one kept";
        return view;
    }
    KeptAnlzSource source(*set);
    const domain::TrackAnalysis analysis = infrastructure::rekordbox::readTrackAnalysis(source, set->datPath);
    view.beats = analysis.beats;
    view.beatRateRecorded = analysis.beatRateRecorded;
    view.detail = infrastructure::rekordbox::readDetailWaveform(source, set->datPath);
    view.available = !view.beats.empty() || !view.detail.columns.empty();
    if (!view.available) {
        view.why = "what is kept holds no grid or waveform";
        return view;
    }
    // Seabass's own grid now, by the rule the restore goes by.
    const auto record = store.findRecord(key);
    if (record.status == infrastructure::local::KeptRekordboxRecordLookup::Status::Found && set->datPath.size() > 1) {
        try {
            const std::string now = infrastructure::rekordbox::pqtzGridFingerprint(
                infrastructure::rekordbox::AnlzFile::readRaw(pathToUtf8(root / pathFromUtf8(set->datPath.substr(1)))));
            SeabassGridsOnStick seabass;
            view.nowIsSeabass = seabass.isSeabass(root, now, record.record);
        } catch (const std::exception &) {
            // A .DAT that cannot be read now: whose it is stays unknown.
        }
    }
    return view;
}

KeptOriginalView engineOriginal(const fs::path &root, const std::string &engineLibraryPath, const std::string &key,
                                const std::string &sourceId)
{
    KeptOriginalView view;
    view.library = "engine";
    infrastructure::local::StickKeptEngineAnalysisStore store(root);
    const auto found = store.find(key);
    if (found.status == application::KeptEngineAnalysisLookup::Status::None) {
        return view;
    }
    if (found.status == application::KeptEngineAnalysisLookup::Status::Damaged) {
        view.why = "what is kept cannot be read";
        return view;
    }
    // The row it was kept for, as the restore's writer checks it: the same
    // id, the same Track.path and the same library.
    std::int64_t id = 0;
    try {
        id = std::stoll(sourceId);
    } catch (const std::exception &) {
        view.why = "the row cannot be read";
        return view;
    }
    std::string error;
    const infrastructure::StickDatabaseRead read = infrastructure::StickDatabaseRead::engine(engineLibraryPath);
    const auto row = infrastructure::engine::readEngineAnalysisRow(read.pathUtf8(), id, &error);
    if (!row) {
        view.why = "the row cannot be read";
        return view;
    }
    if (found.entry.libraryUuid != row->libraryUuid) {
        view.why = "kept from another Engine library";
        return view;
    }
    if (found.entry.trackFile != row->trackFile) {
        view.why = "kept for a row of another file";
        return view;
    }
    if (found.entry.trackId != id) {
        view.why = "kept for another row of this file";
        return view;
    }
    const auto grid = infrastructure::engine::beatGridOfColumns(found.entry.original);
    view.beats = grid.beats;
    view.beatRateRecorded = grid.rateRecorded;
    view.available = !view.beats.empty();
    if (!view.available) {
        view.why = "what is kept holds no grid";
        return view;
    }
    // Shown all the same where it would not go back: it is still the
    // original, and the note says so. A moment's view: the restore asks
    // again when it is staged and when it is saved.
    try {
        application::EngineAnalysisColumns now = row->columns;
        now.overviewFileRelativePath = infrastructure::engine::engineOverviewFileRelativePath(row->libraryUuid, id);
        now.overviewFile = infrastructure::engine::readEngineOverviewFile(engineLibraryPath, now.overviewFileRelativePath);
        const auto refusal = infrastructure::engine::keptEngineRestoreRefusal(found.entry, now);
        if (refusal.kind != infrastructure::engine::EngineRestoreRefusal::Kind::None) {
            view.note = "cannot go back: " + refusal.reason;
            return view;
        }
    } catch (const std::exception &) {
        view.note = "not known whether it can go back";
        return view;
    }
    // The track's restore puts back only what Analyse again kept beside
    // rekordbox's (its record names it); any other Engine original goes
    // back from Beat Grids & Waveforms, where that page can see the track.
    const auto record = infrastructure::local::StickKeptRekordboxAnalysisStore(root).findRecord(key);
    if (record.status != infrastructure::local::KeptRekordboxRecordLookup::Status::Found || record.record.engineKept.empty()
        || record.record.engineKept != keptEngineOriginalFingerprint(found.entry)) {
        view.note = "not put back by Restore original analysis";
    }
    return view;
}

}  // namespace

KeptOriginalView readKeptOriginalView(const std::string &format, const std::string &libraryPath,
                                      const std::string &sourceId, const std::string &filePath)
{
    try {
        if (libraryPath.empty() || filePath.empty()) {
            return {};
        }
        const fs::path root = pathFromUtf8(infrastructure::paths::normalStickRootForCatalogPath(libraryPath));
        const std::string relative = application::stickRelativePathOf(filePath, pathToUtf8(root));
        if (relative.empty()) {
            return {};
        }
        const std::string key = application::normalizedPathKey(relative);
        if (format == "engine") {
            return engineOriginal(root, libraryPath, key, sourceId);
        }
        // A OneLibrary row (Browse's Device Library Plus) plays with no
        // analysis read at all (PlaybackController reads rekordbox's and
        // Engine's only), so the popup has no grid or waveform of the
        // library's to set an original beside.
        return format == "rekordbox" ? rekordboxOriginal(root, libraryPath, key, sourceId, filePath) : KeptOriginalView{};
    } catch (const std::exception &) {
        KeptOriginalView none;
        none.why = "what is kept cannot be read";
        return none;
    }
}

OriginalAnalysisView::OriginalAnalysisView(QObject *parent) : QObject(parent) {}

void OriginalAnalysisView::request(const QString &format, const QString &libraryPath, const QString &sourceId,
                                   const QString &filePath)
{
    const QString key = format + QLatin1Char('\n') + libraryPath + QLatin1Char('\n') + sourceId + QLatin1Char('\n')
                        + filePath;
    // Another track's answer is not this one's: gone at once.
    if (key != m_key) {
        m_key = key;
        take({});
    }
    const std::string fmt = format.toStdString();
    const std::string library = libraryPath.toStdString();
    const std::string id = sourceId.toStdString();
    const std::string file = filePath.toStdString();
    m_request.restart(
        key, QString::fromStdString(infrastructure::paths::normalStickRootForCatalogPath(library)),
        [fmt, library, id, file](application::CancellationToken cancel) {
            return cancel.cancelled() ? KeptOriginalView{} : readKeptOriginalView(fmt, library, id, file);
        },
        {[this](KeptOriginalView &&view) { take(std::move(view)); }, [this](const QString &) { take({}); }, [] {}});
}

void OriginalAnalysisView::release()
{
    m_request.cancel();
    m_key.clear();
    take({});
}

void OriginalAnalysisView::take(KeptOriginalView view)
{
    m_view = std::move(view);
    m_detail = QVariantMap{{QStringLiteral("columns"), columnBytes(m_view.detail)},
                           {QStringLiteral("msPerColumn"), m_view.detail.msPerColumn},
                           {QStringLiteral("look"), QString::fromLatin1(domain::waveformLookName(m_view.detail.look))}};
    emit changed();
}

QVariantList OriginalAnalysisView::beatTicksAt(double durationMs, double widthPx, double shiftMs) const
{
    if (!m_view.available || m_view.beats.empty()) {
        return {};
    }
    std::vector<domain::Beat> shifted = m_view.beats;
    for (domain::Beat &beat : shifted) {
        beat.timeMs += shiftMs;
    }
    return beatTicksForDisplay(shifted, m_view.beatRateRecorded, durationMs, widthPx);
}

}  // namespace seabass::gui
