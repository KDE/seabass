// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/import_track_change.hpp"
#include "infrastructure/hashing/sha256.hpp"

#include <QDir>
#include <QTemporaryFile>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <unordered_set>
#include <vector>

#include "domain/import_field_checks.hpp"
#include "domain/junk_cue.hpp"
#include "application/path_key.hpp"
#include "application/use_cases/collapse_catalog_rows.hpp"
#include "application/ports/analysis_writer.hpp"
#include "domain/mp3_lead_in.hpp"
#include "domain/sync_planning.hpp"
#include "application/use_cases/grid_under_taken_cues.hpp"
#include "gui/edit/changes/analysis_ledger_record.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/copy_analysis_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/qt_path.hpp"
#include "gui/edit/save_context.hpp"
#include "infrastructure/audio/playback_timeline.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/whole_file.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_beat_grid_reader.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/absence_check.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "infrastructure/rekordbox/anlz_analysis_merge.hpp"
#include "infrastructure/rekordbox/anlz_builder.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/anlz_path_index.hpp"
#include "infrastructure/rekordbox/anlz_player_stub.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#ifdef SEABASS_HAVE_TAGLIB
#include "infrastructure/audio/exact_sample_count.hpp"
#endif
#include "infrastructure/engine/engine_artwork.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/engine_track_rows.hpp"
#include "infrastructure/local/analysis_backup.hpp"
#include "infrastructure/local/rekordbox_analysis_source.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/engine/engine_library_layout.hpp"
#include "infrastructure/rekordbox/anlz_byte_source.hpp"
#include "infrastructure/rekordbox/rekordbox_waveform_reader.hpp"
#include "infrastructure/stick_job_gate.hpp"
#include "infrastructure/no_replace_rename.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "infrastructure/track_import/copy_ahead.hpp"
#include "infrastructure/track_import/verified_file_copy.hpp"

namespace seabass::gui
{

namespace
{

namespace fs = std::filesystem;

constexpr const char *Label = "track-import";

// The imports of this save that go onto the stick without a beat grid
// from Seabass's analysis, by change id: those the import's result named
// (ImportTrackChange::notAnalysed), and those whose analysis the save
// left out for a file replaced on the computer since, which nothing named.
struct WithoutGrid
{
    std::set<QString> named;
    std::set<QString> replaced;
};

// Notes `id` as an import without a beat grid, `named` or not. Once the
// save has committed, the summary counts those that landed: the save is
// where the person sees what reached the stick.
void noteWithoutGrid(SaveContext &ctx, const QString &id, bool named)
{
    static const std::string key = "track-import:without-grid";
    bool created = false;
    auto &notes = ctx.sharedForWholeSave<WithoutGrid>(key, [&]() {
        created = true;
        return std::make_unique<WithoutGrid>();
    });
    (named ? notes.named : notes.replaced).insert(id);
    if (!created) {
        return;
    }
    ctx.onAfterCommit([&ctx](const SaveContext::AfterCommit &after) {
        const auto *notes = ctx.sharedForWholeSaveIfPresent<WithoutGrid>(key);
        if (notes == nullptr) {
            return;
        }
        const auto landedOf = [&after](const std::set<QString> &ids) {
            int n = 0;
            for (const QString &id : ids) {
                n += after.appliedIds.contains(id) && !after.skippedIds.contains(id) ? 1 : 0;
            }
            return n;
        };
        const int landed = landedOf(notes->named);
        const int replaced = landedOf(notes->replaced);
        if (replaced == 1) {
            ctx.addSummaryNote(QStringLiteral("One imported track went onto the stick without its analysis: its file "
                                              "was changed on the computer after it was analysed."));
        } else if (replaced > 1) {
            ctx.addSummaryNote(QStringLiteral("%1 imported tracks went onto the stick without their analysis: their "
                                              "files were changed on the computer after they were analysed.")
                                   .arg(replaced));
        }
        if (landed == 1) {
            ctx.addSummaryNote(QStringLiteral("One imported track went onto the stick without a beat grid from "
                                              "Seabass's analysis. The import named it, with the reason."));
        } else if (landed > 1) {
            ctx.addSummaryNote(QStringLiteral("%1 imported tracks went onto the stick without a beat grid from "
                                              "Seabass's analysis. The import named them, with the reasons.")
                                   .arg(landed));
        }
    });
}

// The exports of this save whose cue points came from rekordbox (or
// OneLibrary) and whose Engine grid on the other stick was not taken with
// them (#454), by change id.
struct EngineGridLeftOut
{
    struct Track
    {
        QString name;
        // Engine's grid would have put this many of the cue points off the
        // beat; 0 where they could not be compared.
        int offTheBeat = 0;
        // Why rekordbox's analysis did not go in instead, as written; empty
        // where it did.
        QString notWritten;
    };
    std::map<QString, Track> byId;
};

// The names, the first ten of them, as the export page names tracks, each
// with what `after` holds for it (in brackets) where it has something.
QString namedTracks(const std::vector<QString> &names, const std::vector<QString> &after = {})
{
    constexpr std::size_t Named = 10;
    QString list;
    for (std::size_t i = 0; i < names.size() && i < Named; ++i) {
        list += (i == 0 ? QStringLiteral("\"") : QStringLiteral(", \"")) + names[i] + QStringLiteral("\"");
        if (i < after.size() && !after[i].isEmpty()) {
            list += QStringLiteral(" (") + after[i] + QStringLiteral(")");
        }
    }
    if (names.size() > Named) {
        list += QStringLiteral(" and %1 more").arg(names.size() - Named);
    }
    return list;
}

// Notes `id` for the summary, once its analysis is written. Once the save
// has committed, the tracks that landed are said, grouped: those that got
// rekordbox's grid in Engine DJ, and those that got none.
void noteEngineGridLeftOut(SaveContext &ctx, const QString &id, EngineGridLeftOut::Track track)
{
    static const std::string key = "track-import:engine-grid-left-out";
    bool created = false;
    auto &notes = ctx.sharedForWholeSave<EngineGridLeftOut>(key, [&]() {
        created = true;
        return std::make_unique<EngineGridLeftOut>();
    });
    notes.byId[id] = std::move(track);
    if (!created) {
        return;
    }
    ctx.onAfterCommit([&ctx](const SaveContext::AfterCommit &after) {
        const auto *notes = ctx.sharedForWholeSaveIfPresent<EngineGridLeftOut>(key);
        if (notes == nullptr) {
            return;
        }
        std::vector<const EngineGridLeftOut::Track *> rekordbox;
        std::vector<const EngineGridLeftOut::Track *> none;
        for (const auto &[id, track] : notes->byId) {
            if (after.appliedIds.contains(id) && !after.skippedIds.contains(id)) {
                (track.notWritten.isEmpty() ? rekordbox : none).push_back(&track);
            }
        }
        const auto namesOf = [](const std::vector<const EngineGridLeftOut::Track *> &tracks) {
            std::vector<QString> names;
            for (const auto *track : tracks) {
                names.push_back(track->name);
            }
            return namedTracks(names);
        };
        const auto offTheBeat = [](const EngineGridLeftOut::Track &track) {
            return track.offTheBeat > 0 ? QStringLiteral("would have put %1 of them off the beat").arg(track.offTheBeat)
                                        : QStringLiteral("could not be compared with them");
        };
        if (rekordbox.size() == 1) {
            ctx.addSummaryNote(QStringLiteral("\"%1\" got the beat grid of its rekordbox analysis in Engine DJ, not the "
                                              "one Engine DJ has for it on the other stick: its cue points come from "
                                              "rekordbox, and Engine DJ's grid %2.")
                                   .arg(rekordbox.front()->name, offTheBeat(*rekordbox.front())));
        } else if (rekordbox.size() > 1) {
            ctx.addSummaryNote(QStringLiteral("%1 tracks got the beat grid of their rekordbox analysis in Engine DJ, not "
                                              "the one Engine DJ has for them on the other stick: their cue points come "
                                              "from rekordbox, and Engine DJ's grid would have put some of them off the "
                                              "beat, or could not be compared with them. The tracks are: %2.")
                                   .arg(rekordbox.size())
                                   .arg(namesOf(rekordbox)));
        }
        if (none.size() == 1) {
            ctx.addSummaryNote(QStringLiteral("\"%1\" went into Engine DJ without a beat grid: its cue points come from "
                                              "rekordbox, Engine DJ's grid on the other stick %2, and the analysis of "
                                              "rekordbox could not go in instead: %3. It plays without a beat grid until "
                                              "Engine DJ or the player analyses it.")
                                   .arg(none.front()->name, offTheBeat(*none.front()), none.front()->notWritten));
        } else if (none.size() > 1) {
            std::vector<QString> named;
            std::vector<QString> why;
            for (const auto *track : none) {
                named.push_back(track->name);
                why.push_back(track->notWritten);
            }
            ctx.addSummaryNote(QStringLiteral("%1 tracks went into Engine DJ without a beat grid: their cue points come "
                                              "from rekordbox, Engine DJ's grid on the other stick would have put some "
                                              "of them off the beat, or could not be compared with them, and the "
                                              "analysis of rekordbox could not go in instead. They play without a beat "
                                              "grid until Engine DJ or the player analyses them. The tracks are: %2.")
                                   .arg(none.size())
                                   .arg(namedTracks(named, why)));
        }
    });
}

// `text` with every spelling of `path` in it cut to the file's name. The
// texts of a change end up in the stick's own log, which goes wherever
// the stick goes: a folder of the computer (and its owner's name in it)
// does not.
std::string withNameOnly(std::string text, const std::string &path)
{
    const std::string name = pathToUtf8(pathFromUtf8(path).filename());
    for (const std::string &spelled : {path, pathToUtf8(pathFromUtf8(path).make_preferred())}) {
        if (spelled.empty() || spelled == name) {
            continue;
        }
        for (size_t at = text.find(spelled); at != std::string::npos; at = text.find(spelled, at + name.size())) {
            text.replace(at, spelled.size(), name);
        }
    }
    return text;
}

std::string exportPdbUnder(const std::string &pioneerRoot)
{
    return pathToUtf8(pathFromUtf8(pioneerRoot) / "rekordbox" / "export.pdb");
}

// The two Pioneer rows of one track, from the one description.
infrastructure::rekordbox::PdbRowWriter::NewTrack deviceLibraryRow(const domain::ImportedTrack &track,
                                                                    std::uint64_t fileSizeBytes)
{
    infrastructure::rekordbox::PdbRowWriter::NewTrack row;
    row.pathOnStick = track.stickPath;
    row.title = track.title;
    row.artist = track.artist;
    row.album = track.album;
    row.albumArtist = track.albumArtist;
    row.genre = track.genre;
    row.label = track.label;
    row.remixer = track.remixer;
    row.composer = track.composer;
    row.key = track.key;
    row.comment = track.comment;
    row.bpm = track.bpm;
    row.durationSeconds = track.lengthSeconds;
    row.trackNumber = track.trackNumber;
    row.year = track.year;
    row.bitrate = track.bitrate;
    row.sampleDepth = track.bitDepth;
    row.sampleRateHz = track.sampleRateHz;
    row.fileSizeBytes = fileSizeBytes;
    row.date = track.date;
    return row;
}

infrastructure::onelibrary::OneLibraryCueWriter::NewTrack oneLibraryRow(const domain::ImportedTrack &track,
                                                                        const std::string &destination,
                                                                        std::uint64_t fileSizeBytes)
{
    infrastructure::onelibrary::OneLibraryCueWriter::NewTrack row;
    row.filePath = destination;
    row.title = track.title;
    row.artist = track.artist;
    row.album = track.album;
    row.albumArtist = track.albumArtist;
    row.genre = track.genre;
    row.label = track.label;
    row.remixer = track.remixer;
    row.composer = track.composer;
    row.key = track.key;
    row.comment = track.comment;
    row.bpm = track.bpm;
    row.lengthSeconds = track.lengthSeconds;
    row.trackNumber = track.trackNumber;
    row.year = track.year;
    row.bitrate = track.bitrate;
    row.bitDepth = track.bitDepth;
    row.sampleRateHz = track.sampleRateHz;
    row.fileSizeBytes = fileSizeBytes;
    row.date = track.date;
    return row;
}

// The analysis files the stick has, as rows spell them
// ("/PIONEER/USBANLZ/P01E/00009ECC/ANLZ0000.DAT"), and those this save
// has given out: where a new track's folder must not be.
struct AnalysisFoldersInUse
{
    explicit AnalysisFoldersInUse(const std::string &pioneerRoot)
    {
        const fs::path root = pathFromUtf8(pioneerRoot);
        const fs::path folder = root / "USBANLZ";
        std::error_code ec;
        if (fs::symlink_status(folder, ec).type() == fs::file_type::not_found) {
            return;  // a library without analysis files yet
        }
        fs::recursive_directory_iterator at(folder, fs::directory_options::skip_permission_denied, ec);
        for (const fs::recursive_directory_iterator end; !ec && at != end; at.increment(ec)) {
            // An error of its own each: one entry that cannot be asked
            // must not read as the end of the folder.
            std::error_code entryError;
            const bool isFile = at->is_regular_file(entryError);
            if (entryError) {
                complete = false;
                continue;
            }
            if (isFile) {
                const fs::path relative = fs::relative(at->path(), root, entryError);
                if (entryError) {
                    complete = false;
                    continue;
                }
                paths.insert("/PIONEER/" + pathToGenericUtf8(relative));
            }
        }
        complete = complete && !ec;
    }
    std::unordered_set<std::string> paths;
    // False when the folder could not be read to its end: what is free
    // is then not known, and no new analysis file is placed.
    bool complete = true;
};

// "..../a7.jpg" to "..../a7_m.jpg".
std::string mediumPictureOf(const std::string &small)
{
    return small.substr(0, small.size() - 4) + "_m.jpg";
}

}  // namespace

RekordboxAnalysisFiles rekordboxAnalysisFilesFor(const ImportAnalysis &analysis, const std::string &audioFile,
                                                 const std::string &stickPath, double durationSeconds)
{
    RekordboxAnalysisFiles out;
    out.isMp3 = domain::hasMp3Extension(audioFile);
    if (analysis.waveform.entries.empty()) {
        return out;
    }
    const std::optional<double> offset = infrastructure::audio::cueTimelineOffsetMs(audioFile);
    const double lengthMs = analysis.waveform.sampleRateHz > 0
                                ? 1000.0 * static_cast<double>(analysis.waveform.sampleCount) / analysis.waveform.sampleRateHz
                                : durationSeconds * 1000.0;
    if (offset) {
        for (domain::Beat beat : analysis.beats) {
            beat.timeMs += *offset;
            // Inside the track: the builder does not ask.
            if (beat.timeMs >= 0.0 && beat.timeMs <= lengthMs) {
                out.beats.push_back(beat);
            }
        }
    }
#ifdef SEABASS_HAVE_TAGLIB
    if (const auto exact = infrastructure::audio::readExactSampleCount(audioFile)) {
        out.sampleCount = exact->samples;
    }
#endif
    infrastructure::rekordbox::NewAnlzInput input;
    input.trackPath = stickPath;
    input.beats = out.beats;
    input.waveform = analysis.waveform;
    if (offset && *offset != 0.0 && !input.waveform.entries.empty()) {
        // The waveform with the grid: moved by as many entries as the
        // beats were moved by milliseconds, the track's length kept.
        auto &entries = input.waveform.entries;
        const auto shift = static_cast<std::ptrdiff_t>(std::llround(*offset * domain::WaveformEntriesPerSecond / 1000.0));
        const auto count = static_cast<std::ptrdiff_t>(entries.size());
        if (shift > 0 && shift < count) {
            entries.insert(entries.begin(), static_cast<std::size_t>(shift), domain::WaveformEntry{});
            entries.resize(static_cast<std::size_t>(count));
        } else if (shift < 0 && -shift < count) {
            entries.erase(entries.begin(), entries.begin() - shift);
            entries.resize(static_cast<std::size_t>(count));
        }
    }
    input.sampleRateHz = analysis.waveform.sampleRateHz;
    input.durationMs = lengthMs;
    if (out.isMp3 && out.sampleCount && *out.sampleCount <= 0xFFFFFFFFull) {
        input.mp3SampleCount = static_cast<std::uint32_t>(*out.sampleCount);
    }
    try {
        out.files = infrastructure::rekordbox::buildAnlzFiles(input);
    } catch (const std::invalid_argument &e) {
        out.error = e.what();
    }
    return out;
}

struct ImportRehearsal::Rows
{
    explicit Rows(const std::string &pdb)
        : writer(pdb)
    {
    }
    infrastructure::rekordbox::PdbRowWriter writer;
    // The playlist in use, and the rows whose entries went into it.
    std::optional<std::uint32_t> playlist;
    std::vector<std::uint32_t> entered;
    std::uint32_t analysisFiles = 0;
    std::optional<std::uint32_t> lastAdded;
};

ImportRehearsal::ImportRehearsal(const QString &pioneerRoot)
{
    if (pioneerRoot.isEmpty()) {
        return;
    }
    const std::string pdb = exportPdbUnder(pioneerRoot.toStdString());
    std::error_code ec;
    if (fs::is_regular_file(pathFromUtf8(pdb), ec)) {
        m_rows = std::make_unique<Rows>(pdb);
    }
}

ImportRehearsal::~ImportRehearsal() = default;

std::string ImportRehearsal::add(const domain::ImportedTrack &track, std::uint64_t fileSizeBytes, bool withCover,
                                 bool withAnalysisFile)
{
    if (!m_rows) {
        return {};
    }
    try {
        // Never committed: the writer's buffer is the rehearsal.
        auto row = deviceLibraryRow(track, fileSizeBytes);
        if (withCover) {
            row.artworkPath =
                infrastructure::rekordbox::PdbRowWriter::artworkPathFor('a', m_rows->writer.nextArtworkId());
        }
        if (withAnalysisFile) {
            // A name of the length the save's will have, in a folder no
            // real file is in, another for each track.
            char name[16];
            std::snprintf(name, sizeof name, "%08X", 0xFF000000u + m_rows->analysisFiles++);
            row.analyzePath = std::string("/PIONEER/USBANLZ/P07F/") + name + "/ANLZ0000.DAT";
        }
        const std::uint32_t id = m_rows->writer.addTrack(row);
        m_rows->lastAdded = id;
        if (m_rows->playlist) {
            m_rows->writer.appendPlaylistEntries(*m_rows->playlist, {id});
            m_rows->entered.push_back(id);
        }
    } catch (const std::exception &e) {
        return e.what();
    }
    return {};
}

std::string ImportRehearsal::enter(const QString &pioneerRoot, const std::string &file)
{
    if (!m_rows || !m_rows->playlist) {
        return {};
    }
    try {
        // Found as AddToPlaylistChange finds it.
        const auto ids = m_rows->writer.trackIdsForFile(pioneerRoot.toStdString(), file);
        if (ids.empty()) {
            return "export.pdb has no row for it";
        }
        m_rows->writer.appendPlaylistEntries(*m_rows->playlist, {ids.front()});
        m_rows->entered.push_back(ids.front());
    } catch (const std::exception &e) {
        return e.what();
    }
    return {};
}

std::optional<std::uint32_t> ImportRehearsal::lastAdded() const
{
    return m_rows ? m_rows->lastAdded : std::nullopt;
}

std::string ImportRehearsal::enterRow(std::optional<std::uint32_t> row)
{
    if (!m_rows || !m_rows->playlist) {
        return {};
    }
    if (!row) {
        return "export.pdb has no row for it";
    }
    try {
        m_rows->writer.appendPlaylistEntries(*m_rows->playlist, {*row});
        m_rows->entered.push_back(*row);
    } catch (const std::exception &e) {
        return e.what();
    }
    return {};
}

std::vector<std::uint32_t> ImportRehearsal::enteredForTesting() const
{
    return m_rows ? m_rows->entered : std::vector<std::uint32_t>();
}

bool importTitlesSpell(const std::vector<std::string> &titles, const std::string &path)
{
    std::string spelled;
    for (const std::string &title : titles) {
        if (title.empty()) {
            return false;
        }
        spelled += (spelled.empty() ? "" : "/") + title;
    }
    return !titles.empty() && spelled == path;
}

std::string ImportRehearsal::usePlaylist(const std::string &path, bool create, const std::vector<std::string> &titles)
{
    if (!m_rows) {
        return {};
    }
    try {
        if (importTitlesSpell(titles, path)) {
            // By its titles, never by the path: a title may hold a "/",
            // and another node may read as the same path (#347).
            const auto nodes = playlistNodesByTitles(m_rows->writer.playlistTree(), titles);
            if (nodes.size() > 1) {
                return "export.pdb has more than one playlist titled \"" + path + "\" in one folder";
            }
            m_rows->playlist.reset();
            if (!nodes.empty() && !nodes.front().isFolder) {
                m_rows->playlist = nodes.front().id;
            } else if (nodes.empty() && create) {
                m_rows->playlist = m_rows->writer.createPlaylist(pdbMakeFolders(m_rows->writer, titles), titles.back(),
                                                                 false, std::nullopt, /*titleMayHoldSlash=*/true);
            }
        } else {
            m_rows->playlist = pdbPlaylistAt(m_rows->writer, path);
            if (!m_rows->playlist && create && path.find('/') == std::string::npos) {  // path-ok: a name with a slash is not made, never cut
                m_rows->playlist = m_rows->writer.createPlaylist(0, path, false);
            }
        }
    } catch (const std::exception &e) {
        return e.what();
    }
    return m_rows->playlist ? std::string() : "export.pdb has no playlist \"" + path + "\"";
}

std::string ImportRehearsal::place(int toIndex)
{
    if (!m_rows || !m_rows->playlist || m_rows->entered.empty()) {
        return {};
    }
    try {
        const auto order =
            orderWithRunAt(m_rows->writer.playlistTrackIds(*m_rows->playlist), m_rows->entered, toIndex);
        if (!order) {
            return "export.pdb's playlist does not hold each of the tracks once";
        }
        // The save may have written the entries to the stick by then, and
        // needs room for all of them again.
        m_rows->writer.requireRoomForPlaylist(*m_rows->playlist);
        (void)m_rows->writer.reorderPlaylist(*m_rows->playlist, *order);
    } catch (const std::exception &e) {
        return e.what();
    }
    return {};
}

std::string ImportTrackChange::rowRefusal(const domain::ImportedTrack &track, const QStringList &libraries,
                                          std::uint64_t fileSizeBytes, bool withAnalysisFile)
{
    if (libraries.contains(QStringLiteral("rekordbox"))) {
        auto row = deviceLibraryRow(track, fileSizeBytes);
        if (withAnalysisFile) {
            row.analyzePath = "/PIONEER/USBANLZ/P000/00000000/ANLZ0000.DAT";
        }
        const std::string refusal = infrastructure::rekordbox::PdbRowWriter::newTrackRefusal(row);
        if (!refusal.empty()) {
            return refusal;
        }
    }
    if (libraries.contains(QStringLiteral("onelibrary"))) {
        // The file's place is all the check reads of the path.
        const std::string refusal = infrastructure::onelibrary::OneLibraryCueWriter::newTrackRefusal(
            oneLibraryRow(track, track.stickPath, fileSizeBytes));
        if (!refusal.empty()) {
            return refusal;
        }
    }
    return {};
}

ImportTrackChange::ImportTrackChange(std::string sourceFile, QString stickRoot, QString pioneerRoot, QString enginePath,
                                     domain::ImportedTrack track, QStringList libraries, int itemCountHint)
    : m_sourceFile(std::move(sourceFile)), m_stickRoot(std::move(stickRoot)), m_pioneerRoot(std::move(pioneerRoot)),
      m_enginePath(std::move(enginePath)), m_track(std::move(track)), m_libraries(std::move(libraries)),
      m_itemCountHint(itemCountHint), m_tagBpm(m_track.bpm)
{
    if (m_stickRoot.isEmpty() || m_sourceFile.empty()) {
        throw std::invalid_argument("ImportTrackChange: a source file and a stick are required");
    }
    // The one plain spelling, so the file cannot land beside the stick
    // and every library is given the same text for it.
    if (!domain::isPlainStickPath(m_track.stickPath)) {
        throw std::invalid_argument("ImportTrackChange: the track has no place on the stick");
    }
    for (const QString &library : m_libraries) {
        const bool known = library == QLatin1String("rekordbox") || library == QLatin1String("onelibrary")
                           || library == QLatin1String("engine");
        const bool hasRoot = library == QLatin1String("engine") ? !m_enginePath.isEmpty() : !m_pioneerRoot.isEmpty();
        if (!known || !hasRoot) {
            throw std::invalid_argument("ImportTrackChange: no library \"" + library.toStdString() + "\" to write");
        }
    }
    if (m_libraries.isEmpty()) {
        throw std::invalid_argument("ImportTrackChange: a file with no library to list it is not an import");
    }
}

QString ImportTrackChange::idFor(const std::string &stickPath)
{
    return QStringLiteral("addcue:import-track:") + QString::fromStdString(stickPath);
}

QString ImportTrackChange::unitKeyFor(const std::string &stickPath)
{
    return QStringLiteral("import-track:") + QString::fromStdString(stickPath);
}

QString ImportTrackChange::id() const
{
    return idFor(m_track.stickPath);
}

QString ImportTrackChange::description() const
{
    return QStringLiteral("Import \"%1\"").arg(subject());
}

QString ImportTrackChange::subject() const
{
    const QString title = QString::fromStdString(m_track.title);
    return m_track.artist.empty() ? title : title + QStringLiteral(", ") + QString::fromStdString(m_track.artist);
}

QString ImportTrackChange::unit() const
{
    return QStringLiteral("tracks");
}

QString ImportTrackChange::verb() const
{
    return QStringLiteral("imported");
}

QStringList ImportTrackChange::unitKeys() const
{
    return {id(), unitKeyFor(m_track.stickPath)};
}

QStringList ImportTrackChange::formatsTouched() const
{
    return m_libraries;
}

bool ImportTrackChange::sharesHeldWrites() const
{
    return true;
}

void ImportTrackChange::setAnalysis(std::shared_ptr<const ImportAnalysis> analysis)
{
    m_analysis = std::move(analysis);
    if (m_analysis && m_analysis->bpm > 0.0 && m_analysis->bpm < 1000.0) {
        m_track.bpm = m_analysis->bpm;
    }
    if (m_analysis && m_track.key.empty() && !m_analysis->key.empty()) {
        m_track.key = m_analysis->key;
        m_keyFromAnalysis = true;
    }
}

void ImportTrackChange::setStickSource(StickTrackSource source, std::optional<domain::ImportedTrack> asTagged)
{
    m_stickSource = std::move(source);
    m_asTagged = std::move(asTagged);
    noteStagedSource();
}

void ImportTrackChange::takeInPlace()
{
    m_inPlace = true;
    noteStagedSource();
}

void ImportTrackChange::noteStagedSource()
{
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(infrastructure::longPathSafe(pathFromUtf8(m_sourceFile)), ec);
    m_stagedSourceSize = ec ? std::nullopt : std::optional<std::uintmax_t>(size);
    m_stagedSourceMtime = fileMtimeUnixOf(m_sourceFile);
}

domain::ImportedTrack StickTrackSource::fieldsOver(domain::ImportedTrack track) const
{
    if (!title.empty()) {
        track.title = domain::storableText(title);
    }
    if (!artist.empty()) {
        track.artist = domain::storableText(artist);
    }
    if (!album.empty()) {
        track.album = domain::storableText(album);
    }
    if (!comment.empty()) {
        track.comment = domain::storableText(comment);
    }
    if (!key.empty()) {
        track.key = key;
    }
    if (bpm > 0.0 && bpm < 1000.0) {
        track.bpm = bpm;
    }
    return track;
}

bool StickSourceMoment::changed() const
{
    using infrastructure::UndoFingerprintVerdict;
    // A file that cannot be read or told about counts as changed: it is
    // read again, never taken for the one it was.
    return std::any_of(databases.begin(), databases.end(), [](const auto &one) {
        return infrastructure::compareUndoFingerprintWithFile(one.second, pathFromUtf8(one.first))
               != UndoFingerprintVerdict::Same;
    });
}

QString stickSourceUnreadable(const std::string &why)
{
    return QStringLiteral("The stick these tracks are copied from could not be read (%1), so nothing was written and "
                          "the export stays staged. Put that stick back or check it, then press Save again.")
        .arg(QString::fromStdString(why));
}

QString stickSourceReplaced(const QString &staged, const QString &now)
{
    if (staged.isEmpty() || now == staged) {
        return {};
    }
    if (!now.isEmpty()) {
        return stickSourceUnreadable("another stick is in its place");
    }
    return QStringLiteral("Seabass can no longer tell whether the stick these tracks are copied from is the one the "
                          "export was prepared from, so nothing was written and the export stays staged. Plug that "
                          "stick in again, or open it again if it is a folder, then press Save again. If Seabass "
                          "still cannot tell, discard these changes and export the playlist again.");
}

std::string analysisFilesStamp(const std::map<std::string, std::string> &files)
{
    std::string stamp;
    for (const auto &[extension, bytes] : files) {
        infrastructure::hashing::Sha256 sha;
        sha.update(bytes);
        stamp += extension + ":" + infrastructure::hashing::toHex(sha.finish()) + "\n";
    }
    return stamp;
}

domain::ImportedTrack withShorterComment(domain::ImportedTrack track, size_t characters)
{
    // Cut between two characters.
    const std::string &text = track.comment;
    size_t at = 0;
    for (size_t seen = 0; at < text.size() && seen < characters; ++seen) {
        ++at;
        while (at < text.size() && (static_cast<unsigned char>(text[at]) & 0xC0) == 0x80) {
            ++at;
        }
    }
    track.comment = domain::storableText(text.substr(0, at));
    return track;
}

std::optional<std::string> anlzPlaceOf(const std::string &datBytes)
{
    // PPTH holds the path as UTF-16 big-endian, ended by a zero; a file
    // may carry more zeros after it, which are padding, not part of the
    // name.
    // The section: its tag, the header's length, the section's, the
    // path's (its bytes and the NUL's), then the path.
    const size_t at = datBytes.find("PPTH");
    const auto u32 = [&](size_t offset) {
        std::uint32_t value = 0;
        for (size_t i = 0; i < 4; ++i) {
            value = (value << 8) | static_cast<unsigned char>(datBytes[offset + i]);
        }
        return value;
    };
    if (at == std::string::npos || datBytes.size() < at + 16) {
        return std::nullopt;
    }
    const std::uint32_t header = u32(at + 4);
    const std::uint32_t length = u32(at + 12);
    // Every subtraction below is guarded by the test before it: a broken
    // file may name a header or a path longer than the bytes it has.
    const size_t left = datBytes.size() - at;
    if (header < 16 || length < 2 || length % 2 != 0 || header > left || length > left - header) {
        return std::nullopt;
    }
    std::u16string units;
    units.reserve(length / 2);
    for (size_t i = 0; i < length; i += 2) {
        const auto high = static_cast<unsigned char>(datBytes[at + header + i]);
        const auto low = static_cast<unsigned char>(datBytes[at + header + i + 1]);
        units += static_cast<char16_t>((high << 8) | low);
    }
    // At least the terminating zero, then only zeros after the name.
    if (units.back() != u'\0') {
        return std::nullopt;
    }
    while (!units.empty() && units.back() == u'\0') {
        units.pop_back();
    }
    if (units.empty() || units.find(u'\0') != std::u16string::npos) {
        return std::nullopt;
    }
    return QString::fromUtf16(units.data(), static_cast<qsizetype>(units.size())).toStdString();
}

bool anlzNamesPlace(const std::string &datBytes, const std::string &stickPath)
{
    // The name is compared whole and case for case, both sides in
    // Unicode's composed form (NFC): a stick made on a Mac may spell an
    // accented letter decomposed in one place and composed in the other.
    // A path that is only the start of the one written does not pass.
    if (stickPath.empty()) {
        return false;
    }
    const std::optional<std::string> written = anlzPlaceOf(datBytes);
    if (!written) {
        return false;
    }
    return QString::fromStdString(*written).normalized(QString::NormalizationForm_C)
           == QString::fromStdString(stickPath).normalized(QString::NormalizationForm_C);
}

namespace
{
// Whether `place` ("/Contents/...") is a plain path below a stick's root:
// a leading slash, no empty part, no "." or "..", no backslash or colon
// (neither is a name's on FAT32 or exFAT, and either would read as a
// separator or a drive on Windows).
bool plainPlaceOnStick(const std::string &place)
{
    if (place.size() < 2 || place.front() != '/' || place.find_first_of("\\:") != std::string::npos) {
        return false;
    }
    size_t from = 1;
    while (from <= place.size()) {
        const size_t to = std::min(place.find('/', from), place.size());  // path-ok: a file's place on the stick
        const std::string part = place.substr(from, to - from);
        if (part.empty() || part == "." || part == "..") {
            return false;
        }
        from = to + 1;
    }
    return true;
}
}  // namespace

namespace
{
std::uint32_t bigEndian32(const std::string &bytes, size_t at)
{
    std::uint32_t value = 0;
    for (size_t i = 0; i < 4; ++i) {
        value = (value << 8) | static_cast<unsigned char>(bytes[at + i]);
    }
    return value;
}

// The first section `fourcc` of the analysis file `bytes`, with its
// header; empty where it has none or is no analysis file.
std::string anlzSection(const std::string &bytes, std::uint32_t fourcc)
{
    try {
        const infrastructure::rekordbox::AnlzFile file =
            infrastructure::rekordbox::AnlzFile::fromBytes(bytes, "an analysis file to copy");
        for (const infrastructure::rekordbox::AnlzRawSection &one : file.sections) {
            if (one.fourcc == fourcc) {
                return one.rawBytes;
            }
        }
    } catch (const std::exception &) {
    }
    return {};
}
}  // namespace

AnlzLength anlzLength(const std::map<std::string, std::string> &analysisFiles, double audioSeconds)
{
    constexpr std::uint32_t Pwv3 = 0x50575633;  // "PWV3"
    constexpr std::uint32_t Pqtz = 0x5051545a;  // "PQTZ"
    if (!(audioSeconds > 0.0)) {
        return AnlzLength::Unknown;
    }
    if (const auto ext = analysisFiles.find("EXT"); ext != analysisFiles.end()) {
        // fourcc, header length, section length, bytes per entry, entries.
        const std::string waveform = anlzSection(ext->second, Pwv3);
        if (waveform.size() >= 20 && bigEndian32(waveform, 12) == 1) {
            const double seconds = bigEndian32(waveform, 16) / 150.0;
            return std::abs(seconds - audioSeconds) > AnlzLengthToleranceSeconds ? AnlzLength::DoesNotFit
                                                                                  : AnlzLength::Fits;
        }
    }
    if (const auto dat = analysisFiles.find("DAT"); dat != analysisFiles.end()) {
        // fourcc, header length, section length, two words, beats; then
        // eight bytes a beat, its time in milliseconds the last four.
        const std::string grid = anlzSection(dat->second, Pqtz);
        if (grid.size() >= 24) {
            const std::uint32_t header = bigEndian32(grid, 4);
            const std::uint32_t beats = bigEndian32(grid, 20);
            if (beats > 0 && header >= 24 && header + std::uint64_t(beats) * 8 <= grid.size()) {
                const double last = bigEndian32(grid, header + (beats - 1) * 8 + 4) / 1000.0;
                return last > audioSeconds + AnlzLengthToleranceSeconds ? AnlzLength::DoesNotFit : AnlzLength::Fits;
            }
        }
    }
    return AnlzLength::Unknown;
}

AnlzOwner anlzOwner(const std::string &bytes, const std::string &stickPath, const std::string &stickRoot,
                    const std::string &analysisFile, const ListedPlaces *listed, AnlzLength length,
                    std::string *whyNotTold)
{
    const auto cannotTell = [whyNotTold](std::string why) {
        if (whyNotTold) {
            *whyNotTold = std::move(why);
        }
        return AnlzOwner::CannotTell;
    };
    const auto unreadAt = [](const std::string &place) {
        return "the stick could not be read at " + place + ". Check that the stick is in, then export the playlist again";
    };
    if (anlzNamesPlace(bytes, stickPath)) {
        return AnlzOwner::ThisPlace;
    }
    const std::optional<std::string> named = anlzPlaceOf(bytes);
    if (!named || !plainPlaceOnStick(*named) || !plainPlaceOnStick(stickPath) || stickRoot.empty()) {
        return AnlzOwner::AnotherFile;
    }
    // Rows of another track name these very files: whose they are, their
    // place no longer tells.
    if (listed != nullptr) {
        const auto sharing = listed->analysisFiles.find(application::normalizedPathKey(analysisFile));
        if (sharing != listed->analysisFiles.end() && sharing->second > 1) {
            return AnlzOwner::AnotherFile;
        }
    }
    const fs::path root = pathFromUtf8(stickRoot);
    const std::string there = pathToUtf8(root / pathFromUtf8(named->substr(1)));
    const std::string file = pathToUtf8(root / pathFromUtf8(stickPath.substr(1)));
    if (application::normalizedPathKey(*named) == application::normalizedPathKey(stickPath)) {
        // The same name spelled another way: the file's own old spelling,
        // unless that spelling opens a file of its own.
        infrastructure::paths::FolderNames folders;
        const std::optional<bool> same = infrastructure::paths::isRowOfFile(there, file, folders);
        if (!same) {
            return cannotTell(unreadAt(*named));
        }
        return *same ? AnlzOwner::FormerPlace : AnlzOwner::AnotherFile;
    }
    // Another name: the place the file had, where nothing is now and no
    // row names a file. Not known without the rows.
    if (listed == nullptr) {
        return cannotTell("the tracks the stick lists were not read. Export the playlist again");
    }
    if (listed->places.count(application::normalizedPathKey(*named)) > 0) {
        return AnlzOwner::AnotherFile;
    }
    // Where the file went missing, Library Health may have found another
    // version of the track: of another length, not the file analysed.
    if (length == AnlzLength::DoesNotFit) {
        return AnlzOwner::AnotherFile;
    }
    // A Mac lists a name it cannot open as not there (#477).
    if (const std::error_code trouble = infrastructure::nameTroubleAt(there)) {
        if (trouble == infrastructure::nameTroubleCode(infrastructure::NameTrouble::Unread)) {
            return cannotTell(unreadAt(*named));
        }
        return cannotTell("this computer cannot tell what is at " + *named
                          + ": a name there is spelled in a way it cannot open. Rename that file on a Windows or Linux "
                            "computer, then export the playlist again");
    }
    const infrastructure::Looked looked = infrastructure::lookAt(pathFromUtf8(there));
    if (looked.cannotTell()) {
        return cannotTell(unreadAt(*named));
    }
    return looked.notThere() ? AnlzOwner::FormerPlace : AnlzOwner::AnotherFile;
}

std::optional<std::string> withAnlzPlace(const std::string &bytes, const std::string &stickPath)
{
    constexpr std::uint32_t Ppth = 0x50505448;  // "PPTH"
    try {
        infrastructure::rekordbox::AnlzFile file =
            infrastructure::rekordbox::AnlzFile::fromBytes(bytes, "an analysis file to copy");
        const std::string section = infrastructure::rekordbox::anlzPathSection(stickPath);
        bool named = false;
        for (infrastructure::rekordbox::AnlzRawSection &one : file.sections) {
            if (one.fourcc == Ppth) {
                one.rawBytes = section;
                named = true;
            }
        }
        if (!named) {
            return std::nullopt;
        }
        std::string renamed = file.toBytes();
        // Read back as a player would: a whole file, naming that place.
        (void)infrastructure::rekordbox::AnlzFile::fromBytes(renamed, "an analysis file to copy");
        if (!anlzNamesPlace(renamed, stickPath)) {
            return std::nullopt;
        }
        return renamed;
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

std::string StickTrackSource::stickRoot() const
{
    if (pioneerRoot.empty()) {
        return {};
    }
    fs::path folder = pathFromUtf8(pioneerRoot);
    if (!folder.has_filename()) {
        folder = folder.parent_path();  // "/media/X/PIONEER/"
    }
    return pathToUtf8(folder.parent_path());
}

std::string ImportTrackChange::ledgerStickRoot() const
{
    return infrastructure::paths::normalStickRootForCatalogPath(
        (m_pioneerRoot.isEmpty() ? m_enginePath : m_pioneerRoot).toStdString());
}

std::string ImportTrackChange::destinationFile() const
{
    // stickPath starts with '/', which a path join would take for a root.
    // Its '/' separators made the platform's, so the file has one
    // spelling: on Windows a mixed "...\stick\Contents/Folder/x.flac" is
    // another string than the same path as the system spells it (#208).
    return pathToUtf8((pathFromUtf8(m_stickRoot.toStdString()) / pathFromUtf8(m_track.stickPath.substr(1))).make_preferred());
}

std::vector<BackupTarget> ImportTrackChange::filesToBackup(SaveContext &) const
{
    std::vector<BackupTarget> targets;
    if (m_libraries.contains(QStringLiteral("rekordbox"))) {
        targets.push_back({exportPdbUnder(m_pioneerRoot.toStdString()), Label});
    }
    if (m_libraries.contains(QStringLiteral("onelibrary"))) {
        targets.push_back(
            {infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(m_pioneerRoot.toStdString()), Label});
    }
    if (m_libraries.contains(QStringLiteral("engine"))) {
        targets.push_back({FormatWriteSession::databaseFileFor("engine", m_enginePath.toStdString()), Label});
    }
    // The audio file itself: absent now, so a failed save and Undo Last
    // Save both take it away again rather than leave a file no row names.
    // Only when nothing at all is there: apply() refuses a place that is
    // taken, and "remove it on restore" said of a place where an empty
    // folder sits would have the restore remove that folder (a folder is
    // no file to the backup, so it counts as absent).
    // A file taken in place is the person's own: never listed, not even
    // when it is missing by now, or a restore would remove it once it is
    // back (#494).
    std::error_code ec;
    const std::string destination = destinationFile();
    if (!m_inPlace && fs::symlink_status(infrastructure::longPathSafe(pathFromUtf8(destination)), ec).type() == fs::file_type::not_found) {
        BackupTarget audio{destination, Label};
        audio.removeOnRestoreIfAbsent = true;
        audio.onlyWhereFree = true;
        targets.push_back(std::move(audio));
    }
    // The analysis ledger, which the save adds this track to.
    if (m_analysis && m_analysis->provenance) {
        if (auto ledger = analysisLedgerBackupTarget(ledgerStickRoot(), Label)) {
            targets.push_back(*ledger);
        }
    }
    return targets;
}

QString ImportTrackChange::sourceName() const
{
    return pathToQString(pathFromUtf8(m_sourceFile).filename());
}

QStringList ImportTrackChange::sourcePaths() const
{
    QStringList paths;
    const auto add = [&paths](const std::string &path) {
        if (!path.empty()) {
            paths.append(pathToQString(pathFromUtf8(path)));
        }
    };
    if (!m_inPlace) {
        add(m_sourceFile);
    }
    if (m_stickSource) {
        add(m_stickSource->pioneerRoot);
        add(m_stickSource->analysisFile);
        add(m_stickSource->artworkFile);
        add(m_stickSource->engineLibraryDir);
    }
    return paths;
}

QStringList ImportTrackChange::libraryReadPaths() const
{
    // Only a track exported from another stick reads that stick's
    // library; an import of files reads their audio and tags alone.
    if (!m_stickSource) {
        return {};
    }
    QStringList paths;
    for (const std::string *path : {&m_stickSource->pioneerRoot, &m_stickSource->analysisFile,
                                    &m_stickSource->artworkFile, &m_stickSource->engineLibraryDir}) {
        if (!path->empty()) {
            paths.append(pathToQString(pathFromUtf8(*path)));
        }
    }
    return paths;
}

namespace
{
// Why a track is not imported now: a restore is replacing the stick it is
// copied from (#342), whose files would be read half rewritten. Asked
// before anything is read from there, and again before the copy; the
// session refuses the whole save up front with the same reason
// (LibraryEditSession::saveRefusal), this is for a restore that began
// since.
QString sourceBeingRestored(const QStringList &sources, const QString &subject)
{
    for (const QString &path : sources) {
        const auto job = infrastructure::StickJobGate::instance().jobAt(pathFromQString(path));
        if (job && job->readsRefused && job->purpose == "clone") {
            return QStringLiteral("Seabass is copying a library onto the stick %1 is copied from right now, so "
                                  "nothing is read from it. Nothing was imported. Your changes stay staged; press "
                                  "Save when that copy is done.")
                .arg(subject);
        }
        if (infrastructure::StickJobGate::instance().readsRefused(pathFromQString(path))) {
            return QStringLiteral("Seabass is restoring a backup to the stick %1 is copied from right now, so "
                                  "nothing is read from it. Nothing was imported. Your changes stay staged; press "
                                  "Save when the restore is done.")
                .arg(subject);
        }
    }
    return {};
}

// The other stick of an export as this save finds it, looked at once for
// all its tracks (StickSourceMoment).
struct SourceNow
{
    // Read again, as something there changed: every track is taken from it.
    std::optional<StickSourceMoment::Tracks> tracks;
    // Why nothing can be taken from it at all, in words for the person.
    QString refusal;
    // The imports of this save from there, and those left out so far.
    int imports = 0;
    int leftOut = 0;
    void askWhichStick(const StickSourceMoment &moment, const SaveContext &ctx)
    {
        if (moment.stick.strongId.isEmpty()) {
            return;
        }
        if (const std::optional<QString> now = ctx.stickIdentityAt(moment.stick.root)) {
            refusal = stickSourceReplaced(moment.stick.strongId, *now);
        }
    }
    // Whether the last save to that stick never finished, by its note there:
    // of a save by an earlier run of Seabass no session may know. As a
    // session takes the note up (LibraryEditSession::adoptInterruptedSave()):
    // with no record left Undo Last Save is not offered, so nothing is
    // refused for good.
    void askWhetherWhole(const StickSourceMoment &moment, const SaveContext &ctx)
    {
        const std::string root = moment.stick.root.toStdString();
        if (root.empty() || root == ctx.stickRoot()) {
            return;
        }
        const std::string backups = infrastructure::backup::backupDirForStickRoot(root);
        const auto note = infrastructure::backup::readInterruptedSaveNote(backups);
        // A stick that will not say whether it is there is asked no less.
        if (note.readFailed && !infrastructure::lookAt(pathFromUtf8(root)).notThere()) {
            refusal = QStringLiteral("Seabass could not read whether the last save to the stick these tracks are copied "
                                     "from finished. Nothing was written and the export stays staged: try again, and if "
                                     "it stays like this, check that stick.");
            return;
        }
        const infrastructure::backup::FilesystemBackupStore store(backups);
        if (std::any_of(note.ids.begin(), note.ids.end(), [&](const auto &id) { return store.isRestorable(id); })) {
            refusal = QStringLiteral("The last save to the stick these tracks are copied from did not finish, so its "
                                     "library may be half written. Nothing was written and the export stays staged: "
                                     "open that stick, press Undo Last Save there, then press Save again.");
        }
    }
    void readAgain(const StickSourceMoment &moment, SaveContext &ctx, const application::CancellationToken &cancel)
    {
        ctx.log().record(std::string(Label) + ": the stick the tracks are copied from changed since the export was "
                         "prepared; its cue points and details are read again");
        tracks = moment.readAgain(cancel);
        if (!tracks->error.empty()) {
            refusal = stickSourceUnreadable(tracks->error);
        }
    }
};

SourceNow &sourceNow(SaveContext &ctx, const StickSourceMoment &moment)
{
    const std::string key = "stick-source-now:" + std::to_string(reinterpret_cast<std::uintptr_t>(&moment));
    return ctx.sharedForWholeSave<SourceNow>(key, [&] {
        auto now = std::make_unique<SourceNow>();
        // Compared once, at the start: nothing else writes to a stick while
        // Seabass does, and holdLibraryReads() keeps Seabass's own saves
        // of that stick out until this one is over. The stick itself is
        // asked for here and not only as Save is pressed: the save may
        // have waited for its own stick since.
        now->askWhichStick(moment, ctx);
        if (now->refusal.isEmpty()) {
            now->askWhetherWhole(moment, ctx);
        }
        if (now->refusal.isEmpty() && moment.changed()) {
            now->readAgain(moment, ctx, ctx.cancel());
        }
        return now;
    });
}

// Said once, by the read a cancel ended.
void noteCancelledRead(SaveContext &ctx)
{
    ctx.addSummaryNote(QStringLiteral("You pressed Cancel while Seabass read the stick the tracks come from once more, "
                                      "as it had changed. The tracks not copied yet are still staged: press Save to go "
                                      "on with them, or discard them."));
}

constexpr const char *LeftOutKey = "track-import-left-out";

// The analysis files of a track on another stick as they were read and
// checked (anlzOwner()), by their extension ("DAT", "EXT", "2EX"): what
// the grid and the waveforms are taken from, rather than the files there
// read once more, by then perhaps another track's (#342).
class KeptAnlzFiles : public infrastructure::rekordbox::AnlzByteSource
{
public:
    explicit KeptAnlzFiles(const std::map<std::string, std::string> &files) : m_files(files) {}
    std::optional<std::string> read(const std::string &relativePath, bool *damaged) override
    {
        if (damaged != nullptr) {
            *damaged = false;
        }
        const std::size_t dot = relativePath.rfind('.');
        if (dot == std::string::npos) {
            return std::nullopt;
        }
        std::string extension = relativePath.substr(dot + 1);
        std::transform(extension.begin(), extension.end(), extension.begin(),
                       [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        const auto it = m_files.find(extension);
        return it == m_files.end() ? std::nullopt : std::optional<std::string>(it->second);
    }

private:
    const std::map<std::string, std::string> &m_files;
};

// The cues the import's own analysis files hold, the .DAT's and the .EXT's
// lists together as a player reads them (readAnalysisFileCues()): what a
// player's cues are held against and written beside (#550). Nothing where
// that cannot be told: no .EXT, or a list that does not decode.
std::optional<std::vector<domain::CuePoint>> ownCuesOf(const std::map<std::string, std::string> &files)
{
    try {
        KeptAnlzFiles source(files);
        return infrastructure::rekordbox::readAnalysisFileCues(source, "/PIONEER/USBANLZ/P000/00000000/ANLZ0000.DAT");
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

// The analysis files a row of exportLibrary.db names, by
// application::normalizedPathKey(), for an import that does not write
// OneLibrary (#550): read once a save, from a copy. `readable` false when
// the database is there and could not be read: then no file can be known
// to be named by none.
struct OneLibraryNamedFiles
{
    std::unordered_set<std::string> keys;
    bool readable = true;
};

// rekordboxAnalysisAt() over those files.
application::RekordboxAnalysis rekordboxAnalysisOfKept(const std::map<std::string, std::string> &files,
                                                       const std::string &analyzePath,
                                                       const application::BeatGridCopyItem &item)
{
    KeptAnlzFiles source(files);
    application::RekordboxAnalysis analysis;
    analysis.beats = infrastructure::rekordbox::readTrackAnalysis(source, analyzePath).beats;
    const auto sections = infrastructure::rekordbox::readWaveformSections(source, analyzePath);
    analysis.threeBandPreview = sections.threeBandPreview;
    analysis.colourPreview = sections.colourPreview;
    analysis.scrollEntries = sections.scrollEntries;
    infrastructure::local::detail::addKeyAndTempo(analysis, item);
    return analysis;
}

// Whether an Engine row's path (`rowPath`, relative to `engineLibraryDir`
// as Engine keeps it, or absolute) is the file `file`.
bool engineRowIsFile(const std::string &rowPath, const std::string &engineLibraryDir, const std::string &file)
{
    if (rowPath.empty()) {
        return false;
    }
    const fs::path resolved = (pathFromUtf8(engineLibraryDir) / pathFromUtf8(rowPath)).lexically_normal();
    if (application::samePath(pathToUtf8(resolved), pathToUtf8(pathFromUtf8(file).lexically_normal()))) {
        // Not the row of another file of almost the same name (#479).
        infrastructure::paths::FolderNames folders;
        return infrastructure::paths::isRowOfFile(pathToUtf8(resolved), file, folders) == std::optional<bool>(true);
    }
    // Spelled apart, one file all the same: a symlinked or bind-mounted
    // folder on one side. Asked of the files themselves, never an error.
    std::error_code ec;
    return fs::equivalent(infrastructure::longPathSafe(resolved), infrastructure::longPathSafe(pathFromUtf8(file)), ec)
           && !ec;
}
}  // namespace

QString ImportTrackChange::refusalBeforeSave(SaveContext &ctx)
{
    if (!m_stickSource || !m_stickSource->moment) {
        return {};
    }
    // While a restore replaces that stick nothing is read there: said so,
    // not as a stick that cannot be read.
    if (const QString restoring = sourceBeingRestored(sourcePaths(), subject()); !restoring.isEmpty()) {
        return restoring;
    }
    try {
        SourceNow &now = sourceNow(ctx, *m_stickSource->moment);
        ++now.imports;
        return now.refusal;
    } catch (const application::OperationCancelled &) {
        noteCancelledRead(ctx);
        return {};  // the loop asks for a cancel next
    } catch (const std::exception &e) {
        return stickSourceUnreadable(e.what());
    }
}

bool ImportTrackChange::leftOut(SaveContext &ctx, const std::string &file)
{
    const auto *files = ctx.sharedForWholeSaveIfPresent<std::set<std::string>>(LeftOutKey);
    return files != nullptr && files->count(file) > 0;
}

ChangeOutcome ImportTrackChange::apply(SaveContext &ctx)
{
    ChangeOutcome outcome;
    try {
        outcome = applyToStick(ctx);
    } catch (const std::exception &e) {
        outcome = ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    if (!outcome.ok) {
        outcome.error = QString::fromStdString(withNameOnly(outcome.error.toStdString(), m_sourceFile));
    }
    return outcome;
}

std::vector<std::string> ImportTrackChange::genresWritten() const
{
    if (m_deviceLibraryId == 0 && m_oneLibraryId < 0 && m_engineId < 0) {
        return {};
    }
    return {destinationFile()};
}

ChangeOutcome ImportTrackChange::applyToStick(SaveContext &ctx)
{
    m_deviceLibraryId = 0;
    m_oneLibraryId = -1;
    m_engineId = -1;
    const std::string destination = destinationFile();
    // Taken in place, the file is read by the name the libraries get.
    const std::string source = m_inPlace ? destination : m_sourceFile;
    const std::string pioneer = m_pioneerRoot.toStdString();
    const bool toDeviceLibrary = m_libraries.contains(QStringLiteral("rekordbox"));
    const bool toOneLibrary = m_libraries.contains(QStringLiteral("onelibrary"));
    const bool toEngine = m_libraries.contains(QStringLiteral("engine"));

    // Everything that can be known before the copy is asked before it. A
    // change that fails takes the whole save back, every track imported
    // before it included, so a refusal has to come while nothing is
    // written, not after the file is on the stick.
    std::error_code ec;
    if (const QString restoring = sourceBeingRestored(sourcePaths(), subject()); !restoring.isEmpty()) {
        return ChangeOutcome::failure(restoring);
    }
    // A track of another stick: what that stick says of it now where it
    // changed since the export was prepared, else as staged (#371).
    std::optional<StickTrackSource> stickSource = m_stickSource;
    domain::ImportedTrack track = m_track;
    CoverReader coverReader = m_coverReader;
    const std::shared_ptr<const StickSourceMoment> moment = stickSource ? stickSource->moment : nullptr;
    // The track stays out and the others go on, unless its reason is the
    // whole stick, gone during the save. Before anything of it is written.
    const auto leaveOut = [&](const QString &why) {
        for (const auto &[file, print] : moment->databases) {
            std::error_code there;
            if (print.present && !infrastructure::existsAsWindowsSaysIt(infrastructure::longPathSafe(pathFromUtf8(file)), there)) {
                return ChangeOutcome::failure(stickSourceUnreadable(pathToUtf8(pathFromUtf8(file).filename()) + " is not there"));
            }
        }
        // Every one of them, and no track of the target's going in: no save
        // that leaves an empty playlist (#513). The loop takes back what it
        // wrote so far, and all stays staged. The texts claim nothing about
        // what the target has: it may have the playlist in some libraries,
        // with tracks of its own, or from a save cancelled after a track.
        // Refused too, on purpose, where the target has the playlist in
        // every library and nothing would be written: the export did not
        // happen, and a save that says so is what the person needs to see.
        SourceNow &now = sourceNow(ctx, *moment);
        if (++now.leftOut == now.imports && !moment->othersOnTarget) {
            const QString playlist = QString::fromStdString(moment->playlist);
            if (moment->makesPlaylist && !playlist.isEmpty()) {
                return ChangeOutcome::failure(
                    QStringLiteral("Nothing was exported, so that no empty playlist \"%1\" is left on the stick: none "
                                   "of the tracks still to be copied can be read from the stick they come from. %2, "
                                   "for one, because %3. Check that stick, then discard these changes and export the "
                                   "playlist again.")
                        .arg(playlist, subject(), why));
            }
            return ChangeOutcome::failure(
                QStringLiteral("Nothing was exported, as none of the tracks still to be copied can be read from the "
                               "stick they come from: %1, for one, because %2. Check that stick, then discard these "
                               "changes and export the playlist again.")
                    .arg(subject(), why));
        }
        ctx.sharedForWholeSave<std::set<std::string>>(LeftOutKey, [] { return std::make_unique<std::set<std::string>>(); })
            .insert(destination);
        const QString note = QStringLiteral("%1 was not exported: %2. The other tracks go on without it. To have it on "
                                            "this stick too, check it on the stick it comes from, then export the "
                                            "playlist again.")
                                 .arg(subject(), why);
        ctx.addSummaryNote(note);
        ctx.log().record(std::string(Label) + ": " + note.toStdString());
        return ChangeOutcome::leaveAlone();
    };
    // Takes the track from the second read; false when it is gone there.
    const auto takeFromSecondRead = [&](const StickSourceMoment::Tracks &tracks) {
        const auto found = tracks.byFile.find(application::normalizedPathKey(source));
        if (found == tracks.byFile.end()) {
            return false;
        }
        std::vector<std::string> spellings;
        for (const auto &entry : found->second) {
            spellings.push_back(entry.first);
        }
        const auto named = application::spellingNamed(spellings, source);
        if (!named) {
            return false;
        }
        stickSource = found->second[*named].second;
        track = stickSource->fieldsOver(m_asTagged.value_or(m_track));
        coverReader = moment->coverReader;
        if (!stickSource->artworkFile.empty() && moment->pictureReader) {
            coverReader = [&moment, &stickSource](const std::string &) {
                return moment->pictureReader(stickSource->artworkFile);
            };
        }
        return true;
    };
    const QString goneThere = QStringLiteral("it is no longer in a library of the stick it comes from");
    if (moment) {
        const SourceNow &now = sourceNow(ctx, *moment);
        if (!now.refusal.isEmpty()) {
            return ChangeOutcome::failure(now.refusal);
        }
        if (now.tracks && !takeFromSecondRead(*now.tracks)) {
            return leaveOut(goneThere);
        }
        std::error_code there;
        const fs::path file = infrastructure::longPathSafe(pathFromUtf8(source));
        if (!infrastructure::existsAsWindowsSaysIt(file, there)) {
            return leaveOut(there ? QStringLiteral("its file on the stick it comes from cannot be read")
                                  : QStringLiteral("its file is no longer on the stick it comes from"));
        }
        if (!fs::is_regular_file(file, there) || !std::ifstream(file, std::ios::binary)) {
            return leaveOut(QStringLiteral("its file on the stick it comes from cannot be read"));
        }
    }
    // A track of another stick is still the file it was staged as: the
    // cues and fields staged with it were read for that file, and would
    // go with another one (a restore of that stick since, #342). Its time
    // to within 2 seconds (FAT), or exactly an hour off (a Windows FAT
    // volume across a summer-time switch).
    if (stickSource) {
        std::error_code sizeError;
        const std::uintmax_t nowSize = fs::file_size(infrastructure::longPathSafe(pathFromUtf8(source)), sizeError);
        const std::optional<std::int64_t> nowMtime = fileMtimeUnixOf(source);
        const std::int64_t apart = !nowMtime || !m_stagedSourceMtime ? 0
            : *nowMtime > *m_stagedSourceMtime ? *nowMtime - *m_stagedSourceMtime
                                               : *m_stagedSourceMtime - *nowMtime;
        // Not read when the export was prepared (#415): nothing to hold the
        // file against, which is not the same as unchanged.
        const bool notRead = !m_stagedSourceSize || !m_stagedSourceMtime;
        if (notRead || sizeError || nowSize != *m_stagedSourceSize || !nowMtime || (apart > 2 && apart != 3600)) {
            // The other stick by its folder's name, as it is mounted; a
            // drive root (Windows) has none.
            const std::string &library =
                !stickSource->pioneerRoot.empty() ? stickSource->pioneerRoot : stickSource->engineLibraryDir;
            QString stick = library.empty()
                ? QString()
                : pathToQString(pathFromUtf8(library).lexically_normal().parent_path().filename());
            if (stick.isEmpty()) {
                stick = QStringLiteral("the other stick");
            }
            if (notRead) {
                return ChangeOutcome::failure(
                    QStringLiteral("%1 was not exported: its file on %2 could not be read when the export was "
                                   "prepared, so the cue points and details read for it cannot be checked. Nothing was "
                                   "written. Discard these changes and export the playlist again.")
                        .arg(subject(), stick));
            }
            return ChangeOutcome::failure(
                QStringLiteral("%1 was not exported: its file on %2 changed after the export was prepared (a restore "
                               "or another program replaced it), so the cue points and details read for it may "
                               "belong to the old file. Nothing was written. Discard these changes and export the "
                               "playlist again.")
                    .arg(subject(), stick));
        }
    }
    // A file copied ahead (setCopiedAhead) is taken only as what it was
    // when it was copied: for this destination, flushed to the device,
    // and still those bytes. Its size and time are then the ones the
    // source had when copyFileVerified copied it: the analysis is compared
    // with them, not with the computer's file, which may have changed
    // since. A copy that is not all of that
    // is dropped, said in the log and removed, and the track is copied
    // from the computer as if there had been none: one bad copy ahead
    // does not cost the whole save. A copy made for another place is
    // dropped but left where it is: it may be another track's.
    std::optional<std::string> waiting;
    // The source is still the file the copy ahead was made from: its size,
    // and its time to within 2 seconds (FAT keeps two).
    const auto stickSourceUnchangedSince = [&](const infrastructure::track_import::CopiedAhead &ahead) {
        std::error_code sizeError;
        const std::uintmax_t nowSize = fs::file_size(infrastructure::longPathSafe(pathFromUtf8(source)), sizeError);
        const std::optional<std::int64_t> nowMtime = fileMtimeUnixOf(source);
        const std::int64_t thenMtime = infrastructure::stick_backup::toUnixSeconds(ahead.sourceModified);
        if (sizeError || nowSize != ahead.bytes || !nowMtime) {
            return false;
        }
        // Or exactly an hour apart: a FAT volume's times on Windows are
        // local time and move by an hour across a summer-time switch, as
        // isTheFileAnalysed below allows too.
        const std::int64_t apart = *nowMtime > thenMtime ? *nowMtime - thenMtime : thenMtime - *nowMtime;
        return apart <= 2 || apart == 3600;
    };
    if (m_copiedAhead) {
        const infrastructure::track_import::CopiedAhead &ahead = *m_copiedAhead;
        std::string unusable;
        const bool elsewhere = pathFromUtf8(destination).lexically_normal() != ahead.destination.lexically_normal();
        if (elsewhere) {
            unusable = "it was made for another place";
        } else if (!ahead.flushed) {
            unusable = "it was not written out to the stick";
        } else if (stickSource && !stickSourceUnchangedSince(ahead)) {
            // A track of another stick is read there now, its analysis
            // and its rows: the file is taken as it is now too, or they
            // could be another file's (a restore of that stick, #342).
            unusable = "its file on the other stick changed or went since";
        } else {
            unusable = infrastructure::track_import::fileMatches(ahead.waiting, ahead.bytes, ahead.sha256);
        }
        if (unusable.empty()) {
            waiting = pathToUtf8(ahead.waiting);
        } else if (!elsewhere) {
            std::error_code removeError;
            const fs::file_status status = fs::symlink_status(infrastructure::longPathSafe(ahead.waiting), removeError);
            // Only a file under a waiting name: never one a library names.
            if (!removeError && fs::is_regular_file(status)
                && pathToUtf8(ahead.waiting.filename()).ends_with(infrastructure::track_import::ImportVerifiedSuffix)) {
                fs::remove(infrastructure::longPathSafe(ahead.waiting), removeError);
            }
        }
        if (!unusable.empty()) {
            ctx.log().record(std::string(Label) + ": " + m_track.stickPath + ": the copy made ahead of the save is not used ("
                             + unusable + "); copied from the computer instead");
        }
    }
    const std::uintmax_t sourceSize =
        waiting ? m_copiedAhead->bytes : fs::file_size(infrastructure::longPathSafe(pathFromUtf8(source)), ec);
    // Windows gives a folder a size of 0 without an error.
    if (ec || (!waiting && !infrastructure::lookAt(pathFromUtf8(source)).isFile())) {
        return ChangeOutcome::failure(QStringLiteral("%1 is not a file that can be read. Nothing was imported.").arg(sourceName()));
    }
    // Taken in place: the tags read, the tempo and the key are of the file
    // as it was then. Another one there by now, or the same with other
    // tags, would get rows that are not its own, for good. To within 2
    // seconds, or an hour, as below.
    if (m_inPlace) {
        const std::optional<std::int64_t> now = fileMtimeUnixOf(source);
        if (!now || !m_stagedSourceMtime || !m_stagedSourceSize) {
            return ChangeOutcome::failure(
                QStringLiteral("%1 was not imported: it could not be checked whether its file on the stick changed after "
                               "you added it. Nothing was written. Take this track back, then drag it from the stick again.")
                    .arg(subject()));
        }
        const std::int64_t apart = std::abs(*now - *m_stagedSourceMtime);
        if (m_stagedSourceSize != sourceSize || (apart > 2 && apart != 3600)) {
            return ChangeOutcome::failure(
                QStringLiteral("%1 was not imported: its file on the stick changed after you added it, so the details "
                               "read then may be wrong for it now. Nothing was written. Take this track back, then drag "
                               "it from the stick again.")
                    .arg(subject()));
        }
    }
    // The analysis is of the file as it was when it was staged. A file
    // replaced on the computer since then (another size or another time)
    // is imported as a file nobody analysed: no grid, no waveform, its
    // tempo and key from its tags alone, and no entry in the ledger. So is
    // one whose analysis has no provenance: analyseForImport() gives none
    // when the file changed while it was read, and an analysis that cannot
    // say which file it is of is not taken for this one.
    //
    // The times are compared to within 2 seconds, since FAT keeps a file's
    // time to two seconds. A difference of exactly one hour with the same
    // size is the same file: on Windows a FAT volume's times are local
    // time, and they move by an hour across a switch to or from summer
    // time.
    std::shared_ptr<const ImportAnalysis> analysis = m_analysis;
    bool keyFromAnalysis = m_keyFromAnalysis;
    // A copy made ahead carries the time its source had: the copy's own
    // time is the source's only when the stick took it.
    const std::optional<std::int64_t> sourceMtime = waiting
        ? std::optional<std::int64_t>(infrastructure::stick_backup::toUnixSeconds(m_copiedAhead->sourceModified))
        : fileMtimeUnixOf(source);
    if (waiting) {
        std::error_code sizeError;
        const std::uintmax_t nowSize = fs::file_size(infrastructure::longPathSafe(pathFromUtf8(source)), sizeError);
        const std::optional<std::int64_t> nowMtime = fileMtimeUnixOf(source);
        // To within 2 seconds: the copy's time is kept to two on FAT.
        const bool sameTime = nowMtime && sourceMtime
                              && (*nowMtime > *sourceMtime ? *nowMtime - *sourceMtime : *sourceMtime - *nowMtime) <= 2;
        if (sizeError || nowSize != sourceSize || !sameTime) {
            ctx.log().record(std::string(Label) + ": " + m_track.stickPath
                             + ": the file on the computer changed or went after it was copied to the stick; the "
                               "copy made then is imported");
        }
    }
    const auto isTheFileAnalysed = [&](const ImportAnalysis::Provenance &analysed) {
        if (sourceSize != analysed.fileSize || !sourceMtime) {
            return false;
        }
        const std::int64_t apart =
            *sourceMtime > analysed.fileMtimeUnix ? *sourceMtime - analysed.fileMtimeUnix : analysed.fileMtimeUnix - *sourceMtime;
        return apart <= 2 || apart == 3600;
    };
    if (analysis && !analysis->provenance) {
        ctx.log().record(std::string(Label) + ": " + m_track.stickPath
                         + " is imported without its analysis: the analysis does not say which file it is of (the "
                           "file changed while it was read), so no beat grid and no waveform, its tempo and key only as "
                           "its tags give them");
        analysis.reset();
    } else if (analysis && !isTheFileAnalysed(*analysis->provenance)) {
        const ImportAnalysis::Provenance &analysed = *analysis->provenance;
        ctx.log().record(std::string(Label) + ": " + m_track.stickPath
                         + " is not recorded in the analysis ledger: the file copied (" + std::to_string(sourceSize)
                         + " bytes, last changed at " + (sourceMtime ? std::to_string(*sourceMtime) : std::string("an unknown time"))
                         + ") is not the one analysed (" + std::to_string(analysed.fileSize) + " bytes, last changed at "
                         + std::to_string(analysed.fileMtimeUnix)
                         + "). It was replaced on the computer after its analysis, so it is imported without that "
                           "analysis: no beat grid and no waveform, its tempo and key only as its tags give them");
        analysis.reset();
    }
    if (!analysis && m_analysis) {
        track.bpm = m_tagBpm;
        if (keyFromAnalysis) {
            track.key.clear();
            keyFromAnalysis = false;
        }
    }
    // Never over a file that is there (the copy would refuse too, after
    // the libraries were opened).
    if (!m_inPlace && fs::symlink_status(infrastructure::longPathSafe(pathFromUtf8(destination)), ec).type() != fs::file_type::not_found) {
        return ChangeOutcome::failure(
            QStringLiteral("%1 is on the stick already; not replaced. Nothing was imported.")
                .arg(QString::fromStdString(track.stickPath)));
    }
    // There, and this Mac cannot open it, or it cannot tell (#477).
    if (const std::error_code trouble = m_inPlace ? std::error_code() : infrastructure::nameTroubleAt(destination)) {
        return ChangeOutcome::failure(QStringLiteral("%1 may be on the stick already: %2. Nothing was imported.")
                                          .arg(QString::fromStdString(track.stickPath),
                                               QString::fromStdString(trouble.message())));
    }
    // The libraries named are the libraries the stick has: one written
    // and another left out would have them disagree about the track.
    const bool hasDeviceLibrary = !pioneer.empty() && fs::is_regular_file(pathFromUtf8(exportPdbUnder(pioneer)), ec);
    const bool hasOneLibrary = !pioneer.empty() && infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneer);
    const bool hasEngine =
        !m_enginePath.isEmpty()
        && fs::is_regular_file(pathFromUtf8(FormatWriteSession::databaseFileFor("engine", m_enginePath.toStdString())), ec);
    if (hasDeviceLibrary != toDeviceLibrary || hasOneLibrary != toOneLibrary || hasEngine != toEngine) {
        return ChangeOutcome::failure(
            QStringLiteral("The libraries on the stick are not the ones this import was planned for (%1). Nothing was "
                           "imported.")
                .arg(m_libraries.join(QStringLiteral(", "))));
    }

    // A track from another stick: its analysis files there, read now
    // (read only; nothing is written to that stick). The files name the
    // track's place, which is the place it gets here, so they are copied
    // as they are; files naming the place its file had before are copied
    // naming the place it has now, and files of another file are refused
    // (anlzOwner()).
    std::optional<infrastructure::local::BackedUpAnalysis> stickAnlz;
    std::string error;
    std::vector<std::string> leftOut;
    const auto readAnalysisFiles = [&] {
        error.clear();
        leftOut.clear();
        stickAnlz.reset();
        if (stickSource->analysisFile.empty()) {
            return;
        }
        stickAnlz = infrastructure::local::readAnlzAnalysisForBackup(
            pathFromUtf8(stickSource->pioneerRoot), infrastructure::local::AnalysisLibraryRekordbox,
            stickSource->analysisFile, sourceSize, &error, true, &leftOut);
    };
    if (stickSource) {
        readAnalysisFiles();
        // Not the files the staged cues were read from (a player keeps
        // cues in them without touching a database): the rows once more,
        // and what they name, all of one moment.
        if (moment && !sourceNow(ctx, *moment).tracks
            && (!error.empty()
                || analysisFilesStamp(stickAnlz ? stickAnlz->anlzFiles : std::map<std::string, std::string>())
                       != stickSource->analysisStamp)) {
            SourceNow &now = sourceNow(ctx, *moment);
            now.askWhichStick(*moment, ctx);
            if (now.refusal.isEmpty()) {
                // Nothing of the track is written yet, so a cancel stops
                // here; not where the playlist made for it is, which would
                // stay empty.
                try {
                    now.readAgain(*moment, ctx, ctx.unitBegun() ? application::CancellationToken::none() : ctx.cancel());
                } catch (const application::OperationCancelled &) {
                    noteCancelledRead(ctx);
                    return ChangeOutcome::cancel();
                }
            }
            if (!now.refusal.isEmpty()) {
                return ChangeOutcome::failure(now.refusal);
            }
            if (!takeFromSecondRead(*now.tracks)) {
                return leaveOut(goneThere);
            }
            readAnalysisFiles();
        }
    }
    if (stickSource && !stickSource->analysisFile.empty()) {
        if (!error.empty() && moment) {
            return leaveOut(QStringLiteral("its analysis file on the stick it comes from cannot be read"));
        }
        if (!error.empty()) {
            return ChangeOutcome::failure(
                QStringLiteral("The analysis file of %1 on the other stick cannot be read (%2). Nothing was imported.")
                    .arg(QString::fromStdString(track.stickPath), QString::fromStdString(error)));
        }
        for (const std::string &file : leftOut) {
            ctx.log().record(std::string(Label) + ": " + track.stickPath + ": " + file
                             + " on the other stick cannot be read; copied without it");
        }
        if (!stickAnlz || !stickAnlz->anlzFiles.contains("DAT")) {
            ctx.log().record(std::string(Label) + ": " + track.stickPath
                             + ": the other stick names an analysis file it does not have; copied without one");
            stickAnlz.reset();
        } else {
            // Files naming the place the track's file had before Library
            // Health found it moved, or put its name's spelling right, are
            // its own: the copy names the place it has now (#509). The
            // other stick's files are not written.
            const std::string sourceRoot = stickSource->stickRoot();
            const AnlzLength length =
                anlzLength(stickAnlz->anlzFiles, track.durationIsEstimated ? 0.0 : track.durationSeconds);
            for (auto &[extension, bytes] : stickAnlz->anlzFiles) {
                std::string whyNotTold;
                const AnlzOwner owner = anlzOwner(bytes, track.stickPath, sourceRoot, stickSource->analysisFile,
                                                  stickSource->listed.get(), length, &whyNotTold);
                if (owner == AnlzOwner::ThisPlace) {
                    continue;
                }
                std::optional<std::string> renamed;
                if (owner == AnlzOwner::FormerPlace) {
                    renamed = withAnlzPlace(bytes, track.stickPath);
                }
                if (renamed) {
                    ctx.log().record(std::string(Label) + ": " + track.stickPath + ": its ." + extension
                                     + " on the other stick names the place " + anlzPlaceOf(bytes).value_or("?")
                                     + " the file had before; the copy names the place it has now");
                    bytes = std::move(*renamed);
                    continue;
                }
                if (owner == AnlzOwner::FormerPlace) {
                    if (moment) {
                        return leaveOut(QStringLiteral("its analysis file on the stick it comes from names the place "
                                                       "its file had before, and Seabass could not write the new one "
                                                       "into the copy. Analyse the track again, then export the "
                                                       "playlist again"));
                    }
                    return ChangeOutcome::failure(
                        QStringLiteral("The analysis file %1 on the other stick names the place %2 had before, and "
                                       "Seabass could not write the new one into the copy. Nothing was imported. "
                                       "Analyse the track again, then export the playlist again.")
                            .arg(QString::fromStdString(extension), QString::fromStdString(track.stickPath)));
                }
                if (owner == AnlzOwner::CannotTell) {
                    if (moment) {
                        return leaveOut(QStringLiteral("whether its analysis file on the stick it comes from is its own "
                                                       "could not be checked, because %1")
                                            .arg(QString::fromStdString(whyNotTold)));
                    }
                    return ChangeOutcome::failure(
                        QStringLiteral("Seabass could not check whether the analysis file %1 on the other stick is the "
                                       "one of %2, because %3. Nothing was imported.")
                            .arg(QString::fromStdString(extension), QString::fromStdString(track.stickPath),
                                 QString::fromStdString(whyNotTold)));
                }
                if (moment) {
                    return leaveOut(QStringLiteral("its analysis file on the stick it comes from is of another file. "
                                                   "Analyse the track again, then export the playlist again"));
                }
                return ChangeOutcome::failure(
                    QStringLiteral("The analysis file %1 on the other stick is not the one of %2. Nothing was "
                                   "imported. Analyse the track again, then export the playlist again.")
                        .arg(QString::fromStdString(extension), QString::fromStdString(track.stickPath)));
            }
        }
    }

    // Only an Engine row takes them, a stray cue in the first second left
    // out; rekordbox's come with its files.
    if (moment && toEngine && domain::anyCueAtAGuess(domain::withoutJunkCues(stickSource->cues))) {
        return leaveOut(QString::fromLatin1(CuesWithoutAPlace));
    }
    // Read again, a long comment is cut as it is when staged.
    if (moment && track.comment.size() > 250 && !rowRefusal(track, m_libraries, sourceSize, stickAnlz.has_value()).empty()) {
        track = withShorterComment(std::move(track));
    }
    infrastructure::rekordbox::PdbRowWriter::NewTrack pdbRow = deviceLibraryRow(track, sourceSize);
    infrastructure::onelibrary::OneLibraryCueWriter::NewTrack oneRow = oneLibraryRow(track, destination, sourceSize);
    if (const std::string refusal = rowRefusal(track, m_libraries, sourceSize, analysis || stickAnlz);
        !refusal.empty()) {
        if (moment) {
            return leaveOut(QString::fromStdString(refusal));
        }
        return ChangeOutcome::failure(QString::fromStdString(refusal + ". Nothing was imported."));
    }
    if (toEngine) {
        if (const QString refusal = engineRowWriteRefusal(m_enginePath); !refusal.isEmpty()) {
            return ChangeOutcome::failure(refusal);
        }
        if (track.sampleRateHz <= 0) {
            return ChangeOutcome::failure(
                QStringLiteral("The sample rate of %1 could not be read, which an Engine row needs. Nothing was imported.")
                    .arg(sourceName()));
        }
    }

    // The cover, read and scaled before anything is written. Each
    // library's files are named after the row it will make for them; a
    // name that is taken means the library's ids and files do not agree,
    // and the track then goes without a cover there rather than over
    // another track's picture.
    std::optional<CoverPictures> cover = coverReader ? coverReader(source) : std::nullopt;
    if (cover && (cover->small.empty() || cover->medium.empty() || cover->large.empty())) {
        cover.reset();
    }
    const fs::path stickRoot = pathFromUtf8(m_stickRoot.toStdString());
    const auto pictureFile = [&](const std::string &onStick) { return stickRoot / pathFromUtf8(onStick.substr(1)); };
    const auto pictureNamesFree = [&](const std::string &onStick) {
        std::error_code missing;
        return fs::symlink_status(infrastructure::longPathSafe(pictureFile(onStick)), missing).type() == fs::file_type::not_found
               && fs::symlink_status(infrastructure::longPathSafe(pictureFile(mediumPictureOf(onStick))), missing).type()
                      == fs::file_type::not_found;
    };
    // A cover file is named after a row made in this very save, so it
    // cannot be declared with filesToBackup(). Declared here, before it
    // is written: taken away again by a failed change
    // (protectForThisChange) and by Undo Last Save (the save's record of
    // a file that was not there).
    const auto declareCreated = [&](const std::string &file) {
        ctx.protectForThisChange(file);
        BackupTarget created{file, Label};
        created.removeOnRestoreIfAbsent = true;
        ctx.backupAllNow({created});
    };
    // Every file of the track known before the copy, declared as above in
    // one call: one write of the save record's manifest for all of them
    // where a call each took one per file, a durable rewrite each and on a
    // FAT32 stick mounted with `flush` a tenth of a second at its close.
    // Only names that are free now: a file that is there is not this
    // track's to take away. A name declared and then not written (a
    // library that keeps Engine's covers in m.db, a failure before the
    // write) is restored to what it was, not there. declareCreated() still
    // comes before each write and costs nothing for a file declared here;
    // a name this list missed is declared there, as before.
    const auto declareAllCreated = [&](const std::vector<std::string> &files) {
        std::vector<BackupTarget> created;
        for (const std::string &file : files) {
            std::error_code missing;
            if (file.empty()
                || fs::symlink_status(infrastructure::longPathSafe(pathFromUtf8(file)), missing).type() != fs::file_type::not_found) {
                continue;
            }
            ctx.protectForThisChange(file);
            BackupTarget target{file, Label};
            target.removeOnRestoreIfAbsent = true;
            created.push_back(std::move(target));
        }
        if (!created.empty()) {
            ctx.backupAllNow(created);
        }
    };
    // Throws when a picture cannot be written: the row would name a file
    // that is not there.
    const auto writePictures = [&](const std::string &onStick) {
        const std::pair<fs::path, const std::string *> files[] = {{pictureFile(onStick), &cover->small},
                                                                 {pictureFile(mediumPictureOf(onStick)), &cover->medium}};
        for (const auto &[file, bytes] : files) {
            const std::string path = pathToUtf8(file);
            declareCreated(path);
            fs::create_directories(file.parent_path());
            if (!infrastructure::writeFileDurablyAtomic(path, *bytes)) {
                throw std::runtime_error("could not write the cover " + path + infrastructure::lastReplaceNote());
            }
        }
    };

    // The analysis as rekordbox's files, built before anything is
    // written. The grid goes onto rekordbox's timeline; an MP3 whose
    // lead-in cannot be read has no known place on it and gets no grid.
    std::optional<infrastructure::rekordbox::NewAnlzFiles> anlz;
    std::vector<domain::Beat> rekordboxBeats;
    std::optional<std::uint64_t> sampleCount;
    std::string engineGrid;  // the fingerprint of the grid Engine's row took
    const bool isMp3 = domain::hasMp3Extension(source);
    if (analysis) {
        RekordboxAnalysisFiles built = rekordboxAnalysisFilesFor(*analysis, source, track.stickPath, track.durationSeconds);
        anlz = std::move(built.files);
        rekordboxBeats = std::move(built.beats);
        sampleCount = built.sampleCount;
        if (!built.error.empty()) {
            // A grid or a path the files cannot hold: the track goes in
            // unanalysed, and the log says so.
            ctx.log().record(std::string(Label) + ": no analysis files for " + track.stickPath + ": "
                             + withNameOnly(built.error, source));
        }
    }
    std::string analysisFile;  // "/PIONEER/USBANLZ/.../ANLZ0000.DAT"
    // The cues a player saved into a file of its own for this track, in
    // the place the track's files now take (#550): written into them.
    std::vector<domain::CuePoint> playerCues;
    // The import's own cues, read where a player's are carried over.
    std::optional<std::vector<domain::CuePoint>> ownCues;
    if ((anlz || stickAnlz) && (toDeviceLibrary || toOneLibrary)) {
        auto &inUse = ctx.sharedForWholeSave<AnalysisFoldersInUse>(
            "track-import:anlz:" + application::normalizedPathKey(pioneer),
            [&]() { return std::make_unique<AnalysisFoldersInUse>(pioneer); });
        // The folder is the players': the one they compute from the
        // track's path, and look in whatever the rows say (#550). Within
        // it, the lowest number nothing is in: not in the list, not on
        // the stick either (the list is from one pass, and never an
        // excuse to write over a file), and named by no row. A player's
        // own file for this very track, named by no row, is the one
        // place a file is written over (playerAnlzStubFor()).
        std::string folder;
        try {
            folder = infrastructure::rekordbox::anlzFolderFor(track.stickPath);
        } catch (const std::exception &e) {
            // A path the files cannot hold: no analysis files.
            ctx.log().record(std::string(Label) + ": no analysis folder for " + track.stickPath + " (" + e.what()
                             + "); imported without analysis files");
            ctx.addSummaryNote(QStringLiteral("%1 was imported without its waveform and beat grid for Pioneer players: "
                                              "its path on the stick cannot be written into them.")
                                   .arg(subject()));
        }
        // Set where a library could not be asked: what is in the folder
        // is then not known to the end.
        bool notAllKnown = !inUse.complete;
        // Whether a row of either library names a file, whichever this
        // import writes: a file a row names is that row's. Asked by
        // application::normalizedPathKey() in both. A library that is
        // there and cannot be asked names it.
        const auto rowNames = [&](const std::string &candidate) {
            std::error_code missing;
            if (fs::symlink_status(infrastructure::longPathSafe(pathFromUtf8(pioneer) / "rekordbox" / "export.pdb"), missing).type()
                != fs::file_type::not_found) {
                const auto *index = sharedAnlzPathIndex(ctx, m_pioneerRoot);
                if (index == nullptr) {
                    notAllKnown = true;
                    return true;
                }
                if (index->names(candidate)) {
                    return true;
                }
            }
            const std::string oneLibrary = infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer);
            if (toOneLibrary) {
                ctx.backupOnce(oneLibrary, Label);
                if (sharedOneLibraryWriter(ctx, pioneer).namesAnalysisFile(candidate)) {
                    return true;
                }
            } else if (fs::symlink_status(infrastructure::longPathSafe(pathFromUtf8(oneLibrary)), missing).type()
                       != fs::file_type::not_found) {
                auto &named = ctx.sharedForWholeSave<OneLibraryNamedFiles>(
                    "track-import:onelibrary-named:" + application::normalizedPathKey(pioneer), [&]() {
                        auto made = std::make_unique<OneLibraryNamedFiles>();
                        try {
                            // A database without the column names none.
                            for (const auto &[id, path] : infrastructure::onelibrary::oneLibraryAnalysisPaths(pioneer)) {
                                made->keys.insert(application::normalizedPathKey(path));
                            }
                        } catch (const std::exception &e) {
                            made->readable = false;
                            ctx.log().record(std::string(Label) + ": the analysis files exportLibrary.db names could not be read ("
                                             + e.what() + ")");
                        }
                        return made;
                    });
                if (!named.readable) {
                    notAllKnown = true;
                    return true;
                }
                if (named.keys.contains(application::normalizedPathKey(candidate))) {
                    return true;
                }
            }
            return false;
        };
        const auto onStick = [&](const std::string &file) {
            std::error_code missing;
            return fs::symlink_status(infrastructure::longPathSafe(stickRoot / pathFromUtf8(file.substr(1))), missing).type()
                   != fs::file_type::not_found;
        };
        std::unordered_set<std::string> inFolder;
        if (!folder.empty() && inUse.complete) {
            const auto upper = [](std::string text) {
                std::transform(text.begin(), text.end(), text.begin(),
                               [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
                return text;
            };
            const std::string prefix = upper(folder + "/");
            for (const std::string &used : inUse.paths) {
                if (upper(used).starts_with(prefix)) {
                    inFolder.insert(used);
                }
            }
        }
        // A player's file for this track: the number it has, unless a
        // row names it or an .EXT or .2EX of that number is there.
        std::optional<std::string> stub;
        for (const std::string &used : inFolder) {
            if (stub || used.size() < 4 || used.substr(used.size() - 4) != ".DAT") {
                continue;
            }
            const std::string stem = used.substr(0, used.size() - 3);
            if (onStick(stem + "EXT") || onStick(stem + "2EX") || rowNames(used)) {
                continue;
            }
            const std::optional<std::string> bytes = infrastructure::readWholeFile(stickRoot / pathFromUtf8(used.substr(1)));
            if (!bytes) {
                continue;  // not known to be the player's: taken
            }
            const auto found = infrastructure::rekordbox::playerAnlzStubFor(*bytes, track.stickPath);
            if (found.kind == infrastructure::rekordbox::PlayerAnlzStub::Kind::NotTheTrack) {
                continue;
            }
            // The import's own cues, from its .DAT and .EXT together (pads
            // 4 to 8 are only in the .EXT): a set whose cues cannot be read
            // cannot take a player's beside them without losing some.
            if (!found.cues.empty()) {
                ownCues = stickAnlz ? ownCuesOf(stickAnlz->anlzFiles)
                                    : ownCuesOf(std::map<std::string, std::string>{{"DAT", anlz->dat}, {"EXT", anlz->ext}});
            }
            if (found.kind == infrastructure::rekordbox::PlayerAnlzStub::Kind::StubCuesUnreadable
                || found.kind == infrastructure::rekordbox::PlayerAnlzStub::Kind::KeptWithGrid
                || (!found.cues.empty() && (!ownCues || infrastructure::rekordbox::cuesClash(*ownCues, found.cues)))) {
                // Kept, and the track goes in without analysis files:
                // the player's cues are the DJ's, and cannot be carried
                // over without losing some.
                const QString note =
                    QStringLiteral("%1 was imported without its waveform and beat grid for Pioneer players: a player "
                                   "saved cue points for it on this stick, and Seabass did not replace them.")
                        .arg(subject());
                ctx.addSummaryNote(note);
                ctx.log().record(std::string(Label) + ": " + used + " holds cues a player saved for " + track.stickPath
                                 + (found.kind == infrastructure::rekordbox::PlayerAnlzStub::Kind::KeptWithGrid
                                        ? ", with a beat grid of its own"
                                    : found.kind == infrastructure::rekordbox::PlayerAnlzStub::Kind::StubCuesUnreadable
                                        ? " that do not decode"
                                        : !ownCues ? ", and the import's own cues cannot be read"
                                                   : " where the import has its own")
                                 + "; kept, and imported without analysis files");
                folder.clear();
                break;
            }
            stub = used;
            playerCues = found.cues;
        }
        if (stub) {
            analysisFile = *stub;
            ctx.log().record(std::string(Label) + ": " + *stub + " is a player's own analysis file for " + track.stickPath
                             + (playerCues.empty() ? std::string()
                                                   : " with " + std::to_string(playerCues.size()) + " cue point(s), carried over")
                             + "; replaced, with a backup Undo Last Save puts back");
        }
        for (int attempt = 0; !folder.empty() && inUse.complete && analysisFile.empty() && attempt < 64; ++attempt) {
            std::string candidate;
            try {
                candidate = infrastructure::rekordbox::newAnlzPathFor(track.stickPath, inFolder);
            } catch (const std::exception &) {
                break;
            }
            inFolder.insert(candidate);
            const std::string stem = candidate.substr(0, candidate.size() - 3);
            // Nor one a row names whose files are gone: either library
            // refuses a second row for an analysis file.
            if (!onStick(stem + "DAT") && !onStick(stem + "EXT") && !onStick(stem + "2EX") && !rowNames(candidate)) {
                analysisFile = candidate;
            }
        }
        if (!analysisFile.empty()) {
            inUse.paths.insert(analysisFile);
        }
        if (!analysisFile.empty() && !analysisFile.ends_with("/ANLZ0000.DAT") && !stub) {
            // Another track's files are in the folder: beside them, as
            // rekordbox numbers them. Whether every player then finds
            // this one is not measured yet.
            ctx.log().record(std::string(Label) + ": the analysis folder of " + track.stickPath
                             + " holds another track's files; this one's are " + analysisFile);
        }
        if (analysisFile.empty() && !folder.empty()) {
            ctx.log().record(std::string(Label) + ": no free analysis file found for " + track.stickPath
                             + "; imported without analysis files");
            const QString note = notAllKnown
                                     ? QStringLiteral("%1 was imported without its waveform and beat grid for Pioneer players: "
                                                      "Seabass could not read to the end what is already in their place on "
                                                      "this stick.")
                                           .arg(subject())
                                     : QStringLiteral("%1 was imported without its waveform and beat grid for Pioneer players: "
                                                      "the place for them on this stick is taken.")
                                           .arg(subject());
            ctx.addSummaryNote(note);
        }
        if (analysisFile.empty()) {
            // Neither library names a file.
        } else {
            if (toDeviceLibrary) {
                pdbRow.analyzePath = analysisFile;
            }
            if (toOneLibrary) {
                oneRow.analysisDataFilePath = analysisFile;
            }
        }
    }

    try {
        // export.pdb's row is made before the copy, in the writer's own
        // copy of the file: what only the library can refuse it for (a
        // row that already names the file, a page that cannot take a row,
        // a table that cannot start a new page) is then known while
        // nothing is on the stick. The copy is the save's one buffer of
        // the file (sharedPdbRows()): the rows of every track before this
        // one, and of the playlist changes between them, are in it, and it
        // reaches the file once, when the save has applied its changes.
        infrastructure::rekordbox::PdbRowWriter *pdbRows = nullptr;
        FormatWriteSession *pdbSession = nullptr;
        if (toDeviceLibrary) {
            pdbSession = &sharedFormatWriteSession(ctx, "rekordbox", pioneer, m_itemCountHint, Label);
            pdbRows = &sharedPdbRows(ctx, *pdbSession);
            if (cover) {
                const std::string picture =
                    infrastructure::rekordbox::PdbRowWriter::artworkPathFor('a', pdbRows->nextArtworkId());
                if (pictureNamesFree(picture)) {
                    pdbRow.artworkPath = picture;
                }
            }
            m_deviceLibraryId = pdbRows->addTrack(pdbRow);
            pdbSession->noteItemApplied();
        }

        // OneLibrary's picture is named after the image row the writer
        // makes next, chosen now so that it is declared with the others.
        std::string oneLibraryPicture;
        if (toOneLibrary && cover) {
            ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), Label);
            const std::string picture = infrastructure::rekordbox::PdbRowWriter::artworkPathFor(
                'b', static_cast<std::uint64_t>(sharedOneLibraryWriter(ctx, pioneer).nextImageId()));
            if (pictureNamesFree(picture)) {
                oneLibraryPicture = picture;
            }
        }
        {
            std::vector<std::string> made;
            if (!analysisFile.empty()) {
                const std::string stem = analysisFile.substr(0, analysisFile.size() - 3);
                if (stickAnlz) {
                    for (const auto &[extension, bytes] : stickAnlz->anlzFiles) {
                        made.push_back(pathToUtf8(pictureFile(stem + extension)));
                    }
                } else {
                    for (const char *extension : {"DAT", "EXT", "2EX"}) {
                        made.push_back(pathToUtf8(pictureFile(stem + extension)));
                    }
                }
            }
            for (const std::string *picture : {&pdbRow.artworkPath, &oneLibraryPicture}) {
                if (!picture->empty()) {
                    made.push_back(pathToUtf8(pictureFile(*picture)));
                    made.push_back(pathToUtf8(pictureFile(mediumPictureOf(*picture))));
                }
            }
            if (toEngine && cover) {
                // Always the stick's own Artwork/, as Engine's writer
                // names it (AddEngineTrackChange::filesToBackup()).
                made.push_back(infrastructure::engine::artworkFileForImageBytes(m_enginePath.toStdString(), cover->large));
            }
            declareAllCreated(made);
        }

        // What an interrupted import left in the folder this file goes
        // to, once a save: files no library names, never taken back.
        // Not for a file taken in place: nothing was copied there.
        const fs::path folder = pathFromUtf8(destination).parent_path();
        if (!m_inPlace) {
            ctx.sharedForWholeSave<bool>("track-import:swept:" + application::normalizedPathKey(pathToUtf8(folder)), [&]() {
                for (const fs::path &leftover : infrastructure::track_import::sweepImportLeftovers(stickRoot, folder)) {
                    ctx.log().record(std::string(Label) + ": removed /" + pathToGenericUtf8(leftover.lexically_relative(stickRoot))
                                     + ", left by an import that did not finish");
                }
                return std::make_unique<bool>(true);
            });
        }

        // In use from now on, so not on the list of files waiting to be
        // deleted any more (#494). Undo puts the list back.
        const std::string waitingList = pathToUtf8(infrastructure::paths::stickPendingDeletions(stickRoot));
        const auto &waitingFiles = ctx.sharedForWholeSave<std::multimap<std::string, std::string>>(
            "track-import:pending-deletions", [&] {
                auto files = std::make_unique<std::multimap<std::string, std::string>>();
                std::vector<infrastructure::cleanup::PendingDeletion> entries;
                if (!infrastructure::cleanup::PendingDeletionManifest(waitingList, pathToUtf8(stickRoot)).readAll(entries)) {
                    ctx.log().record(std::string(Label) + ": the list of files waiting to be deleted could not be read; "
                                                          "a file imported may still be on it, and is not deleted while "
                                                          "a library names it");
                }
                for (const auto &entry : entries) {
                    files->emplace(application::normalizedPathKey(entry.filePath), entry.filePath);
                }
                return files;
            });
        std::set<std::string> inUseAgain;
        for (auto [at, end] = waitingFiles.equal_range(application::normalizedPathKey(destination)); at != end; ++at) {
            inUseAgain.insert(at->second);
        }
        if (!inUseAgain.empty()) {
            ctx.backupOnce(waitingList, Label);
            if (!infrastructure::cleanup::PendingDeletionManifest(waitingList, pathToUtf8(stickRoot)).removeProcessed(inUseAgain)) {
                return ChangeOutcome::failure(
                    QStringLiteral("%1 waits to be deleted by Free Up Space, and could not be taken off that list: the "
                                   "stick may be full or write-protected. Nothing was imported.")
                        .arg(subject()));
            }
            ctx.log().record(std::string(Label) + ": " + track.stickPath
                             + " taken off the list of files waiting to be deleted, as it is imported again");
        }

        // Not cancellable: the save's cancel is asked between changes
        // (runSaveLoop), and a copy stopped halfway would be a failed
        // change, which takes back every track imported before it. A
        // cancel waits for this one file.
        // The bar counts tracks; a large file says beside it how far its
        // own copy is, every 8 MB.
        infrastructure::track_import::FileCopyResult copied;
        std::optional<infrastructure::NoReplaceRename> renamed;
        // What Undo Last Save compares the copy with, from the copy's own
        // hashes: nothing of it is read back at the end of the save (#413).
        // Right after the file is in its place, before anything can fail: a
        // rollback removes only what was noted here (#583). And right before
        // it: a rename that answers with an error may be done all the same.
        // Not of a file taken in place: this save did not write it.
        const auto notePlaced = [&] {
            ctx.noteWrittenFile(destination, infrastructure::hashing::toHex(copied.sha256), copied.endsSha256);
        };
        if (m_inPlace) {
            ctx.status(QStringLiteral("Adding %1").arg(subject()));
            // Still the file asked about above, or the rows would give
            // another one's size.
            std::error_code goneError;
            copied.copied = true;
            copied.bytes = fs::file_size(infrastructure::longPathSafe(pathFromUtf8(source)), goneError);
            if (goneError) {
                return ChangeOutcome::failure(QStringLiteral("%1 went from the stick while it was imported.").arg(sourceName()));
            }
        } else if (waiting) {
            // Copied ahead and checked above: renamed into its place, not
            // copied again. The place was found free above, and
            // renameNoReplace never replaces a file that came there since.
            ctx.status(QStringLiteral("Adding %1").arg(subject()));
            ctx.noteWriteBegun(destination, infrastructure::hashing::toHex(m_copiedAhead->sha256), m_copiedAhead->bytes);
            renamed = infrastructure::renameNoReplace(pathFromUtf8(*waiting), pathFromUtf8(destination));
            std::error_code goneError;
            if (renamed->status == infrastructure::NoReplaceRename::Status::Failed
                && fs::symlink_status(infrastructure::longPathSafe(pathFromUtf8(*waiting)), goneError).type()
                       == fs::file_type::not_found) {
                // The copy ahead went since it was checked (a sweep, a
                // copy that was let go of): copied from the computer as if
                // there had been none.
                ctx.log().record(std::string(Label) + ": " + m_track.stickPath
                                 + ": the copy made ahead of the save went before it was put in its place ("
                                 + renamed->error + "); copied from the computer instead");
                waiting.reset();
                renamed.reset();
            }
        }
        if (renamed) {
            if (renamed->status == infrastructure::NoReplaceRename::Status::TargetExists) {
                return ChangeOutcome::failure(QStringLiteral("%1 is on the stick already; not replaced. Nothing was imported.")
                                                  .arg(QString::fromStdString(track.stickPath)));
            }
            if (renamed->status != infrastructure::NoReplaceRename::Status::Renamed) {
                return ChangeOutcome::failure(QStringLiteral("The copy of %1 on the stick could not be put in its place (%2).")
                                                  .arg(sourceName(), QString::fromStdString(renamed->error)));
            }
            if (renamed->oldNameRemains) {
                std::error_code removeError;
                fs::remove(infrastructure::longPathSafe(pathFromUtf8(*waiting)), removeError);
                if (removeError) {
                    ctx.log().record(std::string(Label) + ": " + *waiting + " is a second name of " + track.stickPath
                                     + " and could not be removed (" + removeError.message() + ")");
                }
            }
            copied.copied = true;
            copied.bytes = m_copiedAhead->bytes;
            copied.sha256 = m_copiedAhead->sha256;
            copied.endsSha256 = m_copiedAhead->endsSha256;
            notePlaced();
            infrastructure::fsyncDirectoryContaining(destination);
        } else if (!m_inPlace) {
            infrastructure::track_import::FileCopyOptions copying;
            const QString megabytes = QString::number((sourceSize + (1u << 20) - 1) >> 20);
            std::uint64_t said = 0;
            ctx.status(QStringLiteral("Copying %1").arg(subject()));
            copying.progress = [&](std::uint64_t written) {
                // All written: what follows is the flush and the read-back.
                if (written == sourceSize && written >= (8u << 20)) {
                    ctx.status(QStringLiteral("Copying %1: checking the copy").arg(subject()));
                } else if (written - said >= (8u << 20)) {
                    said = written;
                    ctx.status(QStringLiteral("Copying %1 (%2 of %3 MB)").arg(subject()).arg(written >> 20).arg(megabytes));
                }
            };
            copying.beforePlacing = [&](std::uint64_t bytes, const infrastructure::hashing::Sha256Digest &sha256) {
                ctx.noteWriteBegun(destination, infrastructure::hashing::toHex(sha256), bytes);
            };
            if (const QString restoring = sourceBeingRestored(sourcePaths(), subject()); !restoring.isEmpty()) {
                return ChangeOutcome::failure(restoring);
            }
            copied = infrastructure::track_import::copyFileVerified(pathFromUtf8(source), pathFromUtf8(destination), copying);
            if (!copied.copied) {
                return ChangeOutcome::failure(QString::fromStdString(copied.error));
            }
            notePlaced();
        }
        // The row holds the size that was measured before the copy: a
        // file that is another size now is not the file the row is for.
        if (copied.bytes != sourceSize) {
            return ChangeOutcome::failure(
                QStringLiteral("%1 changed while it was imported.").arg(sourceName()));
        }

        if (!analysisFile.empty()) {
            // The three analysis files, before a row that names them is
            // in a library: built from the analysis, or the other stick's.
            const std::string stem = analysisFile.substr(0, analysisFile.size() - 3);
            std::vector<std::pair<std::string, const std::string *>> files;
            if (stickAnlz) {
                for (const auto &[extension, bytes] : stickAnlz->anlzFiles) {
                    files.emplace_back(extension, &bytes);
                }
            } else {
                files = {{"DAT", &anlz->dat}, {"EXT", &anlz->ext}, {"2EX", &anlz->twoEx}};
            }
            for (const auto &[extension, bytes] : files) {
                const fs::path file = pictureFile(stem + extension);
                const std::string path = pathToUtf8(file);
                declareCreated(path);
                fs::create_directories(file.parent_path());
                if (!infrastructure::writeFileDurablyAtomic(path, *bytes)) {
                    return ChangeOutcome::failure(
                        QStringLiteral("Could not write the analysis file %1%2.")
                            .arg(QString::fromStdString(stem + extension),
                                 QString::fromStdString(infrastructure::lastReplaceNote())));
                }
            }
            // The cues a player saved for this track into its own file,
            // which this one replaced: beside the import's own, which
            // take no place of theirs (checked when the file was chosen),
            // in both kinds of list.
            if (!playerCues.empty() && ownCues) {
                std::vector<domain::CuePoint> cues = *ownCues;
                cues.insert(cues.end(), playerCues.begin(), playerCues.end());
                infrastructure::rekordbox::RekordboxCueWriter(pioneer).writeCuesToAnalysisFile(analysisFile, cues);
            }
        }
        if (toDeviceLibrary) {
            if (!pdbRow.artworkPath.empty()) {
                writePictures(pdbRow.artworkPath);
            }
            // Where the track's own writer was committed: its edit closed
            // as that commit closed it (PdbRowWriter::endEdit()).
            pdbRows->endEdit();
        }
        if (toOneLibrary) {
            ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), Label);
            auto &writer = sharedOneLibraryWriter(ctx, pioneer);
            if (!oneLibraryPicture.empty()) {
                writePictures(oneLibraryPicture);
                oneRow.imagePath = oneLibraryPicture;
            }
            m_oneLibraryId = writer.addTrack(oneRow);
            // The cue table, from the analysis file copied: what the
            // other stick's cues are, read as the player reads them.
            if ((stickAnlz || !playerCues.empty()) && !analysisFile.empty()) {
                if (const auto cues = writer.analysisFileCuesOf(m_oneLibraryId); cues && !cues->empty()) {
                    writer.writeCuesForContents({m_oneLibraryId}, *cues);
                }
            }
        }
        // #454: the other stick's Engine analysis left out for rekordbox's.
        bool engineAnalysisLeftOut = false;
        if (toEngine) {
            // One imported track closes m.db-journal nine times on the
            // stick when m.db is written directly, once per transaction
            // (measured with strace on a 1- and a 3-track import). On a FAT
            // stick mounted with "flush" that is most of what the track
            // costs, which the session weighs against copying m.db.
            constexpr int EngineClosesPerTrack = 9;
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(),
                                                                   m_itemCountHint, Label, EngineClosesPerTrack);
            infrastructure::engine::NewEngineTrack row;
            row.source.title = track.title;
            row.source.artist = track.artist;
            row.source.album = track.album;
            row.source.bpm = track.bpm;
            row.source.key = track.key;
            row.source.durationSeconds = track.durationSeconds;
            row.source.bitrate = track.bitrate;
            row.source.comment = track.comment;
            row.source.fileSizeBytes = copied.bytes;
            row.source.filePath = destination;
            if (stickSource) {
                // On rekordbox's timeline; the row's own shift is taken
                // off where Engine's cues are written.
                row.source.cues = stickSource->cues;
                ctx.log().record(std::string(Label) + ": " + track.stickPath + ": Engine's cues from "
                                 + (stickSource->cuesFrom.empty() ? std::string("no library, none has any")
                                                                  : domain::catalogDisplayName(stickSource->cuesFrom))
                                 + " (" + std::to_string(stickSource->cues.size()) + ")");
            }
            // The cues a player saved for the track, carried into the
            // analysis files above: Engine's too, where they take no
            // place of the cues it has.
            if (!playerCues.empty()) {
                if (infrastructure::rekordbox::cuesClash(row.source.cues, playerCues)) {
                    ctx.log().record(std::string(Label) + ": " + track.stickPath
                                     + ": the cues a player saved take the place of Engine's own; not given to Engine");
                    ctx.addSummaryNote(QStringLiteral("The cue points a player saved for %1 went into the rekordbox "
                                                      "libraries, not into Engine DJ, where its own cue points are in their place.")
                                           .arg(subject()));
                } else {
                    row.source.cues.insert(row.source.cues.end(), playerCues.begin(), playerCues.end());
                }
            }
            domain::TrackTags tags;
            tags.album = track.album;
            tags.genre = track.genre;
            tags.composer = track.composer;
            tags.label = track.label;
            tags.year = track.year;
            tags.trackNumber = track.trackNumber;
            row.fileTags = tags;
            row.sampleRateHz = static_cast<double>(track.sampleRateHz);
            row.realEngineLibraryPath = session.realRoot();
            // Engine takes its cover from a file: the large picture, in
            // a temporary one that goes when this block ends.
            QTemporaryFile largePicture(QDir::tempPath() + QStringLiteral("/seabass-import-cover-XXXXXX.jpg"));
            if (cover && largePicture.open()
                && largePicture.write(cover->large.data(), static_cast<qint64>(cover->large.size()))
                       == static_cast<qint64>(cover->large.size())
                && largePicture.flush()) {
                row.source.artworkPath = largePicture.fileName().toStdString();
            }
            infrastructure::engine::EngineTrackCover engineCover;
            engineCover.beforeWrite = declareCreated;
            std::string error;
            m_engineId = infrastructure::engine::createEngineTrack(session.writeRoot(), row, &engineCover, &error);
            if (m_engineId < 0) {
                return ChangeOutcome::failure(QString::fromStdString(error));
            }
            const auto rows = sharedEngineTrackFiles(ctx, session).idsForFile(destination);
            if (rows != std::vector<std::int64_t>{m_engineId}) {
                return ChangeOutcome::failure(
                    QStringLiteral("Engine has %1 rows for %2 after adding one.").arg(rows.size()).arg(subject()));
            }
            using PutBack = infrastructure::engine::LibdjinteropEngineCueWriter::BackedUpAnalysisPutBack::Outcome;
            // The other stick's Engine row was this track's and was read:
            // nothing else is taken. Gone or another file's now: its
            // rekordbox analysis, where it has one, as for a track with no
            // Engine row there.
            bool fromEngineRow = false;
            // #454: Engine's grid refused, rekordbox's analysis to go in
            // instead; noted once that is written.
            std::optional<EngineGridLeftOut::Track> engineGridRefused;
            std::string engineGridRefusedWhy;
            std::string engineRowGone;
            if (stickSource && stickSource->engineTrackId >= 0) {
                // The other stick's Engine analysis, as it is stored
                // there: grid, overview and the row's analysis columns.
                //
                // Read under the same rule as every read of a stick: not
                // while a restore replaces it (#342).
                if (const QString restoring = sourceBeingRestored(sourcePaths(), subject()); !restoring.isEmpty()) {
                    return ChangeOutcome::failure(restoring);
                }
                // And from the same stick still: a track only Engine has
                // there has no analysis files to tell another one by.
                if (moment) {
                    SourceNow &now = sourceNow(ctx, *moment);
                    now.askWhichStick(*moment, ctx);
                    if (!now.refusal.isEmpty()) {
                        return ChangeOutcome::failure(now.refusal);
                    }
                }
                const fs::path otherLibrary = pathFromUtf8(stickSource->engineLibraryDir);
                // As every read of a stick's database opens it (#110): a
                // copy where opening the stick's own would leave a
                // write-ahead log beside it, which the next look at the
                // stick would take for a change.
                std::optional<infrastructure::StickDatabaseRead> otherRead;
                try {
                    otherRead.emplace(infrastructure::StickDatabaseRead::engine(stickSource->engineLibraryDir));
                } catch (const application::OperationCancelled &) {
                    throw;
                } catch (const std::exception &e) {
                    return ChangeOutcome::failure(
                        QStringLiteral("The Engine analysis of %1 on the other stick cannot be read (%2).")
                            .arg(subject(), QString::fromStdString(e.what())));
                }
                infrastructure::engine::EngineAnalysisRowAccess otherRows(otherRead->pathUtf8());
                std::string readError;
                // The row by the id staged, only while it is still this
                // track's: an id the other stick has given to another file
                // since (a restore, a new library) holds that file's
                // analysis, which is taken as no row is.
                const auto otherRow = otherRows.read(stickSource->engineTrackId, &readError);
                std::optional<infrastructure::local::BackedUpAnalysis> kept;
                if (readError.empty() && !otherRow) {
                    engineRowGone = "is gone";
                } else if (readError.empty()
                           && !engineRowIsFile(otherRow->trackFile, stickSource->engineLibraryDir, m_sourceFile)) {
                    engineRowGone = "is now another track's (" + otherRow->trackFile + ")";
                } else if (readError.empty()) {
                    kept = infrastructure::local::readEngineAnalysisForBackup(
                        otherRows, otherLibrary, stickSource->engineTrackId, sourceSize, &readError);
                    // A row of this track with no analysis to take (never
                    // analysed there): its checked rekordbox analysis, as
                    // for a track with no row.
                    fromEngineRow = kept && kept->engineColumns;
                }
                if (!engineRowGone.empty()) {
                    ctx.log().record(std::string(Label) + ": " + track.stickPath + ": Engine's row "
                                     + std::to_string(stickSource->engineTrackId) + " on the other stick "
                                     + engineRowGone + "; nothing of it is taken"
                                     + (stickAnlz ? ", the grid and overview come from its rekordbox analysis" : ""));
                }
                if (!readError.empty()) {
                    return ChangeOutcome::failure(
                        QStringLiteral("The Engine analysis of %1 on the other stick cannot be read (%2).")
                            .arg(subject(), QString::fromStdString(readError)));
                }
                // Cue points another library set, on its grid: Engine's
                // goes in under them only where it keeps them on the beat
                // (#454). Asked before anything of the analysis is written.
                if (kept && kept->engineColumns && stickSource->cuesFrom != "engine") {
                    const std::vector<domain::CuePoint> cues = domain::withoutJunkCues(stickSource->cues);
                    if (!cues.empty()) {
                        std::vector<double> rekordboxBeatsMs;
                        if (stickAnlz) {
                            try {
                                KeptAnlzFiles files(stickAnlz->anlzFiles);
                                for (const domain::Beat &beat :
                                     infrastructure::rekordbox::readTrackAnalysis(files, stickSource->analysisFile).beats) {
                                    rekordboxBeatsMs.push_back(beat.timeMs);
                                }
                            } catch (const std::exception &e) {
                                ctx.log().record(std::string(Label) + ": " + track.stickPath
                                                 + ": the grid of its rekordbox analysis could not be read (" + e.what()
                                                 + ")");
                                rekordboxBeatsMs.clear();
                            }
                        }
                        // Cues set against no grid of rekordbox's: nothing
                        // for Engine's to keep them on, and leaving it out
                        // would cost its waveform, key and grid for nothing.
                        if (rekordboxBeatsMs.size() < 2) {
                            ctx.log().record(std::string(Label) + ": " + track.stickPath + ": its cue points come from "
                                             + domain::catalogDisplayName(stickSource->cuesFrom)
                                             + ", which has no beat grid of the track; Engine's analysis on the other "
                                               "stick goes in");
                        } else {
                            application::GridOverCues answer = application::GridOverCues::CannotTell;
                            int offTheBeat = 0;
                            try {
                                const infrastructure::engine::BeatGridFromColumns grid =
                                    infrastructure::engine::beatGridOfColumns(*kept->engineColumns);
                                application::EngineGridToCheck engine;
                                const application::EngineSqlValue &beatData = kept->engineColumns->beatData;
                                engine.present = !beatData.isNull() && !beatData.bytes.empty();
                                engine.beats = grid.beats;
                                engine.rateRecorded = grid.rateRecorded;
                                const double shiftMs = engineAnalysisWriterFor(ctx, session, m_stickRoot.toStdString())
                                                           .cueTimelineShiftMs(std::to_string(m_engineId));
                                answer = application::engineGridUnderTakenCues(cues, rekordboxBeatsMs, engine, shiftMs);
                                if (answer == application::GridOverCues::OffTheBeat) {
                                    offTheBeat = application::cuesTakenOffTheBeat(
                                        cues, rekordboxBeatsMs,
                                        application::engineBeatsOnRekordboxTimeline(engine.beats, shiftMs));
                                }
                            } catch (const std::exception &e) {
                                ctx.log().record(std::string(Label) + ": " + track.stickPath
                                                 + ": Engine's grid on the other stick could not be compared with its "
                                                   "cue points ("
                                                 + e.what() + ")");
                                answer = application::GridOverCues::CannotTell;
                            }
                            const std::string engineGrid =
                                std::string(Label) + ": " + track.stickPath + ": its cue points come from "
                                + domain::catalogDisplayName(stickSource->cuesFrom) + "; Engine's grid on the other stick ";
                            if (answer == application::GridOverCues::GoesIn) {
                                ctx.log().record(engineGrid + "keeps them on the beat and goes in");
                            } else {
                                // Said once rekordbox's is written, as it was.
                                kept.reset();
                                fromEngineRow = false;
                                engineGridRefused = EngineGridLeftOut::Track{subject(), offTheBeat, QString()};
                                engineAnalysisLeftOut = true;
                                engineGridRefusedWhy =
                                    engineGrid
                                    + (answer == application::GridOverCues::OffTheBeat
                                           ? "would put " + std::to_string(offTheBeat) + " of them off the beat"
                                           : std::string("could not be compared with them"));
                            }
                        }
                    }
                }
                if (kept && kept->engineColumns) {
                    const auto put = engineAnalysisWriterFor(ctx, session, m_stickRoot.toStdString())
                                         .putBackAnalysis(std::to_string(m_engineId), *kept->engineColumns);
                    if (put.outcome == PutBack::Refused || put.outcome == PutBack::UnsupportedSchema) {
                        return ChangeOutcome::failure(
                            QStringLiteral("Engine's new row for %1 could not take the other stick's analysis: %2")
                                .arg(subject(), QString::fromStdString(put.reason)));
                    }
                    m_engineAnalysed = true;
                }
            }
            if (fromEngineRow) {
                // Taken from the row above.
            } else if (stickSource && stickAnlz) {
                // No Engine row there: the grid and overview from its
                // rekordbox analysis, as Create Engine Library takes them.
                application::BeatGridCopyItem item;
                item.key = stickSource->key;
                item.bpm = stickSource->bpm;
                // From the files read and checked above, not read there
                // again (#342).
                const application::RekordboxAnalysis forEngine =
                    rekordboxAnalysisOfKept(stickAnlz->anlzFiles, stickSource->analysisFile, item);
                application::AnalysisImportOptions options;
                options.fileSampleRateHz = static_cast<double>(track.sampleRateHz);
                options.fileIsMp3 = isMp3;
#ifdef SEABASS_HAVE_TAGLIB
                if (const auto exact = infrastructure::audio::readExactSampleCount(destination)) {
                    options.fileSampleCount = exact->samples;
                }
#endif
                options.fileCountRequired = !isMp3;
                options.grids = !forEngine.beats.empty();
                const application::AnalysisImportResult written =
                    engineAnalysisWriterFor(ctx, session, m_stickRoot.toStdString())
                        .importAnalysis(std::to_string(m_engineId), forEngine, options);
                m_engineAnalysed = written.completedRow;
                if (engineGridRefused) {
                    // What went in, as written: a new row takes rekordbox's
                    // analysis whole or not at all.
                    using Waveform = application::AnalysisImportResult::Waveform;
                    if (!written.completedRow) {
                        engineGridRefused->notWritten =
                            written.waveform == Waveform::NoSourceWaveform ? QStringLiteral("it has no overview waveform")
                            : written.waveform == Waveform::NoSampleCount
                                ? QStringLiteral("the length of its file could not be read")
                                : QStringLiteral("the new row of Engine DJ did not take it");
                    }
                    ctx.log().record(engineGridRefusedWhy
                                     + (written.completedRow
                                            ? std::string(", rekordbox's analysis went in")
                                            : ", and rekordbox's analysis did not go in either ("
                                                  + engineGridRefused->notWritten.toStdString()
                                                  + "): no Engine analysis"));
                    noteEngineGridLeftOut(ctx, id(), *engineGridRefused);
                }
            } else if (anlz) {
                // Grid and overview into the new row, as a copy of
                // rekordbox's analysis writes them: the writer moves the
                // grid onto Engine's timeline again and marks the row
                // analysed.
                application::RekordboxAnalysis forEngine;
                forEngine.beats = rekordboxBeats;
                forEngine.threeBandPreview = anlz->threeBandPreview;
                forEngine.colourPreview = anlz->colourPreview;
                forEngine.scrollEntries = anlz->scrollEntries;
                if (analysis->bpm > 0.0) {
                    forEngine.bpm = analysis->bpm;
                }
                application::AnalysisImportOptions options;
                options.fileSampleRateHz = static_cast<double>(track.sampleRateHz);
                options.fileIsMp3 = isMp3;
                options.fileSampleCount = sampleCount;
                options.fileCountRequired = !isMp3;
                options.grids = !rekordboxBeats.empty();
                const application::AnalysisImportResult written =
                    engineAnalysisWriterFor(ctx, session, m_stickRoot.toStdString())
                        .importAnalysis(std::to_string(m_engineId), forEngine, options);
                m_engineAnalysed = written.completedRow;
                if (written.grid.outcome == application::BeatGridWriteResult::Outcome::Written) {
                    engineGrid = written.grid.gridFingerprint;
                }
            } else if (!engineRowGone.empty()) {
                // Nothing on the other stick to take it from: said with
                // the save, not only in the log.
                ctx.addSummaryInfo(
                    QStringLiteral("%1 was copied without its Engine analysis: its row on the other stick %2, and it "
                                   "has no rekordbox analysis there to take the grid from. It plays without a beat "
                                   "grid until Engine DJ or the player analyses it.")
                        .arg(subject(), engineRowGone.starts_with("is gone")
                                            ? QStringLiteral("is gone")
                                            : QStringLiteral("is now another track's")),
                    QStringLiteral("1 track without its Engine analysis"));
            }
            session.noteItemApplied();
        }
        // The analysis ledger: what made the analysis written here, and
        // the grids the libraries were left with, rekordbox's from the
        // analysis file's bytes as they were written. The ledger never
        // costs a save: a grid that cannot be read from them is "-".
        if (analysis && analysis->provenance && (!analysisFile.empty() || m_engineAnalysed)) {
            std::string rekordboxGrid;
            if (!analysisFile.empty()) {
                const std::string datFile =
                    pathToUtf8(pictureFile(analysisFile.substr(0, analysisFile.size() - 3) + "DAT"));
                try {
                    rekordboxGrid = infrastructure::rekordbox::pqtzGridFingerprint(
                        infrastructure::rekordbox::AnlzFile::fromBytes(anlz->dat, datFile));
                } catch (const std::exception &e) {
                    ctx.log().record(std::string(Label) + ": " + track.stickPath
                                     + ": the grid in its analysis file could not be read for the analysis ledger ("
                                     + e.what() + "); recorded as none");
                }
            }
            const std::string stickRootForLedger = ledgerStickRoot();
            const std::string key = analysisLedgerKeyOf(destination, stickRootForLedger);
            const std::optional<std::int64_t> mtime = fileMtimeUnixOf(destination);
            if (key.empty() || !mtime) {
                ctx.log().record(std::string(Label) + ": " + track.stickPath
                                 + " is not recorded in the analysis ledger: its place or its time on the stick "
                                   "cannot be read");
            } else {
                recordAnalysisAfterCommit(ctx, stickRootForLedger, id(),
                                          analysisLedgerEntry(key, *analysis->provenance, copied.bytes, *mtime,
                                                              rekordboxGrid, engineGrid, analysis->key,
                                                              keyFromAnalysis),
                                          Label);
            }
        }
        // Without a grid from the analysis: none was made (the import's
        // result named it), or the one made was left out above for a file
        // replaced since.
        if (!m_notAnalysed.empty()) {
            noteWithoutGrid(ctx, id(), true);
        } else if (m_analysis && !analysis) {
            noteWithoutGrid(ctx, id(), false);
        }
        if (stickSource) {
            ctx.log().record(std::string(Label) + ": " + track.stickPath + " came from another stick, with "
                             + (stickAnlz ? std::to_string(stickAnlz->anlzFiles.size()) + " analysis file(s)"
                                          : std::string("no analysis files"))
                             + (stickSource->engineTrackId >= 0
                                    ? (engineAnalysisLeftOut ? " and its Engine analysis, left out" : " and its Engine analysis")
                                    : ""));
            // Known since the second read only: the overview could not say
            // it (playlist_export_rules::engineCuesStayBehindWarning()).
            if (toEngine && stickSource->engineCuesStayBehind && !m_stickSource->engineCuesStayBehind) {
                const QString note =
                    QStringLiteral("%1 was exported without the hot cues and loops that only Engine DJ has for it: the "
                                   "sample rate of its file could not be read, so where they belong is not known. The cue "
                                   "points of its other library went along. The stick it comes from still has Engine DJ's: "
                                   "look there to set them again on this stick.")
                        .arg(subject());
                ctx.addSummaryNote(note);
                ctx.log().record(std::string(Label) + ": " + note.toStdString());
            }
        }
        // Another copy of it at the place of a deleted one, by the DJ's choice.
        forgetThatItWasDeleted(ctx, destination, Label);
        ctx.log().record(std::string(Label) + ": imported \"" + track.title + "\""
                         + (m_inPlace ? std::string(", on the stick already and not copied, at ")
                                      : " from " + pathToUtf8(pathFromUtf8(source).filename()) + " to ")
                         + track.stickPath + " (" + std::to_string(copied.bytes) + " bytes): DeviceLibrary id "
                         + std::to_string(m_deviceLibraryId) + ", OneLibrary id " + std::to_string(m_oneLibraryId)
                         + ", Engine id " + std::to_string(m_engineId) + " (0 or -1: not on this stick)");
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    return ChangeOutcome::success();
}

}  // namespace seabass::gui
