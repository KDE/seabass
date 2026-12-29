// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/reanalyse_track_change.hpp"

#include <QVariantList>
#include <QVariantMap>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>

#include "application/path_key.hpp"
#include "application/ports/analysis_writer.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "domain/cue_tolerance.hpp"
#include "gui/edit/changes/analysis_ledger_record.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/copy_analysis_change.hpp"
#include "gui/edit/changes/cue_origins_save.hpp"
#include "gui/edit/changes/edited_file.hpp"
#include "gui/edit/changes/kept_analysis_save.hpp"
#include "gui/edit/changes/track_rows.hpp"
#include "gui/edit/damaged_audio.hpp"
#include "infrastructure/local/kept_engine_analysis_file.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/unread_cues_text.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/engine/rekordbox_key_parser.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/whole_file.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_analysis_merge.hpp"
#include "infrastructure/rekordbox/anlz_salvage.hpp"
#include "infrastructure/rekordbox/anlz_source_for_root.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"

namespace seabass::gui
{

namespace
{

namespace fs = std::filesystem;
using infrastructure::rekordbox::AnlzFile;

constexpr const char *Label = "track-reanalysis";

std::string exportPdbUnder(const std::string &pioneerRoot)
{
    return pathToUtf8(pathFromUtf8(pioneerRoot) / "rekordbox" / "export.pdb");
}

bool isRegularFile(const std::string &path)
{
    std::error_code ec;
    // Prefixed, since Windows calls a file past MAX_PATH not there.
    return fs::is_regular_file(infrastructure::longPathSafe(pathFromUtf8(path)), ec);
}

std::string gridInWords(application::BeatGridWriteResult::Outcome outcome)
{
    using Outcome = application::BeatGridWriteResult::Outcome;
    switch (outcome) {
    case Outcome::Written:
        return "grid written";
    case Outcome::AlreadySame:
        return "grid already the same";
    case Outcome::RowLocked:
        return "grid locked on the player, left alone";
    case Outcome::RowEditedOnEngine:
        return "grid moved on the player, left alone";
    case Outcome::CannotKeepEngines:
        return "the player's analysis could not be kept, left alone";
    case Outcome::RowNotAnalysed:
        return "row not analysed and not completed";
    case Outcome::RowUnreadable:
        return "row unreadable, left alone";
    case Outcome::NoSourceGrid:
        return "no grid";
    case Outcome::NoSampleRate:
        return "no sample rate";
    case Outcome::UnsupportedSchema:
        return "Engine library too old";
    case Outcome::NotRequested:
        return "grid not asked for";
    case Outcome::DiffersFromEngine:
        return "grid differs from the player's own";
    case Outcome::CuesOffBeat:
    case Outcome::CuesNotCompared:
        return "grid left out for Engine's cue points";  // Copy Beat Grids' only
    }
    return "grid: unknown outcome";
}

}  // namespace

ReanalyseTrackChange::ReanalyseTrackChange(std::string audioFile, std::string stickPath, QString stickRoot,
                                           QString pioneerRoot, QString enginePath,
                                           std::vector<AnalysisFileOf> analysisFiles,
                                           std::shared_ptr<const ImportAnalysis> analysis, std::string analysedKey,
                                           QString title, QString artist, int itemCountHint)
    : m_audioFile(std::move(audioFile)), m_stickPath(std::move(stickPath)), m_stickRoot(std::move(stickRoot)),
      m_pioneerRoot(std::move(pioneerRoot)), m_enginePath(std::move(enginePath)),
      m_analysisFiles(std::move(analysisFiles)), m_analysis(std::move(analysis)), m_analysedKey(std::move(analysedKey)),
      m_title(std::move(title)), m_artist(std::move(artist)), m_itemCountHint(itemCountHint)
{
    if (m_audioFile.empty() || m_stickRoot.isEmpty() || m_stickPath.empty() || m_stickPath.front() != '/') {
        throw std::invalid_argument("ReanalyseTrackChange: a file on a stick is required");
    }
    if (!m_analysis || m_analysis->beats.empty()) {
        throw std::invalid_argument("ReanalyseTrackChange: an analysis with a grid is required");
    }
    for (const AnalysisFileOf &file : m_analysisFiles) {
        if (m_pioneerRoot.isEmpty() || file.datPath.rfind("/PIONEER/", 0) != 0
            || (file.library != QLatin1String("rekordbox") && file.library != QLatin1String("onelibrary"))) {
            throw std::invalid_argument("ReanalyseTrackChange: \"" + file.datPath + "\" is no analysis file of a "
                                        "rekordbox library on this stick");
        }
    }
}

QString ReanalyseTrackChange::clockText(double ms)
{
    const bool before = ms < 0.0;
    const auto whole = static_cast<long long>(std::llround(std::abs(ms)));
    return QStringLiteral("%1%2:%3.%4")
        .arg(before ? QStringLiteral("-") : QString())
        .arg(whole / 60000)
        .arg((whole / 1000) % 60, 2, 10, QLatin1Char('0'))
        .arg(whole % 1000, 3, 10, QLatin1Char('0'));
}

QString ReanalyseTrackChange::cueLabel(domain::CuePoint::Kind kind, int hotCueNumber, bool isLoop)
{
    if (kind == domain::CuePoint::Kind::Hot) {
        return (isLoop ? QStringLiteral("Hot loop %1") : QStringLiteral("Hot cue %1")).arg(hotCueNumber);
    }
    return isLoop ? QStringLiteral("Memory loop") : QStringLiteral("Memory cue");
}

QString ReanalyseTrackChange::engineOwnCueLabel(domain::CuePoint::Kind kind, int hotCueNumber, bool isLoop)
{
    const bool mainCue = kind == domain::CuePoint::Kind::Memory && !isLoop;
    return QStringLiteral("%1 (only in Engine)")
        .arg(mainCue ? QStringLiteral("Main cue") : cueLabel(kind, hotCueNumber, isLoop));
}

QString ReanalyseTrackChange::idFor(const std::string &stickPath)
{
    return QStringLiteral("addcue:reanalyse-track:") + QString::fromStdString(editedFileKey(stickPath));
}

QString ReanalyseTrackChange::unitKeyFor(const std::string &stickPath)
{
    return QStringLiteral("reanalyse-track:") + QString::fromStdString(editedFileKey(stickPath));
}

QString ReanalyseTrackChange::id() const
{
    return idFor(m_stickPath);
}

QString ReanalyseTrackChange::owner() const
{
    // Browse stages it beside its playlist edits and imports.
    return QStringLiteral("addcue");
}

QString ReanalyseTrackChange::description() const
{
    return QStringLiteral("Analyse \"%1\" again").arg(subject());
}

QString ReanalyseTrackChange::subject() const
{
    const QString title = m_title.isEmpty() ? pathToQString(pathFromUtf8(m_audioFile).filename()) : m_title;
    return m_artist.isEmpty() ? title : title + QStringLiteral(", ") + m_artist;
}

QString ReanalyseTrackChange::unit() const
{
    return QStringLiteral("tracks");
}

QString ReanalyseTrackChange::verb() const
{
    return QStringLiteral("analysed again");
}

QStringList ReanalyseTrackChange::unitKeys() const
{
    return {id(), unitKeyFor(m_stickPath)};
}

QStringList ReanalyseTrackChange::formatsTouched() const
{
    QStringList formats;
    for (const AnalysisFileOf &file : m_analysisFiles) {
        if (!formats.contains(file.library)) {
            formats << file.library;
        }
    }
    if (!m_enginePath.isEmpty()) {
        formats << QStringLiteral("engine");
    }
    return formats;
}

std::vector<std::string> ReanalyseTrackChange::anlzFilesOf(const std::string &datPath) const
{
    const fs::path root = pathFromUtf8(m_stickRoot.toStdString());
    const std::string stem = datPath.substr(1, datPath.size() - 4);
    std::vector<std::string> files;
    for (const char *extension : {"DAT", "EXT", "2EX"}) {
        files.push_back(pathToUtf8(root / pathFromUtf8(stem + extension)));
    }
    return files;
}

std::string ReanalyseTrackChange::ledgerStickRoot() const
{
    return infrastructure::paths::normalStickRootForCatalogPath(
        (m_pioneerRoot.isEmpty() ? m_enginePath : m_pioneerRoot).toStdString());
}

std::string ReanalyseTrackChange::ledgerKey() const
{
    const std::string relative = application::stickRelativePathOf(m_audioFile, ledgerStickRoot());
    return relative.empty() ? std::string() : application::normalizedPathKey(relative);
}

namespace
{

// The analysis file at `path`; `unread` is set when it is there, or may be,
// and cannot be read whole.
infrastructure::rekordbox::FoundAnlz foundAnlzAt(const std::string &path, std::string &unread, bool *regular = nullptr)
{
    infrastructure::rekordbox::FoundAnlz found;
    const fs::path file = infrastructure::longPathSafe(pathFromUtf8(path));
    std::error_code ec;
    const fs::file_type type = fs::status(file, ec).type();
    if (regular) {
        *regular = type == fs::file_type::regular;
    }
    if (type == fs::file_type::not_found) {
        return found;
    }
    if (type != fs::file_type::regular) {
        unread = path + (ec ? ": " + ec.message() : std::string(" is not a file"));
        return found;
    }
    // All of it first: a file that gives only a part is not a damaged one.
    std::string why;
    std::optional<std::string> bytes = infrastructure::readWholeFile(pathFromUtf8(path), &why);
    if (!bytes) {
        unread = path + ": " + why;
        return found;
    }
    try {
        // Read this way a sound file is not written over once it changed.
        AnlzFile sound = AnlzFile::readRaw(path);
        if (infrastructure::rekordbox::cueListsAreWhole(sound) && infrastructure::rekordbox::gridIsWhole(sound)) {
            found.sound = std::move(sound);
            return found;
        }
    } catch (const std::exception &) {
        // Damaged: the bytes tell what is left.
    }
    return infrastructure::rekordbox::foundAnlz(std::move(*bytes));
}

}  // namespace

QStringList ReanalyseTrackChange::stickPlacesNeeded() const
{
    QStringList places;
    const std::string stickRoot = ledgerStickRoot();
    std::vector<std::string> kept;
    if (!m_analysisFiles.empty()) {
        kept.push_back(keptRekordboxAnalysisFileOf(stickRoot, ledgerKey()));
        kept.push_back(keptRekordboxRecordFileOf(stickRoot, ledgerKey()));
    }
    if (!m_enginePath.isEmpty()) {
        kept.push_back(keptEngineAnalysisFileOf(stickRoot, ledgerKey()));
    }
    for (const std::string &file : kept) {
        if (!file.empty()) {
            places << QString::fromStdString(file);
        }
    }
    return places;
}

std::vector<BackupTarget> ReanalyseTrackChange::filesToBackup(SaveContext &) const
{
    std::vector<BackupTarget> targets;
    std::set<std::string> libraries;
    for (const AnalysisFileOf &file : m_analysisFiles) {
        libraries.insert(file.library.toStdString());
        // Each noted absent where it is not there: a .2EX the track lacks
        // is made, and Undo takes it away again, as it does a missing .DAT
        // and the .EXT made with it (#362).
        for (const std::string &anlz : anlzFilesOf(file.datPath)) {
            // One that cannot be read cannot be copied: apply() sets it
            // aside instead, when the person agreed to that.
            std::string unread;
            bool regular = false;
            if (m_replacesUnreadable) {
                foundAnlzAt(anlz, unread, &regular);
            }
            if (unread.empty() || !regular) {
                targets.push_back({anlz, Label, true});
            }
        }
    }
    const std::string pioneer = m_pioneerRoot.toStdString();
    // rekordbox's analysis, kept on the stick before it is first replaced.
    if (!m_analysisFiles.empty()) {
        for (const std::string &kept : {keptRekordboxAnalysisFileOf(ledgerStickRoot(), ledgerKey()),
                                        keptRekordboxRecordFileOf(ledgerStickRoot(), ledgerKey())}) {
            if (!kept.empty()) {
                targets.push_back({kept, Label, true});
            }
        }
    }
    if (libraries.count("rekordbox") > 0) {
        targets.push_back({exportPdbUnder(pioneer), Label});
    }
    if (libraries.count("onelibrary") > 0) {
        targets.push_back({infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), Label});
    }
    if (!m_enginePath.isEmpty()) {
        targets.push_back({FormatWriteSession::databaseFileFor("engine", m_enginePath.toStdString()), Label});
        // What the analysis writer may write beside the row: the player's
        // analysis kept, and the ledger's line for the grid.
        const std::string stickRoot = ledgerStickRoot();
        if (const std::string kept = keptEngineAnalysisFileOf(stickRoot, ledgerKey()); !kept.empty()) {
            targets.push_back({kept, Label, true});
        }
        targets.push_back({beatGridLedgerFileOf(stickRoot), Label, true});
    }
    // Where the track's cues were first (#192), written before they move.
    {
        domain::Track file;
        file.filePath = m_audioFile;
        const std::string catalog = pioneer.empty() ? m_enginePath.toStdString() : pioneer;
        if (auto origins = cueOriginsBackupTarget(catalog, file, Label)) {
            targets.push_back(*origins);
        }
    }
    // The analysis ledger, which the save adds this track's analysis to.
    if (m_analysis && m_analysis->provenance) {
        if (auto ledger = analysisLedgerBackupTarget(ledgerStickRoot(), Label)) {
            targets.push_back(*ledger);
        }
    }
    return targets;
}

namespace
{

// What this save's Analyse again changes left out, for the summary: the
// tracks whose cue points stayed where they were though the person asked
// for them to move, and the tracks where a library was left as it was.
// One hook for the save, counting only the changes that landed.
struct ReanalysisNotes
{
    std::map<QString, std::string> cuesLeft;
    std::map<QString, std::string> librariesLeft;
    // The tracks left alone for want of room to keep rekordbox's analysis.
    std::map<QString, bool> noRoom;
    // The tracks left alone because Seabass cannot tell whether their grid
    // is its own: by the ledger (none kept), or by a kept original's
    // record that is missing or cannot be read.
    std::map<QString, bool> cannotTellLedger;
    std::map<QString, bool> cannotTellRecord;
    // The tracks left alone whose analysis was changed outside Seabass
    // since their original was kept.
    std::map<QString, bool> changedOutside;
    // The tracks left alone whose rows name other analysis files than the
    // ones their original was kept from.
    std::map<QString, bool> filesMoved;
    // Those of them whose rows do because Library Health put an accent right
    // in the name, which DeviceLibrary can't take (#617).
    std::map<QString, bool> accentPutRight;
    // The tracks left alone whose export.pdb rows a change earlier in the
    // save added or took away, and those a row of which names an analysis
    // file that was not the track's when it was analysed.
    std::map<QString, bool> rowsChanged;
    std::map<QString, bool> undeclaredFile;
    // The tracks left alone because a row of another audio file names one
    // of the analysis files to be written (#162): the summary's whole note,
    // naming both tracks.
    // Or, #479, why a row of the track's own library cannot be told.
    std::map<QString, QString> sharedFile;
    // The tracks left alone because a row of rekordbox's libraries cannot
    // be read, so whether another track names their analysis files is not
    // known (#176): counted, as every Analyse again of such a save meets it.
    std::map<QString, bool> cannotTellRows;
    // The tracks analysed from the readable part of damaged audio, with
    // what is said of each (damaged_audio.hpp): counted among those that
    // landed.
    std::map<QString, std::string> damagedAudio;
    // The tracks whose damaged or missing analysis file was made new, and
    // those of them that may have had cue points nothing on the stick holds
    // any more, by name (#362).
    std::map<QString, std::string> mended;
    std::map<QString, std::string> cuesMayBeMissing;
    // Those whose pads came from Engine alone, and those with cue points
    // left where they are (the key of the inner map), as rekordbox's own
    // list does not have them.
    std::map<QString, std::string> padsFromEngine;
    std::map<QString, std::map<QString, std::string>> cuesNotBroughtBack;
};

ReanalysisNotes &saveNotesOf(SaveContext &ctx)
{
    bool created = false;
    auto &notes = ctx.sharedForWholeSave<ReanalysisNotes>("track-reanalysis:notes", [&]() {
        created = true;
        return std::make_unique<ReanalysisNotes>();
    });
    if (created) {
        ctx.onAfterCommit([&ctx](const SaveContext::AfterCommit &after) {
            const auto *notes = ctx.sharedForWholeSaveIfPresent<ReanalysisNotes>("track-reanalysis:notes");
            if (notes == nullptr) {
                return;
            }
            const auto landed = [&](const std::map<QString, std::string> &of) {
                int n = 0;
                for (const auto &[id, why] : of) {
                    n += after.appliedIds.contains(id) && !after.skippedIds.contains(id) ? 1 : 0;
                }
                return n;
            };
            if (const int n = landed(notes->cuesLeft); n > 0) {
                ctx.addSummaryNote(
                    n == 1 ? QStringLiteral("The cue points of one track analysed again were left where they are: they "
                                            "changed since the review, or the libraries hold different ones.")
                           : QStringLiteral("The cue points of %1 tracks analysed again were left where they are: they "
                                            "changed since the review, or the libraries hold different ones.")
                                 .arg(n));
            }
            if (const int n = landed(notes->mended); n > 0) {
                ctx.addSummaryNote(n == 1 ? QStringLiteral("One track had a damaged or missing analysis file: Seabass "
                                                           "made a new one.")
                                          : QStringLiteral("%1 tracks had damaged or missing analysis files: Seabass "
                                                           "made new ones.")
                                                .arg(n));
            }
            // The tracks of `of` that landed, by name; empty for none.
            const auto named = [&](const std::map<QString, std::string> &of) {
                constexpr int Named = 10;
                QStringList names;
                int n = 0;
                for (const auto &[id, name] : of) {
                    if (!after.appliedIds.contains(id) || after.skippedIds.contains(id)) {
                        continue;
                    }
                    if (++n <= Named) {
                        names << QStringLiteral("\"%1\"").arg(QString::fromStdString(name));
                    }
                }
                return names.join(QStringLiteral(", "))
                    + (n > Named ? QStringLiteral(" and %1 more").arg(n - Named) : QString());
            };
            for (const auto &[where, of] : notes->cuesNotBroughtBack) {
                if (const QString which = named(of); !which.isEmpty()) {
                    ctx.addSummaryNote(
                        QStringLiteral("Some cue points of %1 were not brought back: a cue list was damaged, and "
                                       "rekordbox's own list does not have them, though %2 still does. If you did not "
                                       "delete them in rekordbox, export from rekordbox again.")
                            .arg(which, where));
                }
            }
            if (const QString which = named(notes->padsFromEngine); !which.isEmpty()) {
                ctx.addSummaryNote(
                    QStringLiteral("The hot cues of %1 were brought back from Engine, as a cue list was damaged and "
                                   "rekordbox has no other list of them on the stick. Check them: one you deleted in "
                                   "rekordbox may be back.")
                        .arg(which));
            }
            if (const QString which = named(notes->cuesMayBeMissing); !which.isEmpty()) {
                ctx.addSummaryNote(
                    QStringLiteral("Cue points may be missing from %1: the analysis file was damaged, and nothing else "
                                   "on the stick has them all. %2")
                        .arg(which, restoreMetadataBringsCuesBack()));
            }
            const auto skipped = [&](const std::map<QString, bool> &of) {
                int n = 0;
                for (const auto &[id, unused] : of) {
                    (void)unused;
                    n += after.skippedIds.contains(id) ? 1 : 0;
                }
                return n;
            };
            const int noRoom = skipped(notes->noRoom);
            if (const int n = skipped(notes->changedOutside); n > 0) {
                ctx.addSummaryNote(
                    n == 1 ? QStringLiteral("One track was not analysed again: its analysis was changed outside Seabass "
                                            "since Seabass kept its original, and Seabass leaves it alone. Removing "
                                            "the kept original in Free Up Space lets Seabass analyse it again; that "
                                            "discards the original Seabass kept.")
                           : QStringLiteral("%1 tracks were not analysed again: their analysis was changed outside "
                                            "Seabass since Seabass kept their originals, and Seabass leaves them "
                                            "alone. Removing the kept originals in Free Up Space lets Seabass analyse "
                                            "them again; that discards the originals Seabass kept.")
                                 .arg(n));
            }
            if (const int n = skipped(notes->filesMoved); n > 0) {
                ctx.addSummaryNote(
                    n == 1 ? QStringLiteral("One track was not analysed again: its rows name other analysis files than "
                                            "the ones Seabass kept its original from (a new export moved them), and "
                                            "Seabass leaves it alone. Removing the kept original in Free Up Space lets "
                                            "Seabass analyse it again; that discards the original Seabass kept.")
                           : QStringLiteral("%1 tracks were not analysed again: their rows name other analysis files "
                                            "than the ones Seabass kept their originals from (a new export moved "
                                            "them), and Seabass leaves them alone. Removing the kept originals in Free "
                                            "Up Space lets Seabass analyse them again; that discards the originals "
                                            "Seabass kept.")
                                 .arg(n));
            }
            if (const int n = skipped(notes->accentPutRight); n > 0) {
                ctx.addSummaryNote(
                    n == 1 ? QStringLiteral("One track was not analysed again, so that the original Seabass kept of it can "
                                            "still go back: Library Health put an accent in its name right, and "
                                            "DeviceLibrary, which can't take that name, keeps the old one and the old "
                                            "analysis files. The original stays kept. Undoing the save that put the name "
                                            "right brings the way back.")
                           : QStringLiteral("%1 tracks were not analysed again, so that the originals Seabass kept of them "
                                            "can still go back: Library Health put an accent in their names right, and "
                                            "DeviceLibrary, which can't take those names, keeps the old ones and the old "
                                            "analysis files. The originals stay kept. Undoing the save that put the names "
                                            "right brings the way back.")
                                 .arg(n));
            }
            if (const int n = skipped(notes->rowsChanged); n > 0) {
                ctx.addSummaryNote(
                    n == 1 ? QStringLiteral("One track was not analysed again: a change earlier in this save gave it "
                                            "other rows in rekordbox, and Seabass left it as it was. Analyse it again "
                                            "now that the save is done.")
                           : QStringLiteral("%1 tracks were not analysed again: a change earlier in this save gave "
                                            "them other rows in rekordbox, and Seabass left them as they were. "
                                            "Analyse them again now that the save is done.")
                                 .arg(n));
            }
            if (const int n = skipped(notes->undeclaredFile); n > 0) {
                ctx.addSummaryNote(
                    n == 1 ? QStringLiteral("One track was not analysed again: one of its rows in rekordbox now "
                                            "names an analysis file that was not its own when it was analysed, and "
                                            "Seabass left it as it was. Analyse it again.")
                           : QStringLiteral("%1 tracks were not analysed again: each has a row in rekordbox that "
                                            "now names an analysis file that was not its own when it was "
                                            "analysed, and Seabass left them as they were. Analyse them again.")
                                 .arg(n));
            }
            for (const auto &[id, text] : notes->sharedFile) {
                if (after.skippedIds.contains(id)) {
                    ctx.addSummaryNote(text);
                }
            }
            if (const int n = skipped(notes->cannotTellRows); n > 0) {
                ctx.addSummaryNote(
                    n == 1 ? QStringLiteral("One track was not analysed again: a row of rekordbox's libraries on the "
                                            "stick cannot be read, so Seabass cannot tell whether another track shares "
                                            "its analysis files. Check the stick for errors on a computer or export it "
                                            "from rekordbox again, then analyse the track again.")
                           : QStringLiteral("%1 tracks were not analysed again: a row of rekordbox's libraries on the "
                                            "stick cannot be read, so Seabass cannot tell whether other tracks share "
                                            "their analysis files. Check the stick for errors on a computer or export "
                                            "it from rekordbox again, then analyse the tracks again.")
                                 .arg(n));
            }
            if (const int n = skipped(notes->cannotTellRecord); n > 0) {
                ctx.addSummaryNote(
                    n == 1 ? QStringLiteral("One track was not analysed again: Seabass cannot tell whether its beat "
                                            "grid is its own: what it kept of the original analysis, or the record "
                                            "beside it, is missing or damaged. Remove the kept original in Free Up Space to let "
                                            "Seabass keep the analysis there now.")
                           : QStringLiteral("%1 tracks were not analysed again: Seabass cannot tell whether their beat "
                                            "grids are its own: what it kept of their original analyses, or the "
                                            "records beside them, are missing or damaged. Remove the kept originals in Free Up Space to let "
                                            "Seabass keep the analyses there now.")
                                 .arg(n));
            }
            if (const int n = skipped(notes->cannotTellLedger); n > 0) {
                ctx.addSummaryNote(
                    n == 1 ? QStringLiteral("One track was not analysed again: Seabass cannot tell whether its beat "
                                            "grid is its own, as its record of the tracks it analysed cannot be read. "
                                            "Check the stick for errors on a computer. Seabass's command line tool, "
                                            "seabass-cli, can move that record aside, deleting nothing, and the next "
                                            "Analyse again keeps what is there: the command to run is in Seabass's "
                                            "documentation on experimental features.")
                           : QStringLiteral("%1 tracks were not analysed again: Seabass cannot tell whether their beat "
                                            "grids are its own, as its record of the tracks it analysed cannot be "
                                            "read. Check the stick for errors on a computer. Seabass's command line "
                                            "tool, seabass-cli, can move that record aside, deleting nothing, and "
                                            "the next Analyse again keeps what is there: the command to run is in "
                                            "Seabass's documentation on experimental features.")
                                 .arg(n));
            }
            if (noRoom > 0) {
                ctx.addSummaryNote(noRoom == 1
                                       ? QStringLiteral("One track was not analysed again: the stick has no room to "
                                                        "keep the analysis rekordbox made of it first.")
                                       : QStringLiteral("%1 tracks were not analysed again: the stick has no room to "
                                                        "keep the analysis rekordbox made of them first.")
                                             .arg(noRoom));
            }
            if (const int n = landed(notes->damagedAudio); n > 0) {
                ctx.addSummaryNote(QString::fromStdString(damagedAudioNote(n)));
            }
            if (const int n = landed(notes->librariesLeft); n > 0) {
                ctx.addSummaryNote(n == 1 ? QStringLiteral("On one track analysed again a library was left as it was "
                                                           "(the log says which, and why).")
                                          : QStringLiteral("On %1 tracks analysed again a library was left as it was "
                                                           "(the log says which, and why).")
                                                .arg(n));
            }
        });
    }
    return notes;
}

// The same cue points, in any order: kind, pad, loop and places within a
// millisecond (the rounding rekordbox's files store).
bool sameCueSet(const std::vector<domain::CuePoint> &a, const std::vector<domain::CuePoint> &b)
{
    if (a.size() != b.size()) {
        return false;
    }
    std::vector<bool> taken(b.size(), false);
    for (const domain::CuePoint &cue : a) {
        bool found = false;
        for (std::size_t i = 0; i < b.size() && !found; ++i) {
            const domain::CuePoint &other = b[i];
            if (!taken[i] && other.kind == cue.kind && other.hotCueNumber == cue.hotCueNumber
                && other.isLoop == cue.isLoop && std::abs(other.positionMs - cue.positionMs) < 1.0
                && (!cue.isLoop || std::abs(other.loopEndMs - cue.loopEndMs) < 1.0)) {
                taken[i] = found = true;
            }
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

// export.pdb as the first Analyse again of a save finds it on the stick,
// read once for the save's look at each file's rows and the analysis
// files they name, by trackIdsForFile(). The rows written are looked up
// again in the save's own export.pdb before anything is written, and a
// file whose rows there are not these is left alone: a change earlier in
// the save may have added or pointed a row at it since.
struct PdbRowsByFile
{
    explicit PdbRowsByFile(const std::string &pdb)
        : writer(pdb)
    {
    }
    infrastructure::rekordbox::PdbRowWriter writer;
};

bool engineTookGrid(const application::AnalysisImportResult &result)
{
    using Outcome = application::BeatGridWriteResult::Outcome;
    return result.grid.outcome == Outcome::Written || result.grid.outcome == Outcome::AlreadySame;
}

}  // namespace

namespace
{

ReanalyseTrackChange::StepHook &stepHook()
{
    static ReanalyseTrackChange::StepHook hook;
    return hook;
}

void reached(const std::string &step)
{
    if (stepHook()) {
        stepHook()(step);
    }
}

}  // namespace

void ReanalyseTrackChange::setStepHookForTesting(StepHook hook)
{
    stepHook() = std::move(hook);
}

namespace
{

using application::CueGridMove;
using SameCue = std::function<bool(const CueGridMove &shown, const CueGridMove &move)>;

// One cue as two plans of the track see it: the same kind and loop-ness,
// on the same beat of the old grid going to the same beat of the new one
// (a loop's end too), its places within `toleranceMs`. `withPad`: a hot
// cue's pad must be the same too.
bool sameCueMove(const CueGridMove &shown, const CueGridMove &move, double toleranceMs, bool withPad)
{
    const auto near = [&](double a, double b) { return std::abs(a - b) < toleranceMs; };
    return move.kind == shown.kind && move.isLoop == shown.isLoop
           && (!withPad || move.kind != domain::CuePoint::Kind::Hot || move.hotCueNumber == shown.hotCueNumber)
           && move.beat == shown.beat && near(move.oldMs, shown.oldMs) && near(move.newMs, shown.newMs)
           && (!move.isLoop
               || (move.endBeat == shown.endBeat && near(move.oldEndMs, shown.oldEndMs)
                   && near(move.newEndMs, shown.newEndMs)));
}

// Whether every one of `shown` (the review's moves) is one of `plan`'s
// cues, moved or stayed, and every one of `plan`'s moves is one of the
// review's, moved or stayed; each cue matched once. A cue the hold at the
// track's start made a move under CueMoveMinimumMs in one plan and over
// it in the other is the same cue: its beat decides, not its amount.
// `shownMoves` may be a part of the review's moves (Engine's pads);
// `planMovesMatched` says which of the plan's moves it matched, so the
// rest can be asked about by the caller.
bool matchedAcross(const std::vector<CueGridMove> &shownMoves, const application::CueGridPlan &plan,
                   const SameCue &same, std::vector<bool> &planMovesMatched)
{
    planMovesMatched.assign(plan.moves.size(), false);
    std::vector<bool> stayedTaken(plan.stayed.size(), false);
    for (const CueGridMove &shown : shownMoves) {
        bool found = false;
        for (std::size_t i = 0; i < plan.moves.size() && !found; ++i) {
            if (!planMovesMatched[i] && same(shown, plan.moves[i])) {
                planMovesMatched[i] = found = true;
            }
        }
        for (std::size_t i = 0; i < plan.stayed.size() && !found; ++i) {
            if (!stayedTaken[i] && same(shown, plan.stayed[i])) {
                stayedTaken[i] = found = true;
            }
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

// The moves of `plan` not yet matched, each matched to one of `shown`
// (the review's cues that stayed) not taken yet.
bool restStayedInTheReview(const application::CueGridPlan &plan, std::vector<bool> &planMovesMatched,
                           const std::vector<CueGridMove> &shown, const SameCue &same)
{
    std::vector<bool> taken(shown.size(), false);
    for (std::size_t i = 0; i < plan.moves.size(); ++i) {
        if (planMovesMatched[i]) {
            continue;
        }
        for (std::size_t j = 0; j < shown.size() && !planMovesMatched[i]; ++j) {
            if (!taken[j] && same(shown[j], plan.moves[i])) {
                taken[j] = planMovesMatched[i] = true;
            }
        }
    }
    return std::find(planMovesMatched.begin(), planMovesMatched.end(), false) == planMovesMatched.end();
}

}  // namespace

std::optional<std::vector<domain::CuePoint>> ReanalyseTrackChange::engineCuesOntoNewGrid(
    const application::CueGridPlan &review, const std::vector<domain::CuePoint> &cues, const std::vector<double> &oldBeats,
    const std::vector<double> &newBeats, double toleranceMs)
{
    const auto near = [&](double a, double b) { return std::abs(a - b) < toleranceMs; };
    // Engine's pads: hot cues and hot loops, planned on their own, so that
    // its one main cue cannot make the pads' plan refuse.
    std::vector<std::size_t> padAt;
    std::vector<domain::CuePoint> pads;
    for (std::size_t i = 0; i < cues.size(); ++i) {
        if (cues[i].kind == domain::CuePoint::Kind::Hot) {
            padAt.push_back(i);
            pads.push_back(cues[i]);
        }
    }
    const application::CueGridPlan plan = application::planCueGridMoves(pads, oldBeats, newBeats);
    if (plan.verdict == application::CueGridPlan::Verdict::GridChangedTooMuch) {
        return std::nullopt;
    }
    // Every pad the review moves, on the same pad in Engine (an Engine
    // row that lacks it holds other cue points than the review showed).
    const auto byPad = [&](const CueGridMove &shown, const CueGridMove &move) {
        return sameCueMove(shown, move, toleranceMs, true);
    };
    const auto hotOf = [](const std::vector<CueGridMove> &moves) {
        std::vector<CueGridMove> hot;
        for (const CueGridMove &move : moves) {
            if (move.kind == domain::CuePoint::Kind::Hot) {
                hot.push_back(move);
            }
        }
        return hot;
    };
    std::vector<bool> matched;
    if (!matchedAcross(hotOf(review.moves), plan, byPad, matched)) {
        return std::nullopt;
    }
    // A pad of Engine's the review leaves where it is, by the same pad:
    // the hold at the track's start made it a move here and none there.
    restStayedInTheReview(plan, matched, hotOf(review.stayed), byPad);
    // Any other pad of Engine's that would move is a rekordbox memory cue
    // (or loop) Engine DJ's import put on a free pad, as the sync reads
    // it (domain/engine_cue_translation.hpp): it has to be one the review
    // moves, or leaves where it is, at the same place.
    for (std::size_t i = 0; i < plan.moves.size(); ++i) {
        if (matched[i]) {
            continue;
        }
        const CueGridMove &move = plan.moves[i];
        bool found = false;
        for (const auto *shownList : {&review.moves, &review.stayed}) {
            for (const CueGridMove &shown : *shownList) {
                found = found
                        || (shown.kind == domain::CuePoint::Kind::Memory && shown.isLoop == move.isLoop
                            && near(move.oldMs, shown.oldMs) && near(move.newMs, shown.newMs));
            }
        }
        if (!found) {
            return std::nullopt;
        }
    }
    std::vector<domain::CuePoint> moved = cues;
    const std::vector<domain::CuePoint> movedPads = application::cuesMovedOntoNewGrid(pads, plan);
    for (std::size_t i = 0; i < padAt.size(); ++i) {
        moved[padAt[i]] = movedPads[i];
    }
    // Engine's one main cue follows a memory cue the review moves from
    // its place, by what the grid moved at that beat and never before the
    // track's start; at any other place it stays, and is no reason to
    // refuse: rekordbox's several memory cues have one main cue in Engine.
    for (domain::CuePoint &cue : moved) {
        if (cue.kind != domain::CuePoint::Kind::Memory || cue.isLoop) {
            continue;
        }
        for (const CueGridMove &shown : review.moves) {
            if (shown.kind == domain::CuePoint::Kind::Memory && !shown.isLoop && near(cue.positionMs, shown.oldMs)
                && shown.beat < oldBeats.size() && shown.newBeat < newBeats.size()) {
                cue.positionMs = std::max(0.0, cue.positionMs + newBeats[shown.newBeat] - oldBeats[shown.beat]);
                break;
            }
        }
    }
    return moved;
}

namespace
{

// `now`, a cue of an Engine row moved from `was`, as Engine can hold it:
// never before its 0:00, which is at `writeShiftMs` on rekordbox's timeline
// (Track::engineCueWriteShiftMs). A cue the writer would leave out there (the
// main cue at 0:00, a loop with nothing left) stays as it was.
domain::CuePoint asEngineHolds(const domain::CuePoint &was, domain::CuePoint now, double writeShiftMs)
{
    const bool mainCue = now.kind == domain::CuePoint::Kind::Memory && !now.isLoop;
    if (mainCue && now.positionMs < writeShiftMs + application::CueMoveMinimumMs) {
        return was;
    }
    if (sameCueSet({was}, {now})) {
        return now;
    }
    now.positionMs = std::max(writeShiftMs, now.positionMs);
    if (now.isLoop) {
        now.loopEndMs = std::max(writeShiftMs, now.loopEndMs);
        return now.loopEndMs - now.positionMs < application::CueMoveMinimumMs ? was : now;
    }
    return now;
}

}  // namespace

ReanalyseTrackChange::EngineRowPlan ReanalyseTrackChange::engineRowOntoNewGrid(
    const application::CueGridPlan &review, const std::vector<domain::CuePoint> &reviewCues,
    const std::vector<domain::CuePoint> &cues, const std::vector<double> &oldBeats, const std::vector<double> &newBeats,
    double toleranceMs, double writeShiftMs)
{
    using Kind = domain::CuePoint::Kind;
    using Verdict = application::CueGridPlan::Verdict;
    const auto near = [](double a, double b) { return std::abs(a - b) < application::CueOnBeatToleranceMs; };
    const bool tooMuch = review.verdict == Verdict::GridChangedTooMuch;
    // What the review does with each of its cues; none: it stays off a beat.
    std::vector<const CueGridMove *> reviewed(reviewCues.size(), nullptr);
    for (const auto *list : {&review.moves, &review.stayed}) {
        for (const CueGridMove &move : *list) {
            if (move.cueIndex < reviewed.size()) {
                reviewed[move.cueIndex] = &move;
            }
        }
    }
    EngineRowPlan out;
    out.moved = cues;
    for (domain::CuePoint &cue : out.moved) {
        const bool mainCue = cue.kind == Kind::Memory && !cue.isLoop;
        // The cue alone: whether it is on a beat, and where that goes.
        const application::CueGridPlan alone = application::planCueGridMoves({cue}, oldBeats, newBeats);
        const CueGridMove *own = !alone.moves.empty()    ? &alone.moves.front()
                                 : !alone.stayed.empty() ? &alone.stayed.front()
                                                         : nullptr;
        const auto samePlace = [&](const domain::CuePoint &shown) {
            return shown.isLoop == cue.isLoop && near(shown.positionMs, cue.positionMs)
                   && (!cue.isLoop || near(shown.loopEndMs, cue.loopEndMs));
        };
        // The cue of the review this one is.
        std::optional<std::size_t> is;
        for (std::size_t i = 0; i < reviewCues.size() && !is && !mainCue; ++i) {
            const domain::CuePoint &shown = reviewCues[i];
            if (shown.kind == cue.kind && shown.hotCueNumber == cue.hotCueNumber && shown.isLoop == cue.isLoop
                && (samePlace(shown)
                    || (own && reviewed[i] && own->beat == reviewed[i]->beat && own->endBeat == reviewed[i]->endBeat
                        && (!cue.isLoop || own->endBeat || near(shown.loopEndMs, cue.loopEndMs))))) {
                is = i;
            }
        }
        for (std::size_t i = 0; i < reviewCues.size() && !is; ++i) {
            if (reviewCues[i].kind == Kind::Memory && samePlace(reviewCues[i])) {
                is = i;
            }
        }
        for (std::size_t i = 0; i < reviewCues.size() && !is && mainCue; ++i) {
            if (reviewCues[i].kind == Kind::Memory && !reviewCues[i].isLoop && reviewed[i]
                && std::abs(reviewCues[i].positionMs - cue.positionMs) < toleranceMs) {
                is = i;
            }
        }
        if (tooMuch) {
            if (!is && !mainCue) {
                out.ownStay.push_back(cue);
            }
            continue;
        }
        const CueGridMove *follows = is ? reviewed[*is] : own;
        if (!follows) {
            if (!is && !mainCue) {
                out.ownStay.push_back(cue);
            }
            continue;
        }
        // By what the grid moved at that beat, as far as Engine can hold
        // it; a loop's end by its own beat, or by the start's amount
        // (planCueGridMoves()).
        CueGridMove move = *follows;
        move.oldMs = cue.positionMs;
        move.newMs = move.startStays
            ? cue.positionMs
            : std::max(0.0, cue.positionMs + newBeats.at(move.newBeat) - oldBeats.at(move.beat));
        if (cue.isLoop) {
            move.oldEndMs = cue.loopEndMs;
            const std::size_t newEnd = move.endBeat ? *move.endBeat + move.newBeat - move.beat : 0;
            move.newEndMs = std::max(0.0, move.endStays ? cue.loopEndMs
                                          : move.endBeat && newEnd < newBeats.size()
                                              ? cue.loopEndMs + newBeats[newEnd] - oldBeats.at(*move.endBeat)
                                              : cue.loopEndMs + move.newMs - move.oldMs);
        }
        const auto moves = [&]() {
            return std::abs(move.newMs - move.oldMs) >= application::CueMoveMinimumMs
                   || (cue.isLoop && std::abs(move.newEndMs - move.oldEndMs) >= application::CueMoveMinimumMs);
        };
        if (!moves()) {
            continue;
        }
        domain::CuePoint to = cue;
        to.positionMs = move.newMs;
        if (cue.isLoop) {
            to.loopEndMs = move.newEndMs;
        }
        to = asEngineHolds(cue, to, writeShiftMs);
        move.newMs = to.positionMs;
        move.newEndMs = cue.isLoop ? to.loopEndMs : move.newEndMs;
        // Engine's own does not go onto the very start.
        if (!moves() || (!is && move.newMs < writeShiftMs + application::CueMoveMinimumMs)) {
            if (!is && !mainCue) {
                out.ownStay.push_back(cue);
            }
            continue;
        }
        if (!is) {
            out.own.push_back(move);
        }
        cue = to;
    }
    return out;
}

void ReanalyseTrackChange::CueReview::setEngineRows(std::vector<EngineRowCues> rows)
{
    engineRows = std::move(rows);
    engineOwnMoves.clear();
    engineOwnStay.clear();
    const double tolerance = domain::cueToleranceMsFor(oldBpm, oldBpm);
    for (const EngineRowCues &row : engineRows) {
        const EngineRowPlan planned = engineRowOntoNewGrid(plan, cues, row.cues, oldBeats, newBeats, tolerance,
                                                           row.writeShiftMs);
        for (const CueGridMove &move : planned.own) {
            if (std::none_of(engineOwnMoves.begin(), engineOwnMoves.end(), [&](const CueGridMove &known) {
                    return sameCueMove(known, move, application::CueMoveMinimumMs, true);
                })) {
                engineOwnMoves.push_back(move);
            }
        }
        for (const domain::CuePoint &cue : planned.ownStay) {
            if (std::none_of(engineOwnStay.begin(), engineOwnStay.end(),
                             [&](const domain::CuePoint &known) { return sameCueSet({known}, {cue}); })) {
                engineOwnStay.push_back(cue);
            }
        }
    }
}

bool ReanalyseTrackChange::CueReview::gridTooDifferent() const
{
    constexpr auto TooMuch = application::CueGridPlan::Verdict::GridChangedTooMuch;
    return plan.verdict == TooMuch
           || (following().moves.empty()
               && application::planCueGridMoves(engineOwnStay, oldBeats, newBeats).verdict == TooMuch);
}

application::CueGridPlan ReanalyseTrackChange::CueReview::following() const
{
    application::CueGridPlan all = plan;
    all.moves.insert(all.moves.end(), engineOwnMoves.begin(), engineOwnMoves.end());
    if (!engineOwnMoves.empty()) {
        all.verdict = application::CueGridPlan::Verdict::Moves;
    }
    return all;
}

namespace
{

// The cues of `before` that `after` (the same cues, moved) has elsewhere.
std::vector<domain::CuePoint> cuesThatMove(const std::vector<domain::CuePoint> &before,
                                           const std::vector<domain::CuePoint> &after)
{
    std::vector<domain::CuePoint> moving;
    for (std::size_t i = 0; i < before.size() && i < after.size(); ++i) {
        if (!sameCueSet({before[i]}, {after[i]})) {
            moving.push_back(before[i]);
        }
    }
    return moving;
}

}  // namespace

bool ReanalyseTrackChange::cuesMatchTheReview(const application::CueGridPlan &review,
                                              const application::CueGridPlan &plan, double toleranceMs)
{
    using Verdict = application::CueGridPlan::Verdict;
    if (plan.verdict != Verdict::Moves && plan.verdict != Verdict::NothingMoves) {
        return false;
    }
    const auto same = [&](const CueGridMove &shown, const CueGridMove &move) {
        return sameCueMove(shown, move, toleranceMs, true);
    };
    std::vector<bool> matched;
    return matchedAcross(review.moves, plan, same, matched) && restStayedInTheReview(plan, matched, review.stayed, same);
}

std::vector<RekordboxWrite> ReanalyseTrackChange::rekordboxWrites() const
{
    if (!m_written) {
        return {};
    }
    return {*m_written};
}

ChangeOutcome ReanalyseTrackChange::apply(SaveContext &ctx)
{
    m_written.reset();
    const std::string pioneer = m_pioneerRoot.toStdString();
    const std::string name = "\"" + subject().toStdString() + "\" (" + m_stickPath + ")";
    const std::string fileKey = application::normalizedPathKey(m_audioFile);
    // What was written, what was the same already, and the libraries left
    // as they were with the reason: for the log line and the outcome.
    std::vector<std::string> done;
    std::vector<std::string> same;
    std::vector<std::string> left;
    // Indices into `left` of the "no row for the file" reasons: a library
    // that simply has no row for the track is not a problem to read about
    // in the summary (#316); the log says it, the note does not.
    std::vector<std::size_t> leftNoRow;
    const auto leftNoRowWhy = [&](const std::string &why) {
        left.push_back(why);
        leftNoRow.push_back(left.size() - 1);
    };
    const auto leftAlone = [&](const std::string &why) {
        ctx.log().record(std::string(Label) + ": " + name + ": " + why);
    };
    // A track analysed from the readable part of damaged audio: said in
    // the log now, and counted in the summary if the change lands.
    if (m_analysis->damagedAudio) {
        const std::string said = damagedAudioWords(*m_analysis->damagedAudio);
        ctx.log().record(std::string(Label) + ": " + name + ": " + said);
        saveNotesOf(ctx).damagedAudio[id()] = said;
    }

    // Everything that can refuse is asked before the first write: the
    // files built and merged in memory, each against the file as it is
    // now, Engine's rows asked in a preview, and every library's cues
    // planned. A change that fails takes the save back, so nothing of it
    // may be half on the stick.
    // The rows are looked up by the name they have, the file is opened by its
    // own: an accent may be in another form there (#622).
    const KeptAudioFile onStick =
        keptAudioFile(m_audioFile, m_analysis->provenance ? m_analysis->provenance->fileSize : 0, ledgerStickRoot());
    const std::string audioFile = onStick.file.empty() ? m_audioFile : onStick.file;
    const RekordboxAnalysisFiles built = rekordboxAnalysisFilesFor(*m_analysis, audioFile, m_stickPath, 0.0);
    if (!built.files || built.beats.empty()) {
        leftAlone("left as it is: the analysis has no grid on rekordbox's timeline"
                  + (built.error.empty() ? std::string() : " (" + built.error + ")"));
        return ChangeOutcome::skip();
    }

    struct MergedFiles
    {
        std::string datPath;
        std::vector<std::string> paths;  // .DAT, .EXT, .2EX
        infrastructure::rekordbox::MergedTrackAnlzFiles merged;
        bool twoExIsNew = false;
        // Of `paths`, those that could not be read, to be set aside.
        std::array<bool, 3> unreadable{};
        // The files as they are now, for keeping rekordbox's analysis: a
        // damaged one is not among them (#362).
        infrastructure::local::KeptAnlzFileSet before;
        // What was damaged or not there, and the cues left in it.
        infrastructure::rekordbox::MendedTrackAnlz mended;
        // Whether `before` is rekordbox's analysis: its grid is in the .DAT.
        // Beside a sound one a damaged .EXT is kept as it was mended.
        bool canBeKept() const { return !mended.datMade; }
        // The cues its emptied lists are filled with.
        std::optional<std::vector<domain::CuePoint>> cues;
    };
    std::vector<MergedFiles> merges;
    // The rekordbox libraries whose every analysis file takes the new
    // analysis: only their rows get its tempo.
    std::map<QString, bool> libraryTakesIt;
    for (const AnalysisFileOf &file : m_analysisFiles) {
        auto taken = libraryTakesIt.emplace(file.library, true).first;
        const auto known = std::find_if(merges.begin(), merges.end(), [&](const MergedFiles &m) {
            return application::normalizedPathKey(m.datPath) == application::normalizedPathKey(file.datPath);
        });
        if (known != merges.end()) {
            continue;
        }
        const std::vector<std::string> paths = anlzFilesOf(file.datPath);
        // A damaged file is mended and one that is not there made (#362).
        // One that is there and whose bytes do not come, or of which that
        // cannot be told, is neither: it is left as it is.
        std::array<infrastructure::rekordbox::FoundAnlz, 3> found;
        std::string unread;
        std::array<bool, 3> unreadable{};
        for (std::size_t i = 0; i < found.size() && unread.empty(); ++i) {
            bool regular = false;
            found[i] = foundAnlzAt(paths[i], unread, &regular);
            if (!unread.empty() && regular && m_replacesUnreadable) {
                // Agreed to: as one with nothing left in it.
                leftAlone(unread + "; it is set aside and made new, as agreed");
                found[i] = infrastructure::rekordbox::foundAnlz({});
                unreadable[i] = true;
                unread.clear();
            }
        }
        if (!unread.empty()) {
            left.push_back(file.library.toStdString() + ": the analysis files at " + file.datPath
                           + " could not be read (" + unread + ")");
            taken->second = false;
            continue;
        }
        if (!found[0].sound && !found[0].damaged && !infrastructure::rekordbox::isUsualAnalysisPath(file.datPath)) {
            left.push_back(file.library.toStdString() + ": " + file.datPath + " is not on the stick");
            taken->second = false;
            continue;
        }
        MergedFiles set;
        set.datPath = file.datPath;
        set.paths = paths;
        set.unreadable = unreadable;
        try {
            set.mended = infrastructure::rekordbox::mendTrackAnlzFiles(found[0], found[1], found[2], built.files->dat,
                                                                       built.files->ext, built.files->twoEx);
            set.merged = infrastructure::rekordbox::mergeTrackAnlzFiles(set.mended.files, built.files->dat,
                                                                        built.files->ext, built.files->twoEx)
                             .value();
        } catch (const std::exception &e) {
            left.push_back(file.library.toStdString() + ": the analysis files at " + file.datPath
                           + " could not be made new (" + e.what() + ")");
            taken->second = false;
            continue;
        }
        set.twoExIsNew = !found[2].sound;
        set.before.datPath = file.datPath;
        for (const auto &[file, bytes] : {std::pair{&found[0], &set.before.dat}, std::pair{&found[1], &set.before.ext},
                                          std::pair{&found[2], &set.before.twoEx}}) {
            if (file->sound) {
                *bytes = file->sound->toBytes();
            }
        }
        if (found[0].sound && found[1].damaged) {
            // What was whole in it, and the new waveforms for those that
            // were not: they show the same audio, and a restore takes the
            // file as it is kept, all but its cue lists. Not the new grid.
            AnlzFile ext = *set.mended.files.ext;
            for (const auto &section : set.merged.files.ext->sections) {
                const bool there = std::any_of(ext.sections.begin(), ext.sections.end(),
                                               [&](const auto &one) { return one.fourcc == section.fourcc; });
                if (!there && section.rawBytes.starts_with("PWV")) {
                    ext.sections.push_back(section);
                }
            }
            set.before.ext = ext.toBytes();
        }
        merges.push_back(std::move(set));
    }
    // A library that names a file that could not take it keeps its rows as
    // they are; its other files are not written either.
    std::vector<MergedFiles> toWrite;
    for (const MergedFiles &m : merges) {
        bool wanted = false;
        for (const AnalysisFileOf &file : m_analysisFiles) {
            wanted = wanted
                     || (libraryTakesIt[file.library]
                         && application::normalizedPathKey(file.datPath) == application::normalizedPathKey(m.datPath));
        }
        if (wanted) {
            toWrite.push_back(m);
        }
    }
    const double bpm = m_analysis->bpm;
    const bool toDeviceLibrary = libraryTakesIt.count(QStringLiteral("rekordbox")) > 0
                                 && libraryTakesIt[QStringLiteral("rekordbox")];
    const bool toOneLibrary = libraryTakesIt.count(QStringLiteral("onelibrary")) > 0
                              && libraryTakesIt[QStringLiteral("onelibrary")];
    const bool hasEngine = !m_enginePath.isEmpty()
                           && isRegularFile(FormatWriteSession::databaseFileFor("engine", m_enginePath.toStdString()));
    auto &catalogs = LibraryCatalogCache::instance();
    // For the analysis ledger: the grids the libraries are left with, and
    // whether a row took the analyser's key.
    std::string engineGridLeft;
    bool keyWritten = false;

    // The audio file as it is now: a size that cannot be read leaves the
    // track alone (nothing could tell the file kept for from another), and
    // so does a file that is not the size it was analysed at (the
    // analysis is of another file). Every grid Analyse again writes is
    // then one the analysis ledger records, which is how a later Analyse
    // again or a restore knows it for Seabass's.
    std::error_code sizeEc;
    std::uint64_t audioSize = 0;
    {
        // MSVC's file_size() gives a folder 0 bytes, no error: asked
        // first, so a folder where the file was is a size that cannot be
        // read on every platform, not a file of another size (#208).
        const fs::path audioPath = pathFromUtf8(audioFile);
        const fs::file_status audioStatus = fs::status(audioPath, sizeEc);
        if (!sizeEc && !fs::is_regular_file(audioStatus)) {
            sizeEc = std::make_error_code(fs::is_directory(audioStatus) ? std::errc::is_a_directory : std::errc::invalid_argument);
        }
        if (!sizeEc) {
            audioSize = fs::file_size(audioPath, sizeEc);
        }
    }
    if (sizeEc) {
        leftAlone("left as it is, nothing written: the size of its audio file cannot be read ("
                  + sizeEc.message() + ")");
        return ChangeOutcome::skip();
    }
    if (m_analysis->provenance && audioSize != m_analysis->provenance->fileSize) {
        leftAlone("left as it is, nothing written: its audio file changed since it was analysed ("
                  + std::to_string(audioSize) + " bytes now, " + std::to_string(m_analysis->provenance->fileSize)
                  + " when analysed): analyse it again");
        return ChangeOutcome::skip();
    }

    // A library whose only row for the file may be another's (#479): the
    // track is left alone in all of them, before anything is written.
    // Beside the file's own such a row stays as it is, which the summary
    // says.
    std::set<std::string> besideNotTold;
    const auto notTold = [&](const char *library) {
        leftAlone("left as it is, nothing written: the stick does not tell which file a row of " + std::string(library)
                  + " means");
        saveNotesOf(ctx).sharedFile[id()] =
            QStringLiteral("\"%1\" was not analysed again: %2. %3")
                .arg(subject(), rowNotToldWhy({library}), rowNotToldAdvice(QStringLiteral("analyse the track again")));
        return ChangeOutcome::skip();
    };

    try {
        // Engine's rows, read from the save's own copy of m.db (a scratch
        // copy in a large save), and what the writer would do to each.
        struct EngineRow
        {
            std::int64_t id = 0;
            domain::Track track;
            application::RekordboxAnalysis analysis;
            application::AnalysisImportOptions options;
            application::AnalysisImportResult preview;
        };
        std::vector<EngineRow> engineRows;
        FormatWriteSession *engineSession = nullptr;
        const std::string stickRoot = ledgerStickRoot();
        const std::string key = ledgerKey();
        learnTwoTracks(ctx, m_pioneerRoot.toStdString(), m_enginePath.toStdString(), m_audioFile);
        if (hasEngine) {
            engineSession = &sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), m_itemCountHint, Label);
            infrastructure::engine::LibdjinteropEngineReader reader(engineSession->writeRoot());
            reader.setAudioRoot(engineSession->realRoot());
            // A row with no stored rate (one the player has not analysed)
            // is read at the file's own rate, which the analysis decoded,
            // not at 44.1 kHz: a 48 kHz file's cues would read 8.8% late.
            const double fileRate = static_cast<double>(m_analysis->waveform.sampleRateHz);
            if (audioFile != m_audioFile) {
                // Engine's cues are read and written with the lead-in of the
                // file, asked for by the name the rows have (#50).
                useAudioFileAs(ctx, m_enginePath.toStdString(), m_audioFile, audioFile);
                useSaveRates(ctx, reader, m_enginePath.toStdString());
            }
            reader.setSampleRateSource([fileRate](const std::string &) {
                return fileRate > 0.0 ? std::optional<double>(fileRate) : std::nullopt;
            });
            const auto &ledger = saveBeatGridLedger(ctx, stickRoot);
            infrastructure::engine::EngineTrackFileIndex::Spellings spellings;
            auto &ask = askWhoseRow(ctx);
            const auto engineIds = sharedEngineTrackFiles(ctx, *engineSession).idsForFile(m_audioFile, spellings, &ask);
            if (ask.unsure) {
                if (engineIds.empty()) {
                    return notTold("engine");
                }
                besideNotTold.insert("engine");
            }
            for (const std::int64_t id : engineIds) {
                EngineRow row;
                row.id = id;
                row.track = reader.readTrack(std::to_string(id)).value_or(domain::Track{});
                row.analysis.beats = built.beats;
                row.analysis.threeBandPreview = built.files->threeBandPreview;
                row.analysis.colourPreview = built.files->colourPreview;
                row.analysis.scrollEntries = built.files->scrollEntries;
                if (bpm > 0.0) {
                    row.analysis.bpm = bpm;
                }
                // Only into a row with no key: the writer puts it in when it
                // completes the row, and never on one the player analysed.
                if (!m_analysedKey.empty() && row.track.key.empty()) {
                    if (const auto parsed = infrastructure::engine::parseRekordboxKey(m_analysedKey)) {
                        row.analysis.key = static_cast<int>(*parsed);
                    }
                }
                row.options.fileSampleRateHz = static_cast<double>(m_analysis->waveform.sampleRateHz);
                row.options.fileIsMp3 = built.isMp3;
                row.options.fileSampleCount = built.sampleCount;
                row.options.fileCountRequired = !built.isMp3;
                row.options.tempoWithGrid = true;
                row.options.keepKey = key;
                if (const auto own = ledger.find(key); !key.empty() && own != ledger.end()) {
                    row.options.ownGridFingerprint = own->second;
                }
                application::AnalysisImportOptions preview = row.options;
                preview.previewOnly = true;
                row.preview = engineAnalysisWriterFor(ctx, *engineSession, stickRoot)
                                  .importAnalysis(std::to_string(id), row.analysis, preview);
                engineRows.push_back(std::move(row));
            }
            if (engineRows.empty()) {
                leftNoRowWhy("Engine: it has no row for the file");
            }
        }

        // The rows of rekordbox's two libraries for the file, as they are
        // now. Every analysis file they name was declared for backup when
        // the change was staged; a row named since (a library rewritten in
        // between) could have its files written with no backup behind
        // them, so the change leaves the track alone.
        //
        // Read for this file alone, never the whole catalog (a playlist of
        // hundreds would read the stick's catalogs and every track's cues
        // once per track): DeviceLibrary's rows by file from one pass over
        // export.pdb for the whole save, each row's analysis file from the
        // save's index of them, OneLibrary's rows from the save's writer,
        // and the cues from the analysis files as they are on the stick
        // now, which is what a cue change earlier in this save left.
        struct RowCues
        {
            std::string sourceId;
            std::vector<domain::CuePoint> cues;
            bool unreadable = false;
            // The analysis file the row names, as its catalog spells it.
            std::string analysisFile;
        };
        std::vector<RowCues> deviceLibraryRows;
        // export.pdb's rows of the file whose analysis files were looked
        // at: the only rows that get its tempo and key.
        std::vector<std::uint32_t> pdbIdsLookedAt;
        std::vector<RowCues> oneLibraryRows;
        std::set<std::string> declaredFiles;
        for (const AnalysisFileOf &of : m_analysisFiles) {
            for (const std::string &file : anlzFilesOf(of.datPath)) {
                declaredFiles.insert(application::normalizedPathKey(file));
            }
        }
        // A row of export.pdb whose file_path or analyze_path cannot be
        // read: which rows are the track's, or which name its analysis
        // files, is not known (#176). The track is left alone, nothing
        // written, and the rest of the save goes on.
        const auto cannotTell = [&](const std::string &what) {
            leftAlone("left as it is, nothing written: Seabass cannot tell which rows are its own or name its "
                      "analysis files, as a row of rekordbox's libraries cannot be read (" + what + ")");
            saveNotesOf(ctx).cannotTellRows[id()] = true;
            return ChangeOutcome::skip();
        };
        const auto undeclared = [&](const std::string &file) {
            leftAlone("left as it is, nothing written: a row now names the analysis file " + file
                      + ", which was not one of the track's when it was analysed");
            saveNotesOf(ctx).undeclaredFile[id()] = true;
            return ChangeOutcome::skip();
        };
        if (!pioneer.empty() && isRegularFile(exportPdbUnder(pioneer))) {
            const auto &byFile = ctx.sharedForWholeSave<PdbRowsByFile>(
                "track-reanalysis:pdb-rows:" + application::normalizedPathKey(pioneer),
                [&]() { return std::make_unique<PdbRowsByFile>(exportPdbUnder(pioneer)); });
            std::vector<std::uint32_t> ids;
            try {
                auto &ask = askWhoseRow(ctx);
                ids = byFile.writer.trackIdsForFile(pioneer, m_audioFile, &ask);
                if (ask.unsure) {
                    if (ids.empty()) {
                        return notTold("rekordbox");
                    }
                    besideNotTold.insert("rekordbox");
                }
                // A row whose analyze_path cannot be read, the track's own
                // included: asked here, through the writer's index, before
                // the paths are looked up one row at a time (#176).
                byFile.writer.checkTrackStringsReadable();
            } catch (const std::exception &e) {
                return cannotTell(e.what());
            }
            pdbIdsLookedAt = ids;
            if (!ids.empty()) {
                const auto *index = sharedAnlzPathIndex(ctx, m_pioneerRoot);
                const auto source = infrastructure::rekordbox::anlzSourceForPioneerRoot(pioneer);
                for (const std::uint32_t id : ids) {
                    const std::optional<std::string> analyzePath =
                        index ? index->pathFor(id) : infrastructure::rekordbox::findAnlzPathForTrackId(pioneer, id);
                    RowCues row{std::to_string(id), {}, false, analyzePath.value_or(std::string())};
                    if (analyzePath && !analyzePath->empty()) {
                        for (const std::string &file : anlzFilesOf(*analyzePath)) {
                            if (isRegularFile(file) && declaredFiles.count(application::normalizedPathKey(file)) == 0) {
                                return undeclared(*analyzePath);
                            }
                        }
                        try {
                            row.cues = infrastructure::rekordbox::readAnalysisFileCues(*source, *analyzePath)
                                           .value_or(std::vector<domain::CuePoint>{});
                        } catch (const infrastructure::rekordbox::AnalysisFileUnreadable &) {
                            row.unreadable = true;
                        }
                    }
                    deviceLibraryRows.push_back(std::move(row));
                }
            }
        }
        if (!pioneer.empty() && infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneer)) {
            auto &writer = sharedOneLibraryWriter(ctx, pioneer);
            std::vector<std::int64_t> ids;
            try {
                auto &ask = askWhoseRow(ctx);
                ids = writer.contentIdsForFile(m_audioFile, ask);
                if (ask.unsure) {
                    if (ids.empty()) {
                        return notTold("onelibrary");
                    }
                    besideNotTold.insert("onelibrary");
                }
            } catch (const infrastructure::onelibrary::OneLibraryRowMissing &) {
                // No row: nothing of OneLibrary's to compare.
            }
            if (!ids.empty()) {
                for (const std::string &file : writer.cueFilesForPath(m_audioFile)) {
                    if (declaredFiles.count(application::normalizedPathKey(file)) == 0) {
                        return undeclared(file);
                    }
                }
            }
            for (const std::int64_t id : ids) {
                RowCues row{std::to_string(id), {}, false, {}};
                try {
                    row.analysisFile = writer.analysisPathOf(id).value_or(std::string());
                    row.cues = writer.analysisFileCuesOf(id).value_or(std::vector<domain::CuePoint>{});
                } catch (const std::exception &) {
                    row.unreadable = true;
                }
                oneLibraryRows.push_back(std::move(row));
            }
        }

        // The rows of a set that lost no cue hold what is left in it: each
        // library's own reader gives up on such files in its own way, and
        // the two would seem to differ (#362).
        for (const MergedFiles &m : toWrite) {
            if (!m.mended.listsToFill || m.mended.cuesLost()) {
                continue;
            }
            for (auto *rows : {&deviceLibraryRows, &oneLibraryRows}) {
                for (RowCues &row : *rows) {
                    if (application::normalizedPathKey(row.analysisFile) == application::normalizedPathKey(m.datPath)) {
                        row.cues = m.mended.cues;
                        row.unreadable = false;
                    }
                }
            }
        }

        // The cues for the lists that were not whole (#362): what is left
        // of the set's own, else from the track's other analysis files,
        // OneLibrary's cue table, or Engine.
        std::string mendedCuesMayBeMissing;
        std::string mendedFromEngine;
        std::vector<std::pair<std::string, QString>> mendedNotTaken;
        for (MergedFiles &m : toWrite) {
            if (!m.mended.listsToFill) {
                continue;
            }
            std::vector<std::vector<domain::CuePoint>> rekordboxHas;
            // How many of them are analysis files; the rest are OneLibrary's.
            std::size_t analysisFiles = 0;
            for (const MergedFiles &other : toWrite) {
                // A sound set has no cues read yet; its rows have.
                if (&other != &m && other.mended.listsToFill && !other.mended.cuesLost()) {
                    rekordboxHas.push_back(other.mended.cues);
                }
            }
            const std::string own = application::normalizedPathKey(m.datPath);
            for (const auto *rows : {&deviceLibraryRows, &oneLibraryRows}) {
                for (const RowCues &row : *rows) {
                    const std::string at = application::normalizedPathKey(row.analysisFile);
                    const bool sound = std::any_of(toWrite.begin(), toWrite.end(), [&](const MergedFiles &other) {
                        return !other.mended.listsToFill && application::normalizedPathKey(other.datPath) == at;
                    });
                    if (at != own && sound && !row.unreadable) {
                        rekordboxHas.push_back(row.cues);
                    }
                }
            }
            analysisFiles = rekordboxHas.size();
            if (m.mended.cuesLost() && !oneLibraryRows.empty()) {
                try {
                    const auto &tables = ctx.sharedForWholeSave<infrastructure::onelibrary::OneLibraryCueTables>(
                        "track-reanalysis:cue-tables:" + application::normalizedPathKey(pioneer), [&]() {
                            return std::make_unique<infrastructure::onelibrary::OneLibraryCueTables>(pioneer);
                        });
                    for (const RowCues &row : oneLibraryRows) {
                        const auto &table = tables.of(std::stoll(row.sourceId));
                        std::vector<domain::CuePoint> cues;
                        for (const domain::CueTableEntry &entry : table) {
                            if (entry.understood()) {
                                cues.push_back(entry.cue);
                            }
                        }
                        if (cues.size() == table.size()) {
                            rekordboxHas.push_back(std::move(cues));
                        }
                    }
                } catch (const std::exception &e) {
                    leftAlone(std::string("OneLibrary's cue table could not be read for its lost cue points (")
                              + e.what() + ")");
                }
            }
            std::optional<std::vector<domain::CuePoint>> engineHas;
            for (const EngineRow &row : engineRows) {
                if ((!engineHas || engineHas->empty()) && !row.track.cuesDamaged) {
                    engineHas = row.track.cues;
                }
            }
            infrastructure::rekordbox::RescuedCues rescued =
                infrastructure::rekordbox::rescueCues(m.mended, rekordboxHas, engineHas);
            if (rescued.mayBeMissing) {
                mendedCuesMayBeMissing += (mendedCuesMayBeMissing.empty() ? "" : ", ") + m.datPath;
            }
            if (rescued.fromEngine) {
                mendedFromEngine += (mendedFromEngine.empty() ? "" : ", ") + m.datPath;
            }
            if (rescued.leftInPlace || rescued.leftInEngine) {
                const QString where = rescued.leftInEngine          ? QStringLiteral("Engine")
                    : *rescued.leftInPlace < analysisFiles ? QStringLiteral("another analysis file of the track")
                                                           : QStringLiteral("Device Library Plus");
                mendedNotTaken.emplace_back(m.datPath, where);
            }
            m.cues = std::move(rescued.cues);
        }

        // The cue part, all or nothing across the libraries (see the class
        // comment): every library that holds cues for the file planned
        // against the review's grids, before anything is written. Each is
        // compared for the kinds it can hold.
        struct RekordboxCues
        {
            std::string sourceId;
            std::vector<domain::CuePoint> moved;
        };
        std::vector<RekordboxCues> deviceLibraryCues;
        std::optional<std::vector<domain::CuePoint>> oneLibraryCues;
        std::vector<std::pair<std::int64_t, std::vector<domain::CuePoint>>> engineCues;
        std::vector<application::CueGridMove> movedForLog;
        // Engine's own cues that stay off a beat, for the log.
        std::vector<std::string> engineOwnStayed;
        bool cuesMove = false;
        // The switch and whose it is, read once for the whole change.
        const int cueSwitch = m_cueSwitch.load();
        if (isOn(cueSwitch) && m_cueReview.following().verdict == application::CueGridPlan::Verdict::Moves) {
            const double tolerance = domain::cueToleranceMsFor(m_cueReview.oldBpm, m_cueReview.oldBpm);
            std::string whyNot;
            const auto refuse = [&](const std::string &why) {
                if (whyNot.empty()) {
                    whyNot = why;
                }
            };
            const auto rekordboxSide = [&](const std::string &library, const RowCues &track)
                -> std::optional<std::vector<domain::CuePoint>> {
                if (track.unreadable) {
                    refuse(library + "'s cue points could not be read");
                    return std::nullopt;
                }
                if (track.cues.empty()) {
                    return std::nullopt;
                }
                const application::CueGridPlan plan =
                    application::planCueGridMoves(track.cues, m_cueReview.oldBeats, m_cueReview.newBeats);
                if (!cuesMatchTheReview(m_cueReview.plan, plan, tolerance)) {
                    refuse(library + " holds other cue points than the review showed");
                    return std::nullopt;
                }
                if (plan.moves.empty()) {
                    // Each cue the review moves is within a millisecond of
                    // its new place here already.
                    return std::nullopt;
                }
                if (movedForLog.empty()) {
                    movedForLog = plan.moves;
                }
                return application::cuesMovedOntoNewGrid(track.cues, plan);
            };
            // Not the cues the review was made of, or not read for it.
            for (const MergedFiles &m : toWrite) {
                if (m.mended.extMade && m.mended.listsToFill) {
                    refuse("its analysis file was damaged");
                }
            }
            // A library that holds cues and keeps its old grid: its cues
            // belong to that grid, and the others' cannot leave them.
            const auto keepsOldGrid = [&](const char *library, const std::vector<RowCues> &rows) {
                for (const RowCues &row : rows) {
                    if (!row.cues.empty()) {
                        refuse(std::string(library) + " keeps its old grid, and its cue points with it");
                    }
                }
            };
            // One file's rows share its cues on a player: rows that hold
            // different sets cannot be given one moved set, nor one
            // library's set written over the other's, which would take away
            // the cues only the other holds. The ordinary case, both
            // libraries naming the same analysis file, agrees by itself.
            const auto oneSet = [&](const std::vector<RowCues> &rows, const char *which) {
                for (const RowCues &row : rows) {
                    if (!sameCueSet(row.cues, rows.front().cues)) {
                        refuse(std::string("its ") + which + " rows hold different cue points");
                    }
                }
            };
            oneSet(deviceLibraryRows, "DeviceLibrary");
            oneSet(oneLibraryRows, "OneLibrary");
            if (!deviceLibraryRows.empty() && !oneLibraryRows.empty()
                && !sameCueSet(deviceLibraryRows.front().cues, oneLibraryRows.front().cues)) {
                refuse("DeviceLibrary and OneLibrary hold different cue points");
            }
            if (toDeviceLibrary) {
                for (const RowCues &track : deviceLibraryRows) {
                    if (auto moved = rekordboxSide("DeviceLibrary", track)) {
                        deviceLibraryCues.push_back({track.sourceId, std::move(*moved)});
                    }
                }
            } else {
                keepsOldGrid("DeviceLibrary", deviceLibraryRows);
            }
            if (toOneLibrary) {
                for (const RowCues &track : oneLibraryRows) {
                    if (auto moved = rekordboxSide("OneLibrary", track)) {
                        oneLibraryCues = std::move(*moved);
                    }
                }
            } else {
                keepsOldGrid("OneLibrary", oneLibraryRows);
            }
            for (const EngineRow &row : engineRows) {
                // Some of its cues may have been read: writing those would
                // take the others away (#263).
                if (row.track.cuesDamaged) {
                    refuse("Engine's cue points could not be read");
                    continue;
                }
                if (row.track.cues.empty()) {
                    continue;
                }
                if (!engineTookGrid(row.preview)) {
                    refuse("Engine keeps its own grid (" + gridInWords(row.preview.grid.outcome) + ")");
                    continue;
                }
                // The row as the review read it. Its cues that move are
                // compared with those, so what differs from rekordbox's
                // did so then (#260). A row changed since is held to
                // rekordbox's cues instead: an edit earlier in this save
                // may have made them the same.
                const auto then = std::find_if(m_cueReview.engineRows.begin(), m_cueReview.engineRows.end(),
                                               [&](const auto &r) { return r.id == std::to_string(row.id); });
                std::optional<std::vector<domain::CuePoint>> moved;
                const double writeShift = row.track.engineCueWriteShiftMs;
                const auto planned = [&](const std::vector<domain::CuePoint> &cues, double shift) {
                    return engineRowOntoNewGrid(m_cueReview.plan, m_cueReview.cues, cues, m_cueReview.oldBeats,
                                                m_cueReview.newBeats, tolerance, shift);
                };
                EngineRowPlan now = planned(row.track.cues, writeShift);
                if (then != m_cueReview.engineRows.end()
                    && sameCueSet(cuesThatMove(then->cues, planned(then->cues, then->writeShiftMs).moved),
                                  cuesThatMove(row.track.cues, now.moved))) {
                    moved = std::move(now.moved);
                    for (const domain::CuePoint &cue : now.ownStay) {
                        engineOwnStayed.push_back(
                            "Engine id " + std::to_string(row.id) + ": "
                            + engineOwnCueLabel(cue.kind, cue.hotCueNumber, cue.isLoop).toStdString() + " stays at "
                            + clockText(cue.positionMs).toStdString());
                    }
                } else {
                    moved = engineCuesOntoNewGrid(m_cueReview.plan, row.track.cues, m_cueReview.oldBeats,
                                                  m_cueReview.newBeats, tolerance);
                    for (std::size_t i = 0; moved && i < moved->size(); ++i) {
                        moved->at(i) = asEngineHolds(row.track.cues[i], moved->at(i), writeShift);
                    }
                }
                if (!moved) {
                    refuse("Engine holds other cue points than the review showed");
                } else if (!sameCueSet(*moved, row.track.cues)) {
                    engineCues.emplace_back(row.id, std::move(*moved));
                }
            }
            if (movedForLog.empty() && !engineCues.empty()) {
                movedForLog = m_cueReview.plan.moves;
            }
            cuesMove = whyNot.empty() && (!movedForLog.empty() || !engineCues.empty());
            if (!cuesMove) {
                const std::string why = whyNot.empty() ? "no library holds the cue points the review showed" : whyNot;
                leftAlone("cue points left where they are, though moving them was asked for: " + why);
                saveNotesOf(ctx).cuesLeft[id()] = why;
            }
        }

        // The cue points this change moves, each as it will write it, for
        // the kept entry: Restore moves back only these, to where they
        // were, and only those still where this put them.
        std::vector<infrastructure::local::KeptCueMove> cueMovesMade;
        if (cuesMove) {
            const auto movesBetween = [&](const char *library, const std::vector<domain::CuePoint> &before,
                                          const std::vector<domain::CuePoint> &after) {
                for (std::size_t i = 0; i < before.size() && i < after.size(); ++i) {
                    const domain::CuePoint &was = before[i];
                    const domain::CuePoint &now = after[i];
                    if (std::abs(now.positionMs - was.positionMs) < application::CueMoveMinimumMs
                        && (!was.isLoop || std::abs(now.loopEndMs - was.loopEndMs) < application::CueMoveMinimumMs)) {
                        continue;
                    }
                    infrastructure::local::KeptCueMove move;
                    move.library = library;
                    move.hot = was.kind == domain::CuePoint::Kind::Hot;
                    move.pad = move.hot ? was.hotCueNumber : 0;
                    move.loop = was.isLoop;
                    move.oldMs = was.positionMs;
                    move.newMs = now.positionMs;
                    move.oldEndMs = was.isLoop ? was.loopEndMs : 0.0;
                    move.newEndMs = was.isLoop ? now.loopEndMs : 0.0;
                    // Only Engine's: two memory cues of rekordbox's may
                    // share a place, and each has its own move back.
                    if (move.library != "engine"
                        || std::find(cueMovesMade.begin(), cueMovesMade.end(), move) == cueMovesMade.end()) {
                        cueMovesMade.push_back(move);
                    }
                }
            };
            if (!deviceLibraryCues.empty()) {
                for (const RowCues &row : deviceLibraryRows) {
                    if (row.sourceId == deviceLibraryCues.front().sourceId) {
                        movesBetween("rekordbox", row.cues, deviceLibraryCues.front().moved);
                        break;
                    }
                }
            } else if (oneLibraryCues && !oneLibraryRows.empty()) {
                movesBetween("rekordbox", oneLibraryRows.front().cues, *oneLibraryCues);
            }
            // Each Engine row's: two rows of the file need not hold the
            // same cues (a move both make is recorded once).
            for (const auto &[id, moved] : engineCues) {
                for (const EngineRow &row : engineRows) {
                    if (row.id == id) {
                        movesBetween("engine", row.track.cues, moved);
                        break;
                    }
                }
            }
        }

        // Where each cue was before Seabass first moved it (#192), beside
        // the kept entry's moves (which Restore original analysis reads):
        // recorded once, just before the first write (the kept entry or
        // the analysis files), after every check that could leave the
        // track alone. Every row whose cues move gets lines of its own
        // analysis file; Engine's on its own timeline. Kept for the end
        // of the save, and dropped if the change does not land
        // (recordCueMoves()). A record that cannot be read leaves this
        // track alone, never the rest of the save.
        bool originsRecorded = false;
        const auto recordOrigins = [&]() -> std::optional<ChangeOutcome> {
            if (!cuesMove || originsRecorded) {
                return std::nullopt;
            }
            originsRecorded = true;
            try {
                domain::Track file;
                file.filePath = m_audioFile;
                std::vector<std::string> writes;
                for (const MergedFiles &m : toWrite) {
                    writes.push_back(m.datPath);
                }
                std::vector<std::string> own;
                for (const RowCues &row : oneLibraryRows) {
                    own.push_back(row.analysisFile);
                }
                // The OneLibrary rows the mirror writes into although no
                // DeviceLibrary row names their file: `cues` over theirs.
                const auto oneLibraryLines = [&](const std::vector<std::string> &device,
                                                 const std::vector<domain::CuePoint> &cues) {
                    for (const std::string &dat : oneLibraryFilesMovedAlong(own, device, writes)) {
                        for (const RowCues &row : oneLibraryRows) {
                            if (row.analysisFile == dat) {
                                recordCueMoves(ctx, pioneer, file, cueOriginsLibraryOf("onelibrary", dat), row.cues,
                                               cues, "analyse-again");
                                break;
                            }
                        }
                    }
                };
                if (!deviceLibraryCues.empty()) {
                    std::vector<std::string> device;
                    for (const RowCues &row : deviceLibraryRows) {
                        device.push_back(row.analysisFile);
                    }
                    for (const RekordboxCues &moved : deviceLibraryCues) {
                        for (const RowCues &row : deviceLibraryRows) {
                            if (row.sourceId == moved.sourceId) {
                                recordCueMoves(ctx, pioneer, file, cueOriginsLibraryOf("rekordbox", row.analysisFile),
                                               row.cues, moved.moved, "analyse-again");
                                break;
                            }
                        }
                    }
                    if (toOneLibrary) {
                        oneLibraryLines(device, deviceLibraryCues.front().moved);
                    }
                } else if (oneLibraryCues) {
                    oneLibraryLines({}, *oneLibraryCues);
                }
                for (const auto &[row, moved] : engineCues) {
                    const auto before = std::find_if(engineRows.begin(), engineRows.end(),
                                                      [&](const EngineRow &r) { return r.id == row; });
                    if (before == engineRows.end()) {
                        continue;
                    }
                    const double shift =
                        engineAnalysisWriterFor(ctx, *engineSession, stickRoot).cueTimelineShiftMs(std::to_string(row));
                    recordCueMoves(ctx, m_enginePath.toStdString(), file, "engine",
                                   onEngineTimeline(before->track.cues, shift), onEngineTimeline(moved, shift),
                                   "analyse-again");
                }
            } catch (const std::exception &e) {
                // Nothing written yet: the track alone is left as it is.
                leftAlone(std::string("left as it is, nothing written: where its cue points were first could not be "
                                      "recorded (") + e.what() + ")");
                ctx.addSummaryNote(QStringLiteral("\"%1\" was left alone: where its cue points were first could not be "
                                                  "recorded.").arg(subject()));
                return ChangeOutcome::skip();
            }
            return std::nullopt;
        };

        // rekordbox's own analysis, kept on the stick before anything of
        // it is replaced (kept_analysis_save.hpp, keepOriginalDecision()):
        // the analysis files as they are, and the tempo and key of every
        // row about to get the new tempo. A grid that is Seabass's (the
        // analysis ledger's, or one Seabass wrote since it kept the
        // original) has nothing to keep, and an original kept already
        // stays: Restore original analysis returns to what rekordbox made.
        std::optional<infrastructure::rekordbox::PdbRowWriter> pdbRows;
        FormatWriteSession *rekordboxSession = nullptr;
        if (toDeviceLibrary) {
            rekordboxSession = &sharedFormatWriteSession(ctx, "rekordbox", pioneer, m_itemCountHint, Label);
            pdbRows.emplace(exportPdbUnder(rekordboxSession->writeRoot()));
            // The rows to be written, in the save's own export.pdb, are the
            // rows looked at above, or nothing is written: a row added or
            // pointed at the file earlier in this save would get the new
            // tempo over a grid in analysis files nobody looked at, and a
            // row gone would leave the files written for a row that is not
            // there.
            std::vector<std::uint32_t> toWriteIds;
            try {
                toWriteIds = pdbRows->trackIdsForFile(pioneer, m_audioFile, &askWhoseRow(ctx));
            } catch (const std::exception &e) {
                return cannotTell(e.what());
            }
            std::vector<std::uint32_t> lookedAt = pdbIdsLookedAt;
            std::sort(toWriteIds.begin(), toWriteIds.end());
            std::sort(lookedAt.begin(), lookedAt.end());
            if (toWriteIds != lookedAt) {
                leftAlone("left as it is, nothing written: its rows in export.pdb changed in this save since they "
                          "were looked at (" + std::to_string(lookedAt.size()) + " then, "
                          + std::to_string(toWriteIds.size()) + " now)");
                saveNotesOf(ctx).rowsChanged[id()] = true;
                return ChangeOutcome::skip();
            }
        }
        // No row of another audio file may name a file about to be written
        // (#162), as Restore original analysis refuses it: that track's
        // grid and waveform would change with this one's, its tempo and
        // key would not, and the summary would name this track alone. The
        // track's own rows are the ones looked at above; export.pdb is the
        // save's own where rekordbox's rows are written, else as the first
        // Analyse again of the save found it. That copy is enough today: a
        // row that names an analysis file other rows name can only be one
        // the stick came with, as no change of Seabass points a row at an
        // existing analysis file (PdbRowWriter::addTrack() refuses one, and
        // no change rewrites an analyze_path), so a change earlier in the
        // save cannot have made one.
        if (!toWrite.empty() && !pioneer.empty()) {
            std::vector<std::string> datPaths;
            for (const MergedFiles &m : toWrite) {
                datPaths.push_back(m.datPath);
            }
            std::vector<std::int64_t> ownContentIds;
            for (const RowCues &row : oneLibraryRows) {
                ownContentIds.push_back(std::stoll(row.sourceId));
            }
            const infrastructure::rekordbox::PdbRowWriter *pdb = pdbRows ? &*pdbRows : nullptr;
            if (!pdb && isRegularFile(exportPdbUnder(pioneer))) {
                pdb = &ctx.sharedForWholeSave<PdbRowsByFile>(
                              "track-reanalysis:pdb-rows:" + application::normalizedPathKey(pioneer),
                              [&]() { return std::make_unique<PdbRowsByFile>(exportPdbUnder(pioneer)); })
                           .writer;
            }
            std::optional<RowOfAnotherFile> another;
            try {
                another = rowOfAnotherFileNaming(
                    datPaths, pioneer, m_audioFile, pdb, pdbIdsLookedAt,
                    infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneer) ? &sharedOneLibraryWriter(ctx, pioneer)
                                                                                         : nullptr,
                    ownContentIds);
            } catch (const std::exception &e) {
                return cannotTell(e.what());
            }
            if (another) {
                leftAlone("left as it is, nothing written: a row in "
                          + std::string(another->library == "rekordbox" ? "export.pdb" : "exportLibrary.db")
                          + " of another audio file ("
                          + (another->audioFile.empty() ? std::string("it names none") : another->audioFile)
                          + ") names its analysis file " + another->datPath
                          + ", and that track's beat grid and waveform would change with it");
                saveNotesOf(ctx).sharedFile[id()] =
                    QStringLiteral("\"%1\" was not analysed again: another track, %2, names the same analysis file in "
                                   "%3, and analysing \"%1\" again would change that track's beat grid and waveform "
                                   "too. Seabass left both as they are.")
                        .arg(subject(), rowOfAnotherFileWords(*another),
                             another->library == "rekordbox" ? QStringLiteral("DeviceLibrary")
                                                             : QStringLiteral("Device Library Plus"));
                return ChangeOutcome::skip();
            }
        }
        // The record of the track's kept original, as this change leaves it
        // before anything of the track is written (nullopt: none kept).
        std::optional<infrastructure::local::KeptRekordboxRecord> keptRecord;
        if (!toWrite.empty() && !key.empty()) {
            auto &keptStore = saveKeptRekordboxStore(ctx, stickRoot);
            auto found = keptStore.find(key);
            if (found.status == infrastructure::local::KeptRekordboxAnalysisLookup::Status::Found) {
                std::vector<std::string> rowDats;
                bool allKnown = true;
                for (const auto *rows : {&deviceLibraryRows, &oneLibraryRows}) {
                    for (const RowCues &row : *rows) {
                        rowDats.push_back(row.analysisFile);
                        allKnown = allKnown && !(row.unreadable && row.analysisFile.empty());
                    }
                }
                if (allKnown) {
                    keptFollowsItsTrack(found.entry, rowDats, m_stickPath, stickRoot);
                }
            }
            if (found.status == infrastructure::local::KeptRekordboxAnalysisLookup::Status::Damaged) {
                leftAlone("left as it is, nothing written: what Seabass kept of rekordbox's analysis of it cannot "
                          "be read (" + found.error + "), and the analysis there now is not replaced while it "
                          "cannot be kept");
                saveNotesOf(ctx).cannotTellRecord[id()] = true;
                return ChangeOutcome::skip();
            }
            const infrastructure::local::KeptRekordboxAnalysis *kept =
                found.status == infrastructure::local::KeptRekordboxAnalysisLookup::Status::Found ? &found.entry
                                                                                                   : nullptr;
            const auto recorded = kept ? keptStore.findRecord(key) : infrastructure::local::KeptRekordboxRecordLookup{};
            const infrastructure::local::KeptRekordboxRecord *record =
                recorded.status == infrastructure::local::KeptRekordboxRecordLookup::Status::Found ? &recorded.record
                                                                                                    : nullptr;
            const auto gridOfBytes = [](const std::optional<std::string> &bytes, const std::string &what) {
                return bytes ? infrastructure::rekordbox::pqtzGridFingerprint(AnlzFile::fromBytes(*bytes, what))
                             : std::string();
            };
            // With an original kept, the files about to be written are the
            // ones it was kept from: rows that name others now (a new
            // export moved them, or an accent put right in the name moved
            // OneLibrary's alone) would leave the kept original with no way
            // back once they are written.
            if (kept) {
                std::set<std::string> keptPaths;
                for (const auto &set : kept->files) {
                    keptPaths.insert(application::normalizedPathKey(set.datPath));
                }
                // DeviceLibrary's row names a kept file, and has the song
                // under another spelling than OneLibrary's, which names
                // another file (#617). A new export gives both one name.
                const auto accentPutRight = [&] {
                    const auto namesOf = [&](const char *library, const std::vector<RowCues> &rows, bool ofKept) {
                        std::set<std::string> ids;
                        for (const RowCues &row : rows) {
                            if (!row.analysisFile.empty()
                                && (keptPaths.count(application::normalizedPathKey(row.analysisFile)) > 0) == ofKept) {
                                ids.insert(row.sourceId);
                            }
                        }
                        std::set<std::string> names;
                        if (!ids.empty()) {
                            for (const auto &[rowId, file] : filesNamedNow(ctx, library, pioneer)) {
                                if (ids.count(std::to_string(rowId)) > 0) {
                                    names.insert(file);
                                }
                            }
                        }
                        return names;
                    };
                    const std::set<std::string> old = namesOf("rekordbox", deviceLibraryRows, true);
                    const std::set<std::string> now = old.empty() ? old : namesOf("onelibrary", oneLibraryRows, false);
                    return !now.empty()
                           && std::none_of(now.begin(), now.end(), [&](const std::string &name) { return old.count(name) > 0; });
                };
                for (const MergedFiles &m : toWrite) {
                    if (keptPaths.count(application::normalizedPathKey(m.datPath)) == 0) {
                        if (accentPutRight()) {
                            leftAlone("left as it is, nothing written: OneLibrary has its name with an accent put right "
                                      "and names " + m.datPath + ", DeviceLibrary keeps the old name and the files "
                                      "Seabass kept its original from, and writing both would leave the kept original "
                                      "with no way back; undoing the save that put the name right brings it back");
                            saveNotesOf(ctx).accentPutRight[id()] = true;
                            return ChangeOutcome::skip();
                        }
                        leftAlone("left as it is, nothing written: its rows name other analysis files now (" + m.datPath
                                  + ") than the ones Seabass kept its original from (a new export moved them), and "
                                    "writing them would leave the kept original with no way back; removing the kept "
                                    "original in Free Up Space lets Seabass analyse it again, and discards the "
                                    "original Seabass kept");
                        saveNotesOf(ctx).filesMoved[id()] = true;
                        return ChangeOutcome::skip();
                    }
                }
            }
            // Decided on every file this writes, each against its own kept
            // original: one file that cannot be told, or that was changed
            // outside Seabass, leaves the whole track alone.
            const std::string gridNow = gridOfBytes(toWrite.front().before.dat, toWrite.front().datPath);
            std::vector<std::string> gridsNew;
            KeepOriginal decision = KeepOriginal::Nothing;
            std::string changedIn;
            bool notKept = false;
            for (const MergedFiles &m : toWrite) {
                const std::string fileGridNow = gridOfBytes(m.before.dat, m.datPath);
                infrastructure::local::KeptRekordboxAnalysis keptFile;
                if (kept) {
                    for (const auto &set : kept->files) {
                        if (application::normalizedPathKey(set.datPath) == application::normalizedPathKey(m.datPath)) {
                            keptFile.originalGrid = gridOfBytes(set.dat, "the kept " + set.datPath);
                        }
                    }
                }
                // What is in a damaged file is no analysis to keep, and no
                // sign of one changed outside Seabass: an original kept
                // earlier stays, and without one nothing is kept.
                notKept = notKept
                    || (!m.canBeKept() && !kept && !isSeabassRekordboxGrid(ctx, stickRoot, fileGridNow, record));
                const KeepOriginal one = !m.canBeKept()
                    ? (kept && record ? KeepOriginal::KeptStays : KeepOriginal::Nothing)
                    : keepOriginalDecision(fileGridNow, isSeabassRekordboxGrid(ctx, stickRoot, fileGridNow, record),
                                         ledgerBelieved(ctx, stickRoot), kept ? &keptFile : nullptr, record);
                if (one == KeepOriginal::CannotTell || decision == KeepOriginal::CannotTell) {
                    decision = KeepOriginal::CannotTell;
                } else if (one == KeepOriginal::ChangedOutside || decision == KeepOriginal::ChangedOutside) {
                    if (decision != KeepOriginal::ChangedOutside) {
                        changedIn = "its beat grid in " + m.datPath;
                    }
                    decision = KeepOriginal::ChangedOutside;
                } else if (one == KeepOriginal::KeepNow || decision == KeepOriginal::KeepNow) {
                    decision = KeepOriginal::KeepNow;
                } else {
                    decision = one;
                }
                const std::string fileGridNew = infrastructure::rekordbox::pqtzGridFingerprint(*m.merged.files.dat);
                if (!fileGridNew.empty()
                    && std::find(gridsNew.begin(), gridsNew.end(), fileGridNew) == gridsNew.end()) {
                    gridsNew.push_back(fileGridNew);
                }
            }
            if (decision == KeepOriginal::KeepNow
                && std::any_of(toWrite.begin(), toWrite.end(), [](const MergedFiles &m) { return !m.canBeKept(); })) {
                decision = KeepOriginal::Nothing;
                notKept = true;
            }
            if (notKept) {
                done.push_back("rekordbox's analysis not kept, as one of its files was damaged or missing; "
                               "exporting the track from rekordbox again brings its analysis back");
            }
            if (decision == KeepOriginal::CannotTell) {
                if (kept) {
                    leftAlone("left as it is, nothing written: Seabass cannot tell whether its beat grid is its own, "
                              "since the record of the grids Seabass wrote, kept beside its original analysis, "
                              + (recorded.status == infrastructure::local::KeptRekordboxRecordLookup::Status::None
                                     ? std::string("is missing")
                                     : "cannot be read (" + recorded.error + ")"));
                    saveNotesOf(ctx).cannotTellRecord[id()] = true;
                } else {
                    leftAlone("left as it is, nothing written: Seabass cannot tell whether its beat grid is Seabass's "
                              "own or rekordbox's, since the analysis ledger that would tell is damaged or cannot be "
                              "read and nothing else on the stick knows the grid");
                    saveNotesOf(ctx).cannotTellLedger[id()] = true;
                }
                return ChangeOutcome::skip();
            }
            if (decision == KeepOriginal::ChangedOutside) {
                leftAlone("left as it is, nothing written: " + changedIn
                          + " was changed outside Seabass since Seabass kept its original (it is neither that "
                            "original nor a grid Seabass wrote), and Seabass leaves it alone; removing the kept "
                            "original in Free Up Space lets Seabass analyse it again, and discards the original "
                            "Seabass kept");
                saveNotesOf(ctx).changedOutside[id()] = true;
                return ChangeOutcome::skip();
            }
            if (decision == KeepOriginal::KeptStays) {
                // The kept original stays; the grid this writes goes into
                // its record before the .DAT, and what this moves of the
                // cues into the entry, a cue moved again carried on from
                // its first place.
                infrastructure::local::KeptRekordboxRecord next = *record;
                for (const std::string &gridNew : gridsNew) {
                    if (std::find(next.seabassGrids.begin(), next.seabassGrids.end(), gridNew)
                        == next.seabassGrids.end()) {
                        next.seabassGrids.push_back(gridNew);
                    }
                }
                if (auto refused = recordOrigins()) {
                    return *refused;
                }
                if (!cueMovesMade.empty()) {
                    infrastructure::local::KeptRekordboxAnalysis entry = *kept;
                    entry.cueMoves = withCueMoves(entry.cueMoves, cueMovesMade);
                    keptStore.keep(entry, next);
                } else if (!(next == *record)) {
                    keptStore.keepRecord(next);
                }
                keptRecord = next;
            }
            if (decision == KeepOriginal::KeepNow) {
                infrastructure::local::KeptRekordboxAnalysis entry;
                entry.cueMoves = cueMovesMade;
                entry.pathKey = key;
                entry.stickPath = m_stickPath;
                entry.audioFileSize = audioSize;
                entry.audioFileMtimeUnix = fileMtimeUnixOf(audioFile).value_or(0);
                entry.originalGrid = gridNow;
                infrastructure::local::KeptRekordboxRecord next;
                next.pathKey = key;
                // A ledger moved aside or reset may have known this grid for
                // Seabass's: what is kept is the analysis that was there.
                next.originKnown = !ledgerIncomplete(ctx, stickRoot);
                next.seabassGrids = gridsNew;
                std::uint64_t keptBytes = 0;
                for (const MergedFiles &m : toWrite) {
                    entry.files.push_back(m.before);
                    for (const auto *bytes : {&m.before.dat, &m.before.ext, &m.before.twoEx}) {
                        keptBytes += *bytes ? (*bytes)->size() : 0;
                    }
                }
                if (pdbRows) {
                    for (const std::uint32_t row : pdbIdsLookedAt) {
                        if (const auto values = pdbRows->trackTempoAndKeyId(row)) {
                            entry.rows.push_back({"rekordbox", row, values->tempo, values->keyId, values->keyName});
                        }
                    }
                }
                if (toOneLibrary) {
                    for (const auto &row : sharedOneLibraryWriter(ctx, pioneer).tempoAndKeyIdsForPath(m_audioFile)) {
                        entry.rows.push_back({"onelibrary", row.contentId, row.bpmx100, row.keyId, row.keyName});
                    }
                }
                // Room for it, asked before the first write: the analysis
                // files' own sizes, which the deflated entry stays under.
                // Free space that cannot be read is not "no room": the
                // write fails cleanly if it really does not fit.
                const std::optional<std::uint64_t> room = stickBytesAvailable(stickRoot);
                // And after it, room to put this save back (#470).
                const std::uint64_t needed = keptBytes + std::max(KeepReserveBytes, ctx.roomKeptForPutBack());
                if (room && *room < needed) {
                    leftAlone("left as it is, nothing written: the stick has no room to keep rekordbox's analysis "
                              "of it first (about " + std::to_string(needed / 1024)
                              + " kB needed, " + std::to_string(*room / 1024) + " kB free)");
                    saveNotesOf(ctx).noRoom[id()] = true;
                    return ChangeOutcome::skip();
                }
                if (auto refused = recordOrigins()) {
                    return *refused;
                }
                keptStore.keep(entry, next);
                keptRecord = next;
                done.push_back(next.originKnown ? "rekordbox's analysis kept first"
                                                : "the analysis on the stick kept first (who made it is not known: the "
                                                  "analysis ledger had been moved aside)");
            }
        }

        if (auto refused = recordOrigins()) {
            return *refused;
        }
        // The writes, each library told to the catalog cache as it lands.
        for (const MergedFiles &m : toWrite) {
            const auto &files = m.merged.files;
            for (std::size_t i = 0; i < m.paths.size(); ++i) {
                if (m.unreadable[i]) {
                    const std::string aside = ctx.setAside(m.paths[i], Label);
                    done.push_back("could not be read, set aside as " + aside);
                } else if (m_replacesUnreadable && fs::exists(infrastructure::longPathSafe(pathFromUtf8(m.paths[i])))) {
                    // Unreadable when the save began, and readable now.
                    ctx.backupOnce(m.paths[i], Label);
                }
            }
            reached("files-set-aside");
            if (m.mended.datMade) {
                std::error_code ec;
                fs::create_directories(infrastructure::longPathSafe(pathFromUtf8(m.paths[0]).parent_path()), ec);
            }
            files.dat->writeRaw(m.paths[0]);
            if (files.ext) {
                files.ext->writeRaw(m.paths[1]);
            }
            if (m.twoExIsNew) {
                if (!infrastructure::writeFileDurablyAtomic(m.paths[2], files.twoEx->toBytes())) {
                    return ChangeOutcome::failure(
                        QStringLiteral("Could not write the analysis file %1%2.")
                            .arg(QString::fromStdString(m.paths[2]),
                                 QString::fromStdString(infrastructure::lastReplaceNote())));
                }
            } else {
                files.twoEx->writeRaw(m.paths[2]);
            }
            if (m.cues) {
                // Every list from the same cues, a kept entry's bytes as
                // they were: some players read only the older lists.
                infrastructure::rekordbox::RekordboxCueWriter writer(pioneer);
                writer.setNamesNewCues(true);
                writer.writeCuesToAnalysisFile(m.datPath, *m.cues,
                                               infrastructure::rekordbox::RekordboxCueWriter::Rewrite::OnlyIfChanged);
            }
            if (m.mended.datMade || m.mended.extMade || (m.mended.twoExMade && m.before.dat)) {
                std::string which;
                for (const auto &[made, name] : {std::pair{m.mended.datMade, ".DAT"}, std::pair{m.mended.extMade, ".EXT"},
                                                 std::pair{m.mended.twoExMade, ".2EX"}}) {
                    which += made ? std::string(which.empty() ? "" : ", ") + name : std::string();
                }
                done.push_back("damaged or missing, made new: " + which
                               + (m.cues ? ", with " + std::to_string(m.cues->size()) + " cue point(s)" : ""));
                saveNotesOf(ctx).mended[id()] = subject().toStdString();
            }
            done.push_back("analysis files " + m.datPath + (m.twoExIsNew ? " (.2EX made)" : "")
                           + (m.merged.phrasesKept ? ", phrases kept"
                              : m.merged.phrasesRemoved ? ", phrases taken out (they counted the old grid's beats)"
                                                        : ""));
        }
        if (!mendedCuesMayBeMissing.empty()) {
            leftAlone("cue points may be missing from " + mendedCuesMayBeMissing
                      + ": a cue list in it was damaged, and nothing else on the stick can tell what was in it");
            saveNotesOf(ctx).cuesMayBeMissing[id()] = subject().toStdString();
        }
        if (!mendedFromEngine.empty()) {
            leftAlone("a cue list in " + mendedFromEngine + " was damaged, rekordbox has no other list of it on the "
                      "stick, and its hot cues were taken from Engine");
            saveNotesOf(ctx).padsFromEngine[id()] = subject().toStdString();
        }
        for (const auto &[file, where] : mendedNotTaken) {
            leftAlone("a cue list in " + file + " was damaged; rekordbox's own list does not have the cue points that "
                      + where.toStdString() + " still has, so they were not brought back");
            saveNotesOf(ctx).cuesNotBroughtBack[where][id()] = subject().toStdString();
        }
        if (!toWrite.empty()) {
            catalogs.invalidateWithOneLibraryMirror("rekordbox", pioneer);
        }

        if (toDeviceLibrary) {
            FormatWriteSession &session = *rekordboxSession;
            infrastructure::rekordbox::PdbRowWriter &rows = *pdbRows;
            // The rows whose analysis files were looked at above, which
            // the save's export.pdb lists for the file as well (checked
            // before the first write).
            const std::vector<std::uint32_t> &ids = pdbIdsLookedAt;
            int keys = 0;
            for (const std::uint32_t row : ids) {
                bool rowTookKey = false;
                rows.setTrackTempoAndKey(row, bpm, m_analysedKey, &rowTookKey);
                keys += rowTookKey ? 1 : 0;
            }
            if (!ids.empty()) {
                if (!rows.commit()) {
                    return ChangeOutcome::failure(QString::fromStdString(rows.notWrittenText(subject().toStdString())));
                }
                session.noteItemApplied();
                catalogs.invalidate("rekordbox", pioneer);
                keyWritten = keyWritten || keys > 0;
                done.push_back("export.pdb: tempo of " + std::to_string(ids.size()) + " row(s)"
                               + (keys > 0 ? ", key " + m_analysedKey + " into " + std::to_string(keys)
                                                 + " that named none"
                                           : ", keys left as they are"));
            } else {
                leftNoRowWhy("DeviceLibrary: export.pdb has no row for it any more");
            }
        }
        if (toOneLibrary) {
            ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), Label);
            try {
                int keys = 0;
                const int rows =
                    sharedOneLibraryWriter(ctx, pioneer).setTempoAndKeyForPath(m_audioFile, bpm, m_analysedKey, &keys);
                catalogs.invalidateWithOneLibraryMirror("onelibrary", pioneer);
                keyWritten = keyWritten || keys > 0;
                done.push_back("exportLibrary.db: tempo of " + std::to_string(rows) + " row(s)"
                               + (keys > 0 ? ", key " + m_analysedKey + " into " + std::to_string(keys)
                                                 + " that named none"
                                           : ", keys left as they are"));
            } catch (const infrastructure::onelibrary::OneLibraryRowMissing &) {
                leftNoRowWhy("OneLibrary: exportLibrary.db has no row for it any more");
            }
        }

        std::set<std::int64_t> engineRowsOnNewGrid;
        bool keptEngineByThis = false;
        for (const EngineRow &row : engineRows) {
            // A row whose grid stays (locked or moved on the player, its
            // own analysis not to be kept, unreadable) is left whole: a
            // new overview under the DJ's grid would be half an analysis.
            if (!engineTookGrid(row.preview) && !row.preview.completedRow) {
                left.push_back("Engine id " + std::to_string(row.id) + ": " + gridInWords(row.preview.grid.outcome));
                continue;
            }
            reached("engine-grid:" + std::to_string(row.id));
            const application::AnalysisImportResult written =
                engineAnalysisWriterFor(ctx, *engineSession, stickRoot)
                    .importAnalysis(std::to_string(row.id), row.analysis, row.options);
            using Outcome = application::BeatGridWriteResult::Outcome;
            const bool gridWritten = written.grid.outcome == Outcome::Written;
            const bool waveformWritten = written.waveform == application::AnalysisImportResult::Waveform::Written;
            if (engineTookGrid(written)) {
                recordGridInLedgerAfterCommit(ctx, stickRoot, id(), key, written.grid.gridFingerprint);
                engineRowsOnNewGrid.insert(row.id);
                if (engineGridLeft.empty()) {
                    engineGridLeft = written.grid.gridFingerprint;
                }
            }
            // A row the writer completed takes the key it was handed.
            keyWritten = keyWritten || (written.completedRow && row.analysis.key.has_value());
            keptEngineByThis = keptEngineByThis || written.keptEngineAnalysis;
            const std::string what = "Engine id " + std::to_string(row.id) + ": " + gridInWords(written.grid.outcome)
                                     + (written.completedRow ? ", row completed" : "")
                                     + (written.tempoWritten ? ", tempo written" : "")
                                     + (waveformWritten ? ", waveform written" : "")
                                     + (written.keptEngineAnalysis ? ", the player's analysis kept first" : "");
            if (gridWritten || waveformWritten || written.tempoWritten || written.completedRow) {
                engineSession->noteItemApplied();
                done.push_back(what);
            } else if (written.grid.outcome == Outcome::AlreadySame) {
                same.push_back(what);
            } else {
                left.push_back(what);
            }
        }
        if (!engineRows.empty()) {
            catalogs.invalidate("engine", m_enginePath.toStdString());
        }
        // The player's analysis this kept, in the record of rekordbox's
        // kept original: Restore puts it back with rekordbox's, and only it.
        if (keptRecord && keptEngineByThis) {
            const auto engineKept = infrastructure::local::StickKeptEngineAnalysisStore(pathFromUtf8(stickRoot)).find(key);
            if (engineKept.status == application::KeptEngineAnalysisLookup::Status::Found) {
                infrastructure::local::KeptRekordboxRecord next = *keptRecord;
                next.engineKept = keptEngineOriginalFingerprint(engineKept.entry);
                saveKeptRekordboxStore(ctx, stickRoot).keepRecord(next);
                keptRecord = next;
            }
        }

        // Every grid of every library is written by now, and the cues come
        // last. An Engine row whose cues the plan moves has to have taken
        // the new grid for real, not only in the preview: one that did not
        // would keep cues on a grid that stayed while the others moved, so
        // the change fails, and the save goes back whole.
        if (cuesMove) {
            for (const auto &[row, moved] : engineCues) {
                (void)moved;
                if (engineRowsOnNewGrid.count(row) == 0) {
                    return ChangeOutcome::failure(
                        QStringLiteral("Engine's row %1 for %2 did not take the new grid its moved cue points belong to.")
                            .arg(row)
                            .arg(subject()));
                }
            }
        }

        if (cuesMove) {
            // A move the threshold turned on, not the person, is said to
            // be one.
            if (const int under = std::max(cueSwitch, 0); under > 0) {
                done.push_back("its cue points moved on their own, every move under " + std::to_string(under) + " ms");
            }
            const auto said = [&](const std::string &library) {
                for (const application::CueGridMove &move : movedForLog) {
                    std::string line = library + ": moved "
                                       + cueLabel(move.kind, move.hotCueNumber, move.isLoop).toStdString() + " from "
                                       + clockText(move.oldMs).toStdString() + " to "
                                       + clockText(move.newMs).toStdString();
                    if (move.isLoop) {
                        line += " (its end from " + clockText(move.oldEndMs).toStdString() + " to "
                                + clockText(move.newEndMs).toStdString() + ")";
                    }
                    done.push_back(line);
                }
            };
            // The analysis files written by now, every library's: the
            // OneLibrary rows naming any of them, whatever spelling of the
            // audio path they store, are one cue list with this row
            // (contentIdsSharingFiles()); found by the path alone, a row in
            // another spelling kept the cue table it had (#166).
            std::vector<std::string> written;
            for (const MergedFiles &m : toWrite) {
                for (const std::string &file : m.paths) {
                    written.push_back(file);
                }
            }
            if (!deviceLibraryCues.empty()) {
                // Every row's own files: two rows naming two analysis files
                // each take the move. The files are declared in
                // filesToBackup(); the writer reads them as written above.
                infrastructure::rekordbox::RekordboxCueWriter writer(pioneer, sharedAnlzPathIndex(ctx, m_pioneerRoot));
                for (const RekordboxCues &row : deviceLibraryCues) {
                    writer.writeHotCues(row.sourceId, row.moved);
                    reached("rekordbox-cues:" + row.sourceId);
                }
                if (toOneLibrary) {
                    const QString failed =
                        mirrorCuesToSharingRowsOrExplain(sharedOneLibraryWriter(ctx, pioneer), m_audioFile, written,
                                                          deviceLibraryCues.front().moved, ctx, Label,
                                                          QStringLiteral("move the cue points"));
                    if (!failed.isEmpty()) {
                        return ChangeOutcome::failure(failed);
                    }
                }
                catalogs.invalidateWithOneLibraryMirror("rekordbox", pioneer);
                catalogs.invalidateWithOneLibraryMirror("onelibrary", pioneer);
                m_written = RekordboxWrite{m_audioFile, deviceLibraryCues.front().moved, std::nullopt};
                for (const RowCues &row : deviceLibraryRows) {
                    if (row.sourceId == deviceLibraryCues.front().sourceId) {
                        m_written->cuesBefore = row.cues;
                    }
                }
                said(toOneLibrary ? "DeviceLibrary and OneLibrary" : "DeviceLibrary");
            } else if (oneLibraryCues) {
                const QString failed =
                    mirrorCuesToSharingRowsOrExplain(sharedOneLibraryWriter(ctx, pioneer), m_audioFile, written,
                                                      *oneLibraryCues, ctx, Label, QStringLiteral("move the cue points"));
                if (!failed.isEmpty()) {
                    return ChangeOutcome::failure(failed);
                }
                catalogs.invalidateWithOneLibraryMirror("onelibrary", pioneer);
                m_written = RekordboxWrite{m_audioFile, *oneLibraryCues, std::nullopt};
                m_written->cuesBefore = oneLibraryRows.back().cues;  // the row the set was made of
                said("OneLibrary");
            }
            if (m_written) {
                m_written->cuesMoved = true;
                for (const EngineRow &row : engineRows) {
                    const auto moved = std::find_if(engineCues.begin(), engineCues.end(),
                                                    [&](const auto &cues) { return cues.first == row.id; });
                    m_written->addEngineMoved(row.track.cues, moved == engineCues.end() ? row.track.cues : moved->second);
                }
            }
            if (!engineCues.empty()) {
                for (const auto &[row, moved] : engineCues) {
                    engineAnalysisWriterFor(ctx, *engineSession, stickRoot).writeHotCues(std::to_string(row), moved);
                    reached("engine-cues:" + std::to_string(row));
                    // What Engine itself moved: its pads, and its main cue
                    // only where it followed a memory cue.
                    const auto before = std::find_if(engineRows.begin(), engineRows.end(),
                                                      [&](const EngineRow &r) { return r.id == row; });
                    for (std::size_t i = 0; before != engineRows.end() && i < moved.size()
                                            && i < before->track.cues.size();
                         ++i) {
                        const domain::CuePoint &was = before->track.cues[i];
                        if (std::abs(moved[i].positionMs - was.positionMs) >= application::CueMoveMinimumMs
                            || (was.isLoop && std::abs(moved[i].loopEndMs - was.loopEndMs) >= application::CueMoveMinimumMs)) {
                            done.push_back("Engine id " + std::to_string(row) + ": moved "
                                           + (was.kind == domain::CuePoint::Kind::Memory
                                                  ? std::string(was.isLoop ? "main loop" : "main cue")
                                                  : cueLabel(was.kind, was.hotCueNumber, was.isLoop).toStdString())
                                           + " from " + clockText(was.positionMs).toStdString() + " to "
                                           + clockText(moved[i].positionMs).toStdString());
                        }
                    }
                }
                engineSession->noteItemApplied();
                catalogs.invalidate("engine", m_enginePath.toStdString());
            }
            done.insert(done.end(), engineOwnStayed.begin(), engineOwnStayed.end());
        }

        // The analysis ledger: what made the analysis, of the file as it
        // was analysed, and the grids the libraries were left with, the
        // rekordbox one read back from the analysis files as they are on
        // the stick now. A change that writes nothing is a skip, and the
        // save records no entry for it.
        if (m_analysis->provenance) {
            // The ledger never costs a save: a file that cannot be read
            // back gives "-".
            std::string rekordboxGridLeft;
            for (const MergedFiles &m : toWrite) {
                if (rekordboxGridLeft.empty()) {
                    std::string problem;
                    rekordboxGridLeft = ledgerGridOfAnalysisFile(m.paths[0], &problem);
                    if (!problem.empty()) {
                        ctx.log().record(std::string(Label) + ": " + m_stickPath
                                         + ": the grid in its analysis file could not be read for the analysis ledger ("
                                         + problem + "); recorded as none");
                    }
                }
            }
            std::error_code ec;
            const std::uintmax_t sizeNow = fs::file_size(pathFromUtf8(audioFile), ec);
            const std::string stickRootForLedger = ledgerStickRoot();
            const std::string pathKey = analysisLedgerKeyOf(m_audioFile, stickRootForLedger);
            if (ec || sizeNow != m_analysis->provenance->fileSize || pathKey.empty()) {
                leftAlone("not recorded in the analysis ledger: the file on the stick is not the one analysed, or "
                          "has no place under the stick's root");
            } else {
                recordAnalysisAfterCommit(ctx, stickRootForLedger, id(),
                                          analysisLedgerEntry(pathKey, *m_analysis->provenance, sizeNow,
                                                              m_analysis->provenance->fileMtimeUnix, rekordboxGridLeft,
                                                              engineGridLeft, m_analysedKey, keyWritten),
                                          Label);
            }
        }
    } catch (const infrastructure::engine::UnknownEngineRateError &) {
        throw;  // the save puts back what this change wrote and goes on (#433)
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }

    const auto joined = [](const std::vector<std::string> &parts) {
        std::string line;
        for (const std::string &part : parts) {
            line += (line.empty() ? "" : "; ") + part;
        }
        return line;
    };
    if (done.empty()) {
        leftAlone("left as it is, nothing written"
                  + (left.empty() && same.empty() ? std::string(": no library on the stick had an analysis of it to replace")
                                                  : ": " + joined(left) + (left.empty() || same.empty() ? "" : "; ")
                                                        + joined(same)));
        return ChangeOutcome::skip();
    }
    if (!left.empty()) {
        // The note names only the reasons worth reading about: a library
        // with no row for the track is normal (the track is in another
        // library's on the stick), so it gives no note (#316).
        std::vector<std::string> noteworthy;
        for (std::size_t i = 0; i < left.size(); ++i) {
            if (std::find(leftNoRow.begin(), leftNoRow.end(), i) == leftNoRow.end()) {
                noteworthy.push_back(left[i]);
            }
        }
        if (!noteworthy.empty()) {
            saveNotesOf(ctx).librariesLeft[id()] = joined(noteworthy);
        }
    }
    ctx.log().record(std::string(Label) + ": analysed " + name + " again, " + QString::number(bpm, 'f', 2).toStdString()
                     + " BPM, analysed key " + (m_analysedKey.empty() ? std::string("none") : m_analysedKey) + ": "
                     + joined(done) + (same.empty() ? "" : "; " + joined(same))
                     + (left.empty() ? "" : "; left as it was: " + joined(left)));
    noteRowsNotTold(ctx, subject(), besideNotTold);
    return ChangeOutcome::success();
}

// The strip of the review for one cue or loop: the new analysis's
// waveform a few beats either side of it, both grids, and the cue's old
// and new place, all on rekordbox's timeline and given from the strip's
// first column (in ms), so the view only draws.
QVariantMap ReanalyseTrackChange::reviewStrip(const application::CueGridMove &move) const
{
    const auto &review = m_cueReview;
    const domain::Waveform &waveform = m_analysis->waveform;
    const auto &old = review.oldBeats;
    const double spacing = old.size() > move.beat + 1 ? old[move.beat + 1] - old[move.beat]
                           : old.size() >= 2          ? old[1] - old[0]
                                                      : 500.0;
    double from = std::min(move.oldMs, move.newMs);
    double to = std::max(move.oldMs, move.newMs);
    if (move.isLoop) {
        from = std::min({from, move.oldEndMs, move.newEndMs});
        to = std::max({to, move.oldEndMs, move.newEndMs});
    }
    // No longer than the audio (or 10 s) and the beats either side: a
    // damaged row's loop end can be anywhere. The cue then stays in the
    // strip and that end does not.
    const double columnMs = 1000.0 / domain::WaveformEntriesPerSecond;
    const auto entries = static_cast<long long>(waveform.entries.size());
    const double longestMs = std::max(static_cast<double>(entries) * columnMs + review.waveformOffsetMs, 10000.0);
    if (!(to - from <= longestMs)) {
        from = std::min(move.oldMs, move.newMs);
        to = from + longestMs;
    }
    if (!(std::abs(from) < 1e12)) {
        return {};  // no place in any track
    }
    const double margin = std::min(2.0 * spacing, longestMs / 4.0);
    from -= margin;
    to += margin;
    // Whole columns: entry i is at i / 150 s on the decoder's timeline,
    // the offset later on rekordbox's. The strip spans the whole window
    // around the cue, also where the audio has already ended (a loop's
    // end past a trimmed file's last column): the columns the waveform
    // has are in it, the rest stay empty, and every marker keeps its
    // place, so the picture shows the waveform there is and the cue
    // where it is, instead of collapsing to no columns at all (#306).
    const long long first = static_cast<long long>(std::floor((from - review.waveformOffsetMs) / columnMs));
    long long last = static_cast<long long>(std::ceil((to - review.waveformOffsetMs) / columnMs));
    if (last <= first) {
        last = first + 1;
    }
    const double startMs = static_cast<double>(first) * columnMs + review.waveformOffsetMs;
    const double spanMs = static_cast<double>(last - first) * columnMs;
    QVariantList columns;
    columns.reserve(static_cast<qsizetype>(last - first));
    // None at all without a waveform: empty ones would be drawn as one.
    for (long long i = first; i < last && entries > 0; ++i) {
        if (i >= 0 && i < entries) {
            const domain::WaveformEntry &entry = waveform.entries[static_cast<std::size_t>(i)];
            columns << QVariantMap{{QStringLiteral("low"), std::min(1.0f, entry.low)},
                                   {QStringLiteral("mid"), std::min(1.0f, entry.mid)},
                                   {QStringLiteral("high"), std::min(1.0f, entry.high)}};
        } else {
            columns << QVariantMap{{QStringLiteral("low"), 0.0},
                                   {QStringLiteral("mid"), 0.0},
                                   {QStringLiteral("high"), 0.0}};
        }
    }
    const auto inStrip = [&](const std::vector<double> &beats) {
        QVariantList shown;
        for (const double beat : beats) {
            if (beat >= startMs && beat <= startMs + spanMs) {
                shown << beat - startMs;
            }
        }
        return shown;
    };
    QVariantMap strip{{QStringLiteral("spanMs"), spanMs},
                      {QStringLiteral("columns"), columns},
                      {QStringLiteral("oldBeats"), inStrip(review.oldBeats)},
                      {QStringLiteral("newBeats"), inStrip(review.newBeats)},
                      {QStringLiteral("oldCueMs"), move.oldMs - startMs},
                      {QStringLiteral("newCueMs"), move.newMs - startMs}};
    if (move.isLoop) {
        strip.insert(QStringLiteral("oldEndMs"), move.oldEndMs - startMs);
        strip.insert(QStringLiteral("newEndMs"), move.newEndMs - startMs);
    }
    return strip;
}

}  // namespace seabass::gui
