// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/restore_analysis_change.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>

#include "application/path_key.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "application/ports/analysis_writer.hpp"
#include "domain/cue_tolerance.hpp"
#include "gui/edit/changes/analysis_ledger_record.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/copy_analysis_change.hpp"
#include "gui/edit/changes/cue_origins_save.hpp"
#include "gui/edit/changes/edited_file.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/changes/kept_analysis_save.hpp"
#include "gui/edit/changes/reanalyse_track_change.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/local/kept_engine_analysis_file.hpp"
#include "infrastructure/local/metadata_analysis_restore.hpp"
#include "infrastructure/local/cue_origins_file.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_analysis_merge.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/anlz_source_for_root.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "infrastructure/whole_file.hpp"

namespace seabass::gui
{

namespace
{

namespace fs = std::filesystem;
using infrastructure::rekordbox::AnlzFile;

constexpr const char *Label = "track-reanalysis";
constexpr std::uint32_t Ppth = 0x50505448;  // "PPTH"

std::string exportPdbUnder(const std::string &pioneerRoot)
{
    return pathToUtf8(pathFromUtf8(pioneerRoot) / "rekordbox" / "export.pdb");
}

bool isFile(const std::string &path)
{
    std::error_code ec;
    // Prefixed, since Windows calls a file past MAX_PATH not there.
    return fs::is_regular_file(infrastructure::longPathSafe(pathFromUtf8(path)), ec);
}

std::optional<std::string> fileBytes(const std::string &path)
{
    return infrastructure::readWholeFile(pathFromUtf8(path));
}

std::optional<std::string> sectionOf(const AnlzFile &file, std::uint32_t fourcc)
{
    for (const auto &section : file.sections) {
        if (section.fourcc == fourcc) {
            return section.rawBytes;
        }
    }
    return std::nullopt;
}

// The same cue points in any order, within a millisecond.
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

// What this save's restores left out, for the summary, counted only for
// the changes that landed.
struct RestoreNotes
{
    // What a restored track came to, as facts of one sentence or two each,
    // "%1" standing for the tracks it holds for; the number is the fact's
    // place in the summary. Counted fact by fact, so tracks that share one
    // and differ in another do not have the shared one said twice.
    struct Restored
    {
        std::set<std::pair<int, QString>> facts;
        // The DJ has to hear of it. A track whose libraries all went back
        // with their cue points is only counted along with one that has.
        bool worthSaying = false;
    };
    std::map<QString, std::string> refused;
    // The tracks refused because their cue points were to move back and
    // cannot: the reason, in words that fit one track and many.
    std::map<QString, std::string> cuesRefused;
    std::map<QString, Restored> restored;
    // The tracks refused because their cue points in Engine were to move
    // back and are damaged (#276): the track's name.
    std::map<QString, QString> engineCuesDamaged;
    // The tracks left because the player's grid going back would move the
    // beat from under a cue point set on today's grid, or that could not be
    // told (#453): the track's name and why.
    struct OverCues
    {
        QString title;
        QString why;
        // The dialog showed the track's cue switch: the way to restore it
        // anyway is that switch off, else the track's own tick.
        bool cueSwitch = false;
    };
    std::map<QString, OverCues> overCues;
    // The tracks refused because a row of another audio file names one of
    // their analysis files: the summary's whole note, naming both tracks.
    std::map<QString, QString> shared;
    // The tracks refused because a row of rekordbox's libraries cannot be
    // read, so whether another track names their analysis files is not
    // known (#176): counted, as every restore of such a save meets it.
    std::map<QString, bool> cannotTell;
};

QString trackCount(int n)
{
    return n == 1 ? QStringLiteral("1 track") : QStringLiteral("%1 tracks").arg(n);
}

RestoreNotes &saveNotesOf(SaveContext &ctx)
{
    bool created = false;
    auto &notes = ctx.sharedForWholeSave<RestoreNotes>("restore-analysis:notes", [&]() {
        created = true;
        return std::make_unique<RestoreNotes>();
    });
    if (created) {
        ctx.onAfterCommit([&ctx](const SaveContext::AfterCommit &after) {
            const auto *notes = ctx.sharedForWholeSaveIfPresent<RestoreNotes>("restore-analysis:notes");
            if (notes == nullptr) {
                return;
            }
            int refused = 0;
            for (const auto &[id, why] : notes->refused) {
                refused += after.skippedIds.contains(id) ? 1 : 0;
            }
            if (refused > 0) {
                ctx.addSummaryNote(
                    refused == 1
                        ? QStringLiteral("One track kept the analysis it has: it changed since Seabass analysed it, or "
                                         "what was kept no longer belongs to it (the log says why).")
                        : QStringLiteral("%1 tracks kept the analysis they have: they changed since Seabass analysed "
                                         "them, or what was kept no longer belongs to them (the log says why).")
                              .arg(refused));
            }
            int cannotTell = 0;
            for (const auto &[id, unused] : notes->cannotTell) {
                (void)unused;
                cannotTell += after.skippedIds.contains(id) ? 1 : 0;
            }
            if (cannotTell > 0) {
                ctx.addSummaryNote(
                    cannotTell == 1
                        ? QStringLiteral("One track kept the analysis it has: a row of rekordbox's libraries on the "
                                         "stick cannot be read, so Seabass cannot tell whether another track shares its "
                                         "analysis files. Check the stick for errors on a computer or export it from "
                                         "rekordbox again, then restore the track.")
                        : QStringLiteral("%1 tracks kept the analysis they have: a row of rekordbox's libraries on the "
                                         "stick cannot be read, so Seabass cannot tell whether other tracks share their "
                                         "analysis files. Check the stick for errors on a computer or export it from "
                                         "rekordbox again, then restore the tracks.")
                              .arg(cannotTell));
            }
            // One note per track: each names the other track it would
            // have changed.
            for (const auto &[id, text] : notes->shared) {
                if (after.skippedIds.contains(id)) {
                    ctx.addSummaryNote(text);
                }
            }
            // One note per track, by name: each needs a repair.
            for (const auto &[id, title] : notes->engineCuesDamaged) {
                if (after.skippedIds.contains(id)) {
                    ctx.addSummaryNote(QStringLiteral("\"%1\" was not restored: its cue points in Engine are damaged. It "
                                                      "keeps the analysis it has, and its original stays kept. Check its "
                                                      "cue points in Engine DJ, then restore it again.")
                                           .arg(title));
                }
            }
            // One note per track, by name, with the way to restore it all
            // the same.
            for (const auto &[id, left] : notes->overCues) {
                if (after.skippedIds.contains(id)) {
                    ctx.addSummaryNote(
                        (left.cueSwitch ? QStringLiteral("\"%1\" kept the analysis it has: %2. To restore it anyway, "
                                                         "restore it again with its cue point switch off: the cue "
                                                         "points then stay where they are now.")
                                        : QStringLiteral("\"%1\" kept the analysis it has: %2. To restore it anyway, "
                                                         "restore it again and tick \"Restore the beat grid anyway\" "
                                                         "for it."))
                            .arg(left.title, left.why));
                }
            }
            // One note per reason, with the number of tracks, and what to
            // do once after them.
            std::map<std::string, int> cuesRefused;
            int allCuesRefused = 0;
            for (const auto &[id, why] : notes->cuesRefused) {
                if (after.skippedIds.contains(id)) {
                    ++cuesRefused[why];
                    ++allCuesRefused;
                }
            }
            QStringList refusals;
            for (const auto &[why, n] : cuesRefused) {
                refusals << (n == 1 ? QStringLiteral("One track kept the analysis it has: its cue points were to move "
                                                     "back with the grid, and they cannot, as %1.")
                                          .arg(QString::fromStdString(why))
                                    : QStringLiteral("%1 tracks kept the analysis they have: their cue points were to "
                                                     "move back with the grid, and they cannot, as %2.")
                                          .arg(n)
                                          .arg(QString::fromStdString(why)));
            }
            if (!refusals.isEmpty()) {
                const QString advice =
                    allCuesRefused == 1
                        ? QStringLiteral("To give it its original analysis back without moving its cue points, "
                                         "restore it again and leave its cue point switch off.")
                        : QStringLiteral("To give them their original analysis back without moving their cue "
                                         "points, restore them again and leave their cue point switches off.");
                // On the reason's own line where there is one reason.
                if (refusals.size() == 1) {
                    refusals.front() += QLatin1Char(' ') + advice;
                } else {
                    refusals << advice;
                }
                for (const QString &note : std::as_const(refusals)) {
                    ctx.addSummaryNote(note);
                }
            }
            std::map<std::pair<int, QString>, int> facts;
            bool worthSaying = false;
            for (const auto &[id, track] : notes->restored) {
                if (!after.appliedIds.contains(id) || after.skippedIds.contains(id)) {
                    continue;
                }
                worthSaying = worthSaying || track.worthSaying;
                for (const auto &fact : track.facts) {
                    ++facts[fact];
                }
            }
            if (worthSaying) {
                for (const auto &[fact, n] : facts) {
                    ctx.addSummaryNote(fact.second.arg(trackCount(n)));
                }
            }
        });
    }
    return notes;
}

// One row's cue points as the save reads them.
struct RowCues
{
    std::string sourceId;
    std::vector<domain::CuePoint> cues;
    bool unreadable = false;
    // The analysis file the row names, as its catalog spells it.
    std::string analysisFile;
};

// One analysis file to put back: the kept bytes, or none (a file Analyse
// again made, which goes again).
struct FileBack
{
    std::string path;
    std::optional<AnlzFile> current;
    std::optional<std::string> bytes;
};

}  // namespace

namespace
{

// Whether `cue` is where `move` put it: the same kind, pad and loop-ness,
// its place and a loop's end within the tolerance; how far off, or nullopt.
std::optional<double> offFromWhereMoved(const infrastructure::local::KeptCueMove &move, const domain::CuePoint &cue)
{
    constexpr double within = application::CueMoveMinimumMs;
    if ((cue.kind == domain::CuePoint::Kind::Hot) != move.hot || (move.hot && cue.hotCueNumber != move.pad)
        || cue.isLoop != move.loop) {
        return std::nullopt;
    }
    const double start = std::abs(cue.positionMs - move.newMs);
    const double end = move.loop ? std::abs(cue.loopEndMs - move.newEndMs) : 0.0;
    if (start >= within || end >= within) {
        return std::nullopt;
    }
    return start + end;
}

// Each recorded move of `library` with the cue it is made on (index into
// `cues`), as cueMovesBack() describes it.
std::vector<std::pair<const infrastructure::local::KeptCueMove *, std::size_t>>
movesBackOnto(const std::vector<infrastructure::local::KeptCueMove> &moves, const std::string &library,
              const std::vector<domain::CuePoint> &cues, int *blocked)
{
    struct Candidate
    {
        double off;
        std::size_t move;
        std::size_t cue;
    };
    std::vector<Candidate> candidates;
    for (std::size_t m = 0; m < moves.size(); ++m) {
        if (moves[m].library != library) {
            continue;
        }
        for (std::size_t c = 0; c < cues.size(); ++c) {
            if (const auto off = offFromWhereMoved(moves[m], cues[c])) {
                candidates.push_back({*off, m, c});
            }
        }
    }
    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const Candidate &a, const Candidate &b) { return a.off < b.off; });
    std::vector<bool> moveTaken(moves.size(), false);
    std::vector<bool> cueTaken(cues.size(), false);
    std::vector<std::pair<const infrastructure::local::KeptCueMove *, std::size_t>> pairs;
    for (const Candidate &c : candidates) {
        if (!moveTaken[c.move] && !cueTaken[c.cue]) {
            moveTaken[c.move] = cueTaken[c.cue] = true;
            pairs.emplace_back(&moves[c.move], c.cue);
        }
    }
    // A cue does not go back onto another of its kind: each move checked
    // against the cues as they would be after every other move, until no
    // move is left that lands on one.
    std::vector<double> after(cues.size());
    for (std::size_t c = 0; c < cues.size(); ++c) {
        after[c] = cues[c].positionMs;
    }
    for (const auto &[move, cue] : pairs) {
        after[cue] = move->oldMs;
    }
    for (bool dropped = true; dropped;) {
        dropped = false;
        for (auto it = pairs.begin(); it != pairs.end(); ++it) {
            const auto [move, cue] = *it;
            bool onAnother = false;
            for (std::size_t other = 0; other < cues.size() && !onAnother; ++other) {
                onAnother = other != cue && cues[other].kind == cues[cue].kind && cues[other].isLoop == cues[cue].isLoop
                            && std::abs(after[other] - move->oldMs) < application::CueMoveMinimumMs;
            }
            if (onAnother) {
                after[cue] = cues[cue].positionMs;
                pairs.erase(it);
                if (blocked) {
                    ++*blocked;
                }
                dropped = true;
                break;
            }
        }
    }
    return pairs;
}

}  // namespace

application::CueGridPlan cueMovesBack(const std::vector<infrastructure::local::KeptCueMove> &moves,
                                      const std::string &library, const std::vector<domain::CuePoint> &cues,
                                      int *blocked)
{
    application::CueGridPlan plan;
    const auto planned = [&](const infrastructure::local::KeptCueMove &move, std::size_t at) {
        application::CueGridMove back;
        back.cueIndex = at;
        back.kind = move.hot ? domain::CuePoint::Kind::Hot : domain::CuePoint::Kind::Memory;
        back.hotCueNumber = move.pad;
        back.isLoop = move.loop;
        back.oldMs = move.newMs;
        back.newMs = move.oldMs;
        back.oldEndMs = move.newEndMs;
        back.newEndMs = move.oldEndMs;
        plan.moves.push_back(back);
    };
    if (cues.empty()) {
        for (const auto &move : moves) {
            if (move.library == library) {
                planned(move, 0);
            }
        }
    } else {
        for (const auto &[move, at] : movesBackOnto(moves, library, cues, blocked)) {
            planned(*move, at);
        }
    }
    plan.verdict = plan.moves.empty() ? application::CueGridPlan::Verdict::NothingMoves
                                      : application::CueGridPlan::Verdict::Moves;
    return plan;
}

std::optional<std::vector<domain::CuePoint>> cuesMovedBack(const std::vector<infrastructure::local::KeptCueMove> &moves,
                                                           const std::string &library,
                                                           const std::vector<domain::CuePoint> &cues, int *blocked)
{
    std::vector<domain::CuePoint> back = cues;
    const auto pairs = movesBackOnto(moves, library, cues, blocked);
    for (const auto &[move, at] : pairs) {
        back[at].positionMs = move->oldMs;
        if (move->loop) {
            back[at].loopEndMs = move->oldEndMs;
        }
    }
    return pairs.empty() ? std::nullopt : std::optional<std::vector<domain::CuePoint>>(std::move(back));
}

std::string rekordboxCuesCannotGoBack(const std::vector<std::vector<domain::CuePoint>> &deviceLibrary,
                                      const std::vector<std::vector<domain::CuePoint>> &oneLibrary, bool unreadable)
{
    if (unreadable) {
        return "an analysis file a row of rekordbox's libraries names cannot be read";
    }
    for (const auto &row : deviceLibrary) {
        if (!sameCueSet(row, deviceLibrary.front())) {
            return "two export.pdb rows of the same file hold different cue points";
        }
    }
    for (const auto &row : oneLibrary) {
        if (!sameCueSet(row, oneLibrary.front())) {
            return "two Device Library Plus rows of the same file hold different cue points";
        }
    }
    if (!deviceLibrary.empty() && !oneLibrary.empty() && !sameCueSet(deviceLibrary.front(), oneLibrary.front())) {
        return "DeviceLibrary and Device Library Plus hold different cue points";
    }
    return {};
}

RestoreAnalysisChange::RestoreAnalysisChange(std::string audioFile, std::string stickPath, QString stickRoot,
                                             QString pioneerRoot, QString enginePath,
                                             std::vector<std::string> keptDatPaths, bool engineKept, QString title,
                                             QString artist, int itemCountHint)
    : m_audioFile(std::move(audioFile)), m_stickPath(std::move(stickPath)), m_stickRoot(std::move(stickRoot)),
      m_pioneerRoot(std::move(pioneerRoot)), m_enginePath(std::move(enginePath)),
      m_keptDatPaths(std::move(keptDatPaths)), m_engineKept(engineKept), m_title(std::move(title)),
      m_artist(std::move(artist)), m_itemCountHint(itemCountHint)
{
    if (m_audioFile.empty() || m_stickRoot.isEmpty() || m_stickPath.empty() || m_stickPath.front() != '/') {
        throw std::invalid_argument("RestoreAnalysisChange: a file on a stick is required");
    }
    for (const std::string &dat : m_keptDatPaths) {
        if (m_pioneerRoot.isEmpty() || dat.rfind("/PIONEER/", 0) != 0) {
            throw std::invalid_argument("RestoreAnalysisChange: \"" + dat + "\" is no analysis file on this stick");
        }
    }
    if (m_keptDatPaths.empty() && !m_engineKept) {
        throw std::invalid_argument("RestoreAnalysisChange: nothing is kept to put back");
    }
}

QString RestoreAnalysisChange::idFor(const std::string &stickPath)
{
    return QStringLiteral("addcue:restore-analysis:") + QString::fromStdString(editedFileKey(stickPath));
}

QString RestoreAnalysisChange::id() const
{
    return idFor(m_stickPath);
}

QString RestoreAnalysisChange::owner() const
{
    return QStringLiteral("addcue");
}

QString RestoreAnalysisChange::description() const
{
    return QStringLiteral("Restore the original analysis of \"%1\"").arg(subject());
}

QString RestoreAnalysisChange::subject() const
{
    const QString title = m_title.isEmpty() ? pathToQString(pathFromUtf8(m_audioFile).filename()) : m_title;
    return m_artist.isEmpty() ? title : title + QStringLiteral(", ") + m_artist;
}

QString RestoreAnalysisChange::unit() const
{
    return QStringLiteral("tracks");
}

QString RestoreAnalysisChange::verb() const
{
    return QStringLiteral("given back their original analysis");
}

QStringList RestoreAnalysisChange::unitKeys() const
{
    return {id(), ReanalyseTrackChange::unitKeyFor(m_stickPath)};
}

QStringList RestoreAnalysisChange::formatsTouched() const
{
    QStringList formats;
    if (!m_keptDatPaths.empty()) {
        formats << QStringLiteral("rekordbox") << QStringLiteral("onelibrary");
    }
    if (!m_enginePath.isEmpty()) {
        formats << QStringLiteral("engine");
    }
    return formats;
}

std::vector<std::string> RestoreAnalysisChange::anlzFilesOf(const std::string &datPath) const
{
    const fs::path root = pathFromUtf8(m_stickRoot.toStdString());
    const std::string stem = datPath.substr(1, datPath.size() - 4);
    std::vector<std::string> files;
    for (const char *extension : {"DAT", "EXT", "2EX"}) {
        files.push_back(pathToUtf8(root / pathFromUtf8(stem + extension)));
    }
    return files;
}

std::string RestoreAnalysisChange::ledgerStickRoot() const
{
    return infrastructure::paths::normalStickRootForCatalogPath(
        (m_pioneerRoot.isEmpty() ? m_enginePath : m_pioneerRoot).toStdString());
}

std::string RestoreAnalysisChange::ledgerKey() const
{
    const std::string relative = application::stickRelativePathOf(m_audioFile, ledgerStickRoot());
    return relative.empty() ? std::string() : application::normalizedPathKey(relative);
}

QStringList RestoreAnalysisChange::stickPlacesNeeded() const
{
    QStringList places;
    const std::string stickRoot = ledgerStickRoot();
    std::vector<std::string> kept;
    if (!m_keptDatPaths.empty()) {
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

std::vector<BackupTarget> RestoreAnalysisChange::filesToBackup(SaveContext &) const
{
    std::vector<BackupTarget> targets;
    const std::string stickRoot = ledgerStickRoot();
    const std::string pioneer = m_pioneerRoot.toStdString();
    if (!m_keptDatPaths.empty()) {
        for (const std::string &kept :
             {keptRekordboxAnalysisFileOf(stickRoot, ledgerKey()), keptRekordboxRecordFileOf(stickRoot, ledgerKey())}) {
            if (!kept.empty()) {
                targets.push_back({kept, Label, true});
            }
        }
        for (const std::string &dat : m_keptDatPaths) {
            for (const std::string &anlz : anlzFilesOf(dat)) {
                targets.push_back({anlz, Label, true});
            }
        }
        if (isFile(exportPdbUnder(pioneer))) {
            targets.push_back({exportPdbUnder(pioneer), Label});
        }
        if (infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneer)) {
            targets.push_back({infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), Label});
        }
    }
    if (!m_enginePath.isEmpty()) {
        targets.push_back({FormatWriteSession::databaseFileFor("engine", m_enginePath.toStdString()), Label});
        if (const std::string kept = keptEngineAnalysisFileOf(stickRoot, ledgerKey()); !kept.empty()) {
            targets.push_back({kept, Label, true});
        }
        targets.push_back({beatGridLedgerFileOf(stickRoot), Label, true});
    }
    // The record of where the track's cues were first (#192): the cues
    // moved back bring its lines up to date.
    {
        domain::Track file;
        file.filePath = m_audioFile;
        const std::string catalog = pioneer.empty() ? m_enginePath.toStdString() : pioneer;
        if (auto origins = cueOriginsBackupTarget(catalog, file, Label)) {
            targets.push_back(*origins);
        }
    }
    if (auto ledger = analysisLedgerBackupTarget(stickRoot, Label)) {
        targets.push_back(*ledger);
    }
    return targets;
}

std::vector<RekordboxWrite> RestoreAnalysisChange::rekordboxWrites() const
{
    if (!m_written) {
        return {};
    }
    return {*m_written};
}

ChangeOutcome RestoreAnalysisChange::apply(SaveContext &ctx)
{
    using KeptStatus = infrastructure::local::KeptRekordboxAnalysisLookup::Status;
    m_written.reset();
    const std::string pioneer = m_pioneerRoot.toStdString();
    const std::string name = "\"" + subject().toStdString() + "\" (" + m_stickPath + ")";
    const std::string stickRoot = ledgerStickRoot();
    const std::string key = ledgerKey();
    std::vector<std::string> done;
    const auto refuse = [&](const std::string &why) {
        ctx.log().record(std::string(Label) + ": " + name + ": the original analysis not restored, nothing written: "
                         + why);
        saveNotesOf(ctx).refused[id()] = why;
        return ChangeOutcome::skip();
    };
    const auto refuseCues = [&](const std::string &why) {
        ctx.log().record(std::string(Label) + ": " + name
                         + ": the original analysis not restored, nothing written: its cue points were to move back "
                           "with the grid, and they cannot, as "
                         + why);
        saveNotesOf(ctx).cuesRefused[id()] = why;
        return ChangeOutcome::skip();
    };
    // A row of export.pdb whose file_path or analyze_path cannot be read:
    // which rows are the track's, or which name its analysis files, is not
    // known (#176). Said in its own words, as refuse()'s summary line would
    // say the track changed, which it did not; nothing is written, and
    // the rest of the save goes on.
    const auto cannotTell = [&](const std::string &what) {
        ctx.log().record(std::string(Label) + ": " + name
                         + ": the original analysis not restored, nothing written: Seabass cannot tell which rows are "
                           "its own or name its analysis files, as a row of rekordbox's libraries cannot be read ("
                         + what + ")");
        saveNotesOf(ctx).cannotTell[id()] = true;
        return ChangeOutcome::skip();
    };
    // A library whose only row for the file may be another's (#479): the
    // track is left alone in all of them, before anything is written.
    // Beside the file's own such a row stays as it is, which the summary
    // says.
    std::set<std::string> besideNotTold;
    const auto notTold = [&](const char *library) {
        ctx.log().record(std::string(Label) + ": " + name
                         + ": the original analysis not restored, nothing written: the stick does not tell which file a "
                           "row of " + library + " means");
        saveNotesOf(ctx).shared[id()] =
            QStringLiteral("\"%1\" kept the analysis it has: %2. %3")
                .arg(subject(), rowNotToldWhy({library}), rowNotToldAdvice(QStringLiteral("restore the track again")));
        return ChangeOutcome::skip();
    };
    if (key.empty()) {
        return refuse("the file has no place under the stick's root");
    }
    auto &catalogs = LibraryCatalogCache::instance();

    try {
        learnTwoTracks(ctx, m_pioneerRoot.toStdString(), m_enginePath.toStdString(), m_audioFile);
        // rekordbox's side: what is kept, checked against the stick now.
        std::optional<infrastructure::local::KeptRekordboxAnalysis> kept;
        infrastructure::local::KeptRekordboxRecord record;
        std::vector<FileBack> filesBack;
        std::vector<std::uint32_t> pdbIds;
        std::vector<RowCues> deviceLibraryRows;
        std::vector<RowCues> oneLibraryRows;
        std::optional<infrastructure::rekordbox::PdbRowWriter> pdbRows;
        FormatWriteSession *rekordboxSession = nullptr;
        if (!m_keptDatPaths.empty()) {
            auto &store = saveKeptRekordboxStore(ctx, stickRoot);
            const auto found = store.find(key);
            if (found.status == KeptStatus::Damaged) {
                return refuse("what Seabass kept of rekordbox's analysis cannot be read (" + found.error + ")");
            }
            if (found.status == KeptStatus::None) {
                return refuse("nothing of rekordbox's analysis is kept for it any more");
            }
            const auto recorded = store.findRecord(key);
            using RecordStatus = infrastructure::local::KeptRekordboxRecordLookup::Status;
            if (recorded.status != RecordStatus::Found) {
                return refuse("Seabass cannot tell whether the beat grid on the stick is its own: the record of the "
                              "grids it wrote, kept beside the original, "
                              + (recorded.status == RecordStatus::None ? std::string("is missing")
                                                                       : "cannot be read (" + recorded.error + ")"));
            }
            record = recorded.record;
            kept = found.entry;
            // Where the rows named them when the restore was staged; each
            // row is held against it below.
            keptFollowsItsTrack(*kept, m_keptDatPaths, m_stickPath, stickRoot);
            std::error_code ec;
            std::uintmax_t size = fs::file_size(pathFromUtf8(m_audioFile), ec);
            if (ec) {
                // Its one file whose name has an accent written another way
                // (#501, #617): the rows are the track's all the same, and
                // the size below tells whether it is the file.
                infrastructure::paths::FolderNames folders;
                const auto stored = infrastructure::paths::otherAccentForms(m_audioFile, stickRoot, folders);
                if (stored.files.size() == 1 && !stored.cannotTell) {
                    size = fs::file_size(pathFromUtf8(stored.files.front()), ec);
                }
            }
            if (ec || size != kept->audioFileSize) {
                return refuse(ec ? std::string("its audio file is not on the stick")
                                 : "its audio file changed since its analysis was kept (another size), so the kept "
                                   "analysis is of another file");
            }
            std::set<std::string> keptDats;
            for (const auto &set : kept->files) {
                keptDats.insert(application::normalizedPathKey(set.datPath));
            }
            std::set<std::string> declared;
            for (const std::string &dat : m_keptDatPaths) {
                declared.insert(application::normalizedPathKey(dat));
            }
            if (keptDats != declared) {
                return refuse("what is kept changed since the restore was staged");
            }
            // Every row's analysis file now has to be one that was kept.
            const auto notKept = [&](const std::string &datPath) {
                return keptDats.count(application::normalizedPathKey(datPath)) == 0;
            };
            if (isFile(exportPdbUnder(pioneer))) {
                rekordboxSession = &sharedFormatWriteSession(ctx, "rekordbox", pioneer, m_itemCountHint, Label);
                pdbRows.emplace(exportPdbUnder(rekordboxSession->writeRoot()));
                // Every row the reader lists for the file, in any spelling.
                try {
                    auto &ask = askWhoseRow(ctx);
                    pdbIds = pdbRows->trackIdsForFile(pioneer, m_audioFile, &ask);
                    if (ask.unsure) {
                        if (pdbIds.empty()) {
                            return notTold("rekordbox");
                        }
                        besideNotTold.insert("rekordbox");
                    }
                    // A row whose analyze_path cannot be read, the track's own
                    // included: asked here, through the writer's index, before
                    // the paths are looked up one row at a time (#176).
                    pdbRows->checkTrackStringsReadable();
                } catch (const std::exception &e) {
                    return cannotTell(e.what());
                }
                const auto *index = sharedAnlzPathIndex(ctx, m_pioneerRoot);
                const auto source = infrastructure::rekordbox::anlzSourceForPioneerRoot(pioneer);
                for (const std::uint32_t row : pdbIds) {
                    const std::optional<std::string> analyzePath =
                        index ? index->pathFor(row) : infrastructure::rekordbox::findAnlzPathForTrackId(pioneer, row);
                    if (!analyzePath || analyzePath->empty()) {
                        continue;
                    }
                    if (notKept(*analyzePath)) {
                        return refuse("its rows name other analysis files now (" + *analyzePath
                                      + ") than the ones kept");
                    }
                    RowCues cues{std::to_string(row), {}, false, *analyzePath};
                    try {
                        cues.cues = infrastructure::rekordbox::readAnalysisFileCues(*source, *analyzePath)
                                        .value_or(std::vector<domain::CuePoint>{});
                    } catch (const infrastructure::rekordbox::AnalysisFileUnreadable &) {
                        cues.unreadable = true;
                    }
                    deviceLibraryRows.push_back(std::move(cues));
                }
            }
            if (infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneer)) {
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
                }
                if (!ids.empty()) {
                    for (const std::string &file : writer.cueFilesForPath(m_audioFile)) {
                        const fs::path p = pathFromUtf8(file);
                        if (p.extension() == ".DAT" || p.extension() == ".dat") {
                            const std::string relative =
                                "/" + pathToGenericUtf8(fs::relative(p, pathFromUtf8(m_stickRoot.toStdString())));
                            if (notKept(relative)) {
                                return refuse("its OneLibrary rows name other analysis files now (" + relative
                                              + ") than the ones kept");
                            }
                        }
                    }
                }
                for (const std::int64_t row : ids) {
                    RowCues cues{std::to_string(row), {}, false, {}};
                    try {
                        cues.analysisFile = writer.analysisPathOf(row).value_or(std::string());
                        cues.cues = writer.analysisFileCuesOf(row).value_or(std::vector<domain::CuePoint>{});
                    } catch (const std::exception &) {
                        cues.unreadable = true;
                    }
                    oneLibraryRows.push_back(std::move(cues));
                }
            }
            // The grid there now has to be Seabass's or the kept one.
            for (const auto &set : kept->files) {
                const std::vector<std::string> paths = anlzFilesOf(set.datPath);
                const std::optional<std::string> *originals[] = {&set.dat, &set.ext, &set.twoEx};
                for (std::size_t i = 0; i < paths.size(); ++i) {
                    FileBack back{paths[i], std::nullopt, *originals[i]};
                    if (isFile(paths[i])) {
                        back.current = AnlzFile::readRaw(paths[i]);
                    }
                    filesBack.push_back(std::move(back));
                }
                const FileBack &dat = filesBack[filesBack.size() - 3];
                if (!dat.current || !set.dat) {
                    return refuse("its analysis file " + set.datPath + " is not on the stick");
                }
                const AnlzFile original = AnlzFile::fromBytes(*set.dat, "the kept " + set.datPath);
                if (sectionOf(*dat.current, Ppth) != sectionOf(original, Ppth)) {
                    // Moved with the track, it names the track's place now,
                    // and what goes back has to name it too (#551).
                    const std::optional<std::string> place = anlzPlaceOf(dat.current->toBytes());
                    if (!place || application::normalizedPathKey(*place) != application::normalizedPathKey(m_stickPath)) {
                        return refuse(set.datPath + " names another audio file now than when it was kept");
                    }
                    for (std::size_t i = filesBack.size() - 3; i < filesBack.size(); ++i) {
                        if (!filesBack[i].bytes) {
                            continue;
                        }
                        filesBack[i].bytes = withAnlzPlace(*filesBack[i].bytes, *place);
                        if (!filesBack[i].bytes) {
                            return refuse("the track's path " + *place + " cannot be written into the kept "
                                          + pathToUtf8(pathFromUtf8(filesBack[i].path).filename()));
                        }
                    }
                }
                // Each file against its own kept original.
                const std::string gridNow = infrastructure::rekordbox::pqtzGridFingerprint(*dat.current);
                const bool seabass = isSeabassRekordboxGrid(ctx, stickRoot, gridNow, &record);
                if (!seabass && gridNow != infrastructure::rekordbox::pqtzGridFingerprint(original)) {
                    return refuse("its beat grid in " + set.datPath
                                  + " is neither the original nor one Seabass wrote: it was changed outside Seabass "
                                    "since the original was kept, and Seabass does not write over that");
                }
            }
            // No row of another audio file may name a file about to be put
            // back (#162): its grid and waveform would change with this
            // track's, its tempo and key would stay, and the summary would
            // name this track alone. The rows at the save are what counts,
            // so a row added since the restore was staged is found here too
            // (prepareAnalysisRestore() says it before staging).
            std::vector<std::int64_t> ownContentIds;
            for (const RowCues &row : oneLibraryRows) {
                ownContentIds.push_back(std::stoll(row.sourceId));
            }
            std::optional<RowOfAnotherFile> another;
            try {
                another = rowOfAnotherFileNaming(
                    m_keptDatPaths, pioneer, m_audioFile, pdbRows ? &*pdbRows : nullptr, pdbIds,
                    infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneer) ? &sharedOneLibraryWriter(ctx, pioneer)
                                                                                         : nullptr,
                    ownContentIds);
            } catch (const std::exception &e) {
                return cannotTell(e.what());
            }
            if (another) {
                const std::string library = another->library == "rekordbox" ? "export.pdb" : "exportLibrary.db";
                ctx.log().record(std::string(Label) + ": " + name
                                 + ": the original analysis not restored, nothing written: a row in " + library
                                 + " of another audio file ("
                                 + (another->audioFile.empty() ? std::string("it names none") : another->audioFile)
                                 + ") names its analysis file " + another->datPath
                                 + ", and that track's beat grid and waveform would change with it");
                saveNotesOf(ctx).shared[id()] =
                    QStringLiteral("\"%1\" kept the analysis it has: another track, %2, names the same analysis file "
                                   "in %3, and restoring \"%1\" would change that track's beat grid and waveform too. "
                                   "Seabass left both as they are.")
                        .arg(subject(), rowOfAnotherFileWords(*another),
                             another->library == "rekordbox" ? QStringLiteral("DeviceLibrary")
                                                             : QStringLiteral("Device Library Plus"));
                return ChangeOutcome::skip();
            }
        }

        // Engine's side: the writer's own preview of putting back what it
        // kept, for each row of the file.
        FormatWriteSession *engineSession = nullptr;
        std::vector<std::int64_t> engineRestores;
        struct EngineCues
        {
            std::int64_t id = 0;
            std::vector<domain::CuePoint> cues;
        };
        std::vector<EngineCues> engineRows;
        const bool hasEngine = !m_enginePath.isEmpty()
                               && isFile(FormatWriteSession::databaseFileFor("engine", m_enginePath.toStdString()));
        // Only the player's analysis Analyse again kept goes back with
        // rekordbox's: the record names it, and the kept one is still it.
        // One Beat Grids & Waveforms kept stays that page's, and Engine
        // keeps the grid it has.
        bool engineHere = hasEngine;
        // Why Engine keeps the grid it has where rekordbox's goes back, for
        // the log and the summary; No where it goes back too, or has no row.
        enum class EngineStays { No, CopiedElsewhere, NothingKept, NotAnalyseAgains, CannotGoBack };
        EngineStays engineStays = EngineStays::No;
        std::string engineWhy;
        if (hasEngine && kept) {
            const auto engineKept = infrastructure::local::StickKeptEngineAnalysisStore(pathFromUtf8(stickRoot)).find(key);
            const bool keptByAnalyseAgain =
                !record.engineKept.empty() && engineKept.status == application::KeptEngineAnalysisLookup::Status::Found
                && keptEngineOriginalFingerprint(engineKept.entry) == record.engineKept;
            if (!keptByAnalyseAgain) {
                engineHere = false;
                engineStays = engineKept.status == application::KeptEngineAnalysisLookup::Status::None
                                  ? EngineStays::NothingKept
                              : record.engineKept.empty() ? EngineStays::CopiedElsewhere
                                                          : EngineStays::NotAnalyseAgains;
            }
        }
        // Read once for the whole save: the cue points measured against the
        // grid going back are the ones it leaves (#453).
        const int cueSwitch = m_cueSwitch.load();
        const bool switchOn = isOn(cueSwitch);
        // The cue switch the dialog showed, off: the person's choice to keep
        // the cue points where they are, the grid going back unmeasured.
        // Off by the rule alone (no cue point moved, nothing to show) is no
        // one's choice: measured as every other track is.
        const bool keptWhereTheyAre = cueSwitchShown() && !switchOn;
        // "Restore the beat grid anyway", as far as the dialog said.
        const bool anyway = m_gridAnyway.load() && m_cueReview.overCues.over != application::GridOverCues::GoesIn;
        const int anywayUpTo = m_cueReview.overCues.over == application::GridOverCues::OffTheBeat
                                   ? m_cueReview.overCues.cuesOffBeat
                                   : std::numeric_limits<int>::max();
        application::EngineAnalysisRestoreOptions engineOptions;
        engineOptions.overCues = anyway;
        engineOptions.overCuesUpTo = anywayUpTo;
        application::EngineAnalysisRestoreOptions enginePreview = engineOptions;
        enginePreview.previewOnly = true;
        // Engine's cue points where they will be once this save is done:
        // those Analyse again moved back where it found them, the rest
        // where they are.
        const auto engineCuesAfter = [&](const EngineCues &row) {
            if (keptWhereTheyAre) {
                return application::CuesToMeasure::notChecked("the person chose to keep the cue points where they are");
            }
            if (kept && switchOn) {
                if (auto moved = cuesMovedBack(kept->cueMoves, "engine", row.cues)) {
                    return application::CuesToMeasure::these(std::move(*moved));
                }
            }
            return application::CuesToMeasure::these(row.cues);
        };
        // Whether a row's cue points could not be compared with the grid
        // going back only because its cue blob is damaged, where the switch
        // asks them to move back: the #276 check further on refuses that.
        const auto cuesDamagedAndToMoveBack = [&](auto &writer, std::int64_t row) {
            const bool engineMoves = kept && std::any_of(kept->cueMoves.begin(), kept->cueMoves.end(),
                                                         [](const auto &move) { return move.library == "engine"; });
            if (!switchOn || !engineMoves) {
                return false;
            }
            try {
                (void)writer.storedCues(std::to_string(row));
            } catch (const infrastructure::engine::DamagedEngineRowError &) {
                return true;
            } catch (const std::exception &) {
            }
            return false;
        };
        if (hasEngine) {
            engineSession = &sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), m_itemCountHint, Label);
            auto &writer = engineAnalysisWriterFor(ctx, *engineSession, stickRoot);
            infrastructure::engine::LibdjinteropEngineReader reader(engineSession->writeRoot());
            reader.setAudioRoot(engineSession->realRoot());
            useSaveRates(ctx, reader, engineSession->realRoot());
            std::string why;
            infrastructure::engine::EngineTrackFileIndex::Spellings spellings;
            auto &ask = askWhoseRow(ctx);
            const auto engineIds = sharedEngineTrackFiles(ctx, *engineSession).idsForFile(m_audioFile, spellings, &ask);
            if (ask.unsure) {
                if (engineIds.empty()) {
                    return notTold("engine");
                }
                besideNotTold.insert("engine");
            }
            for (const std::int64_t row : engineIds) {
                using Outcome = application::EngineAnalysisRestoreResult::Outcome;
                engineRows.push_back({row, reader.readTrack(std::to_string(row)).value_or(domain::Track{}).cues});
                if (!engineHere) {
                    continue;
                }
                const auto preview =
                    writer.restoreEngineAnalysis(std::to_string(row), key, enginePreview, engineCuesAfter(engineRows.back()));
                if (preview.outcome == Outcome::Restored || preview.outcome == Outcome::AlreadyEngines
                    || (preview.outcome == Outcome::CuesNotCompared && cuesDamagedAndToMoveBack(writer, row))) {
                    // A row whose cue blob is damaged, with cue points to
                    // move back: the damage leaves the whole track alone
                    // below, in its own words (#276), before anything is
                    // written.
                    engineRestores.push_back(row);
                } else if (preview.outcome == Outcome::CuesOffBeat || preview.outcome == Outcome::CuesNotCompared) {
                    ctx.log().record(std::string(Label) + ": " + name
                                     + ": the original analysis not restored, nothing written: Engine's row "
                                     + std::to_string(row) + ": " + preview.reason);
                    saveNotesOf(ctx).overCues[id()] = {
                        subject(),
                        preview.outcome == Outcome::CuesOffBeat
                            ? QString::fromStdString(preview.reason)
                            : QStringLiteral("the player's grid could not be compared with the cue points on the track"),
                        cueSwitchShown()};
                    return ChangeOutcome::skip();
                } else if (preview.outcome == Outcome::ChangedSince) {
                    return refuse("Engine's row " + std::to_string(row) + ": " + preview.reason);
                } else if (preview.outcome == Outcome::KeptDamaged) {
                    return refuse("what Seabass kept of the player's analysis cannot be read (" + preview.reason + ")");
                } else if (preview.outcome == Outcome::Stale && why.empty()) {
                    why = preview.reason;
                }
            }
            if (m_engineKept && engineRestores.empty() && !kept) {
                return refuse(why.empty() ? std::string("nothing of the player's analysis is kept for it any more")
                                          : "what is kept of the player's analysis does not belong to its row: " + why);
            }
            if (kept && engineHere && !engineRows.empty() && engineRestores.empty()) {
                engineStays = EngineStays::CannotGoBack;
                engineWhy = why;
            }
        }
        if (engineRows.empty()) {
            engineStays = EngineStays::No;
        }
        switch (engineStays) {
        case EngineStays::No:
            break;
        case EngineStays::NothingKept:
            done.push_back("Engine keeps the grid it has: nothing of the player's analysis was kept");
            break;
        case EngineStays::CopiedElsewhere:
            done.push_back("Engine keeps the grid it has: the player's analysis kept for it was kept by Copy Beat "
                           "Grids, and goes back on the Beat Grids & Waveforms page");
            break;
        case EngineStays::NotAnalyseAgains:
            done.push_back("Engine keeps the grid it has: the player's analysis kept for it is not the one Analyse "
                           "again kept");
            break;
        case EngineStays::CannotGoBack:
            done.push_back("Engine keeps the grid it has: the player's analysis Analyse again kept cannot go back to "
                           "its row"
                           + (engineWhy.empty() ? std::string() : " (" + engineWhy + ")")
                           + ", and it stays kept with rekordbox's");
            break;
        }
        if (!kept && engineRestores.empty()) {
            return refuse("nothing is kept for it any more");
        }

        // The cues, planned before anything is written. Only the cues
        // Analyse again moved (as the kept entry records them), and only
        // those still where it put them, go back to where they were: no
        // grid is planned, so a cue Analyse again left where it was is
        // never moved, and one set or changed since stays. Each library on
        // its own, and what became of each library's is noted for the
        // summary.
        bool cuesMove = false;
        std::vector<std::pair<std::string, std::vector<domain::CuePoint>>> deviceLibraryCues;
        std::optional<std::vector<domain::CuePoint>> oneLibraryCues;
        std::vector<std::pair<std::int64_t, std::vector<domain::CuePoint>>> engineCues;
        // None: no move of the library's recorded. Back: some went back.
        // NotAsked: some still where Analyse again put them, not moved back.
        // Gone: none still where it put them, none moved. OnKeptGrid
        // (Engine): still where it put them, on the grid Engine keeps.
        int namesGivenBack = 0;
        enum class CueFate { None, Back, NotAsked, Gone, OnKeptGrid };
        CueFate rekordboxCues = CueFate::None;
        CueFate engineCueFate = CueFate::None;
        const auto movedIn = [&](const char *library) {
            return kept && std::any_of(kept->cueMoves.begin(), kept->cueMoves.end(),
                                       [&](const auto &move) { return move.library == library; });
        };
        const bool engineMovesRecorded = movedIn("engine");
        // Asked here, before the first write: the writer refuses a row with
        // a damaged cue blob, and by then the rest of the track is written
        // and the whole save would go back for it (#276).
        const auto engineCuesDamaged = [&](std::int64_t row) {
            try {
                (void)engineAnalysisWriterFor(ctx, *engineSession, stickRoot).storedCues(std::to_string(row));
            } catch (const infrastructure::engine::UnknownEngineRateError &) {
                throw;  // nothing written yet: the save leaves the track alone and says why
            } catch (const infrastructure::engine::DamagedEngineRowError &) {
                return true;
            } catch (const std::exception &) {
                // Not known to be damaged: a write of it says what is wrong.
            }
            return false;
        };
        if (movedIn("rekordbox") && !(deviceLibraryRows.empty() && oneLibraryRows.empty())) {
            // Asked to move back and cannot: refused whole, so the grid
            // never goes back with the cue points left off it.
            if (switchOn) {
                std::vector<std::vector<domain::CuePoint>> deviceLibrary;
                std::vector<std::vector<domain::CuePoint>> oneLibrary;
                bool unreadable = false;
                for (const RowCues &row : deviceLibraryRows) {
                    deviceLibrary.push_back(row.cues);
                    unreadable = unreadable || row.unreadable;
                }
                for (const RowCues &row : oneLibraryRows) {
                    oneLibrary.push_back(row.cues);
                    unreadable = unreadable || row.unreadable;
                }
                if (const std::string why = rekordboxCuesCannotGoBack(deviceLibrary, oneLibrary, unreadable);
                    !why.empty()) {
                    return refuseCues(why);
                }
            }
            bool still = false;
            for (const RowCues &row : deviceLibraryRows) {
                if (auto moved = cuesMovedBack(kept->cueMoves, "rekordbox", row.cues)) {
                    still = true;
                    deviceLibraryCues.emplace_back(row.sourceId, std::move(*moved));
                }
            }
            for (const RowCues &row : oneLibraryRows) {
                if (auto moved = cuesMovedBack(kept->cueMoves, "rekordbox", row.cues)) {
                    still = true;
                    if (deviceLibraryRows.empty()) {
                        oneLibraryCues = std::move(*moved);
                    }
                }
            }
            if (!switchOn) {
                deviceLibraryCues.clear();
                oneLibraryCues.reset();
            }
            // A name or colour a build before #239 lost when it moved the
            // cue: back from the cue origins (see giveLostNamesBack()).
            domain::Track movedFile;
            movedFile.filePath = m_audioFile;
            const auto lookup = infrastructure::local::StickCueOriginsStore(pathFromUtf8(m_stickRoot.toStdString()))
                                    .find(cueOriginsKeyOf(pioneer, movedFile));
            if (lookup.status == infrastructure::local::CueOriginsLookup::Status::Found) {
                std::set<std::string> filesGiven;
                for (auto &[id, moved] : deviceLibraryCues) {
                    for (const RowCues &row : deviceLibraryRows) {
                        if (row.sourceId == id) {
                            const int given = domain::giveLostNamesBack(
                                lookup.record, cueOriginsLibraryOf("rekordbox", row.analysisFile), row.cues, moved);
                            // Rows sharing a file are one list: counted once.
                            namesGivenBack += filesGiven.insert(row.analysisFile).second ? given : 0;
                        }
                    }
                }
                for (const RowCues &row : oneLibraryRows) {
                    if (oneLibraryCues && cuesMovedBack(kept->cueMoves, "rekordbox", row.cues)) {
                        namesGivenBack += domain::giveLostNamesBack(
                            lookup.record, cueOriginsLibraryOf("onelibrary", row.analysisFile), row.cues, *oneLibraryCues);
                    }
                }
            } else if (lookup.status != infrastructure::local::CueOriginsLookup::Status::None) {
                ctx.log().record(std::string(Label) + ": " + name
                                 + ": went on without the cue origins, which could not be read: " + lookup.error);
            }
            rekordboxCues = !still ? CueFate::Gone : switchOn ? CueFate::Back : CueFate::NotAsked;
        }
        if (engineMovesRecorded && !engineRows.empty()) {
            // Cue points follow the grid of their own library: an Engine
            // row whose grid goes back gets its moved cues back with it;
            // one that keeps the grid it has keeps the cues Analyse again
            // moved onto that grid.
            bool onKeptGrid = false;
            bool notAsked = false;
            for (const EngineCues &row : engineRows) {
                if (switchOn
                    && std::find(engineRestores.begin(), engineRestores.end(), row.id) != engineRestores.end()
                    && engineCuesDamaged(row.id)) {
                    // Refused whole, as on rekordbox's side: the grid never
                    // goes back with the cue points left off it.
                    ctx.log().record(std::string(Label) + ": " + name
                                     + ": the original analysis not restored, nothing written: its cue points were to "
                                       "move back with the grid, and those of Engine's row "
                                     + std::to_string(row.id) + " are damaged");
                    saveNotesOf(ctx).engineCuesDamaged[id()] = subject();
                    return ChangeOutcome::skip();
                }
                auto moved = cuesMovedBack(kept->cueMoves, "engine", row.cues);
                if (!moved) {
                    continue;
                }
                if (std::find(engineRestores.begin(), engineRestores.end(), row.id) == engineRestores.end()) {
                    onKeptGrid = true;
                } else if (switchOn) {
                    engineCues.emplace_back(row.id, std::move(*moved));
                } else {
                    notAsked = true;
                }
            }
            engineCueFate = !engineCues.empty() ? CueFate::Back
                            : onKeptGrid        ? CueFate::OnKeptGrid
                            : notAsked          ? CueFate::NotAsked
                                                : CueFate::Gone;
        }
        cuesMove = !deviceLibraryCues.empty() || oneLibraryCues || !engineCues.empty();
        if (switchOn && (rekordboxCues == CueFate::Gone || engineCueFate == CueFate::Gone)) {
            ctx.log().record(std::string(Label) + ": " + name
                             + ": cue points left where they are, though moving them back was asked for: none of "
                               "those Analyse again moved in "
                             + (rekordboxCues == CueFate::Gone && engineCueFate == CueFate::Gone ? "any library"
                                : rekordboxCues == CueFate::Gone                                ? "rekordbox's libraries"
                                                                                                : "Engine")
                             + " is where it put them any more");
        }

        // rekordbox's grid going back, set by set, under the cue points it
        // leaves (#453): those the cue switch moves back where it found
        // them, the rest where they are on the stick. Asked before the
        // first write, the tempo and key put back in memory included: one
        // set that objects leaves the whole track as it is.
        if (kept && !keptWhereTheyAre) {
            application::RestoredGridFinding worst;
            for (const auto &set : kept->files) {
                const std::string datKey = application::normalizedPathKey(set.datPath);
                const auto sameSet = [&](const RowCues &row) {
                    return application::normalizedPathKey(row.analysisFile) == datKey;
                };
                std::optional<std::vector<domain::CuePoint>> after;
                for (const auto &[rowId, moved] : deviceLibraryCues) {
                    for (const RowCues &row : deviceLibraryRows) {
                        if (!after && row.sourceId == rowId && sameSet(row)) {
                            after = moved;
                        }
                    }
                }
                if (!after && oneLibraryCues && std::any_of(oneLibraryRows.begin(), oneLibraryRows.end(), sameSet)) {
                    after = *oneLibraryCues;
                }
                // A OneLibrary row with analysis files of its own: its cue
                // points move back with DeviceLibrary's (its lines), so
                // its set is measured with them moved back too.
                for (const RowCues &row : oneLibraryRows) {
                    if (!after && switchOn && sameSet(row)) {
                        after = cuesMovedBack(kept->cueMoves, "rekordbox", row.cues);
                    }
                }
                const std::vector<std::string> paths = anlzFilesOf(set.datPath);
                const auto dat = std::find_if(filesBack.begin(), filesBack.end(), [&](const FileBack &back) {
                    return !paths.empty() && back.path == paths.front();
                });
                application::RestoredGridFinding finding{application::GridOverCues::CannotTell, 0};
                if (set.dat && dat != filesBack.end() && dat->current) {
                    finding = infrastructure::local::anlzSetGridOverCues(pathFromUtf8(pioneer), set.datPath,
                                                                        dat->current->toBytes(), *set.dat, after, {});
                }
                application::addFinding(worst, finding);
            }
            if (worst.over != application::GridOverCues::GoesIn
                && !(anyway && application::anywayCovers(worst, anywayUpTo))) {
                const std::string why = anyway ? application::gridOverCuesReason(worst, "rekordbox's grid", anywayUpTo)
                                               : application::gridOverCuesReason(worst, "rekordbox's grid");
                ctx.log().record(std::string(Label) + ": " + name
                                 + ": the original analysis not restored, nothing written: " + why);
                saveNotesOf(ctx).overCues[id()] = {
                    subject(),
                    worst.over == application::GridOverCues::OffTheBeat
                        ? QString::fromStdString(why)
                        : QStringLiteral("rekordbox's grid could not be compared with the cue points on the track"),
                    cueSwitchShown()};
                return ChangeOutcome::skip();
            }
        }

        // The rows' tempo and key, planned and asked before the first
        // write. Every row that names the file now gets the kept values of
        // its library (the first kept row's, where the kept rows differ),
        // the key by its name: a kept key id is a number in the key table
        // as it was then, and a new export can give it to another key. A
        // library none of whose kept rows is one of its rows now (a new
        // export renumbered them) keeps its rows' tempo and key as they
        // are, and the log says so.
        struct RowsBack
        {
            std::vector<std::int64_t> ids;
            const infrastructure::local::KeptRekordboxRow *values = nullptr;
            int notKept = 0;
            std::string why;
        };
        const auto rowsBackOf = [&](const std::string &library, const std::vector<std::int64_t> &now) {
            RowsBack back;
            std::set<std::int64_t> keptIds;
            for (const auto &row : kept->rows) {
                if (row.library == library) {
                    keptIds.insert(row.rowId);
                    if (!back.values) {
                        back.values = &row;
                    }
                }
            }
            if (!back.values) {
                if (!now.empty()) {
                    back.why = "no row of it was kept, so their tempo and key stay as they are";
                }
                return back;
            }
            bool matched = false;
            for (const std::int64_t id : now) {
                matched = matched || keptIds.count(id) > 0;
                back.notKept += keptIds.count(id) == 0 ? 1 : 0;
            }
            if (!matched) {
                back.values = nullptr;
                back.notKept = 0;
                back.why = now.empty() ? "it has no row for the file any more"
                                       : "none of its rows for the file is one that was kept (a new export "
                                         "renumbered them), so their tempo and key stay as they are";
                return back;
            }
            back.ids = now;
            return back;
        };
        // The key of a kept row: none, by its name, or left as the row has
        // it where the kept id named no key (its name is not known).
        using PdbPutBack = infrastructure::rekordbox::PdbRowWriter::TrackTempoAndKeyPutBack;
        using OnePutBack = infrastructure::onelibrary::OneLibraryCueWriter::TempoAndKeyPutBack;
        std::optional<RowsBack> pdbBack;
        std::optional<RowsBack> oneBack;
        PdbPutBack pdbValues;
        OnePutBack oneValues;
        if (kept) {
            std::vector<std::int64_t> pdbNow(pdbIds.begin(), pdbIds.end());
            if (pdbRows) {
                pdbBack = rowsBackOf("rekordbox", pdbNow);
            }
            if (infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneer)) {
                std::vector<std::int64_t> oneNow;
                for (const RowCues &row : oneLibraryRows) {
                    oneNow.push_back(std::stoll(row.sourceId));
                }
                oneBack = rowsBackOf("onelibrary", oneNow);
            }
            try {
                if (pdbBack && pdbBack->values) {
                    const auto &v = *pdbBack->values;
                    if (!v.tempo || *v.tempo < 0 || *v.tempo > 0xffffffffLL) {
                        return refuse("the tempo kept for its export.pdb rows is not one a row holds");
                    }
                    pdbValues.tempo = static_cast<std::uint32_t>(*v.tempo);
                    pdbValues.key = !v.keyId || *v.keyId == 0 ? PdbPutBack::Key::None
                                    : v.keyName              ? PdbPutBack::Key::Named
                                                             : PdbPutBack::Key::Leave;
                    pdbValues.keyName = v.keyName.value_or(std::string());
                    if (pdbValues.key == PdbPutBack::Key::Named && pdbValues.keyName.empty()) {
                        pdbValues.key = PdbPutBack::Key::None;
                    }
                    // In memory until the commit after the analysis files:
                    // a key row that cannot be placed refuses here.
                    for (const std::int64_t row : pdbBack->ids) {
                        pdbRows->putBackTrackTempoAndKey(static_cast<std::uint32_t>(row), pdbValues);
                    }
                }
                if (oneBack && oneBack->values) {
                    const auto &v = *oneBack->values;
                    oneValues.bpmx100 = v.tempo;
                    oneValues.key = !v.keyId || *v.keyId == 0 ? OnePutBack::Key::Raw
                                    : v.keyName              ? OnePutBack::Key::Named
                                                             : OnePutBack::Key::Leave;
                    oneValues.rawKeyId = oneValues.key == OnePutBack::Key::Raw ? v.keyId : std::nullopt;
                    oneValues.keyName = v.keyName.value_or(std::string());
                    if (oneValues.key == OnePutBack::Key::Named && oneValues.keyName.empty()) {
                        oneValues.key = OnePutBack::Key::Raw;
                        oneValues.rawKeyId.reset();
                    }
                    sharedOneLibraryWriter(ctx, pioneer).checkTempoAndKeyPutBack(oneValues);
                }
            } catch (const std::exception &e) {
                return refuse(std::string("the tempo and key kept for it cannot be put back (") + e.what() + ")");
            }
        }

        // The writes. rekordbox's files first, each read back.
        bool rekordboxRestored = false;
        if (kept) {
            for (FileBack &back : filesBack) {
                if (!back.bytes) {
                    if (back.current) {
                        std::string failure;
                        if (!infrastructure::removeEntry(pathFromUtf8(back.path), failure)) {
                            return ChangeOutcome::failure(QStringLiteral("Could not take away %1: %2")
                                                              .arg(QString::fromStdString(back.path),
                                                                   QString::fromStdString(failure)));
                        }
                        infrastructure::fsyncDirectoryContaining(back.path);
                        done.push_back("took away " + pathToUtf8(pathFromUtf8(back.path).filename())
                                       + ", which Analyse again made");
                    }
                    continue;
                }
                const AnlzFile original = AnlzFile::fromBytes(*back.bytes, "the kept " + back.path);
                std::string intended;
                if (back.current) {
                    const AnlzFile restored = infrastructure::rekordbox::restoreAnlzAnalysis(original, *back.current);
                    intended = restored.toBytes();
                    if (intended != back.current->toBytes()) {
                        restored.writeRaw(back.path);
                    }
                } else {
                    intended = *back.bytes;
                    if (!infrastructure::writeFileDurablyAtomic(back.path, intended)) {
                        return ChangeOutcome::failure(
                            QStringLiteral("Could not write the analysis file %1%2.")
                                .arg(QString::fromStdString(back.path),
                                     QString::fromStdString(infrastructure::lastReplaceNote())));
                    }
                }
                if (fileBytes(back.path) != intended) {
                    return ChangeOutcome::failure(QStringLiteral("The analysis file %1 does not read back as it was "
                                                                 "written.")
                                                      .arg(QString::fromStdString(back.path)));
                }
            }
            catalogs.invalidateWithOneLibraryMirror("rekordbox", pioneer);
            done.push_back(record.originKnown ? "rekordbox's analysis files put back"
                                              : "the analysis files that were on the stick before put back (who made "
                                                "them is not known)");
            rekordboxRestored = true;

            // The rows' tempo and key, as planned above.
            const auto keyWords = [](bool named, bool left, const std::string &name) {
                return named ? ", key " + name : left ? ", key left as it is (the key kept named no key)" : ", no key";
            };
            const auto notKeptWords = [](int n) {
                return n == 0 ? std::string()
                              : "; " + std::to_string(n) + " of them not there when the original was kept";
            };
            if (pdbBack && pdbBack->values) {
                if (!pdbRows->commit()) {
                    return ChangeOutcome::failure(QString::fromStdString(pdbRows->notWrittenText(subject().toStdString())));
                }
                const infrastructure::rekordbox::PdbRowWriter back(exportPdbUnder(rekordboxSession->writeRoot()));
                for (const std::int64_t row : pdbBack->ids) {
                    const auto now = back.trackTempoAndKeyId(static_cast<std::uint32_t>(row));
                    const bool keyLanded = pdbValues.key == PdbPutBack::Key::Leave
                                           || (pdbValues.key == PdbPutBack::Key::None ? now && now->keyId == 0
                                                                                      : now && now->keyName
                                                                                            && *now->keyName
                                                                                                   == pdbValues.keyName);
                    if (!now || now->tempo != pdbValues.tempo || !keyLanded) {
                        return ChangeOutcome::failure(
                            QStringLiteral("export.pdb does not read back the tempo and key put back for %1.")
                                .arg(subject()));
                    }
                }
                rekordboxSession->noteItemApplied();
                catalogs.invalidate("rekordbox", pioneer);
                done.push_back("export.pdb: tempo and key of " + std::to_string(pdbBack->ids.size()) + " row(s) put back"
                               + keyWords(pdbValues.key == PdbPutBack::Key::Named,
                                          pdbValues.key == PdbPutBack::Key::Leave, pdbValues.keyName)
                               + notKeptWords(pdbBack->notKept));
            } else if (pdbBack && !pdbBack->why.empty()) {
                done.push_back("export.pdb: " + pdbBack->why);
            }
            if (oneBack && oneBack->values) {
                ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), Label);
                const int written = sharedOneLibraryWriter(ctx, pioneer).putBackTempoAndKey(oneBack->ids, oneValues);
                catalogs.invalidateWithOneLibraryMirror("onelibrary", pioneer);
                done.push_back("exportLibrary.db: tempo and key of " + std::to_string(written) + " row(s) put back"
                               + keyWords(oneValues.key == OnePutBack::Key::Named,
                                          oneValues.key == OnePutBack::Key::Leave, oneValues.keyName)
                               + notKeptWords(oneBack->notKept));
            } else if (oneBack && !oneBack->why.empty()) {
                done.push_back("exportLibrary.db: " + oneBack->why);
            }
        }

        // Engine's rows, by the writer, which checks again and drops what
        // it kept once it is back.
        bool engineRestored = false;
        if (!engineRestores.empty()) {
            auto &writer = engineAnalysisWriterFor(ctx, *engineSession, stickRoot);
            for (const std::int64_t row : engineRestores) {
                using Outcome = application::EngineAnalysisRestoreResult::Outcome;
                const auto before = std::find_if(engineRows.begin(), engineRows.end(),
                                                 [&](const EngineCues &r) { return r.id == row; });
                const auto result = writer.restoreEngineAnalysis(
                    std::to_string(row), key, engineOptions,
                    before != engineRows.end() ? engineCuesAfter(*before) : application::CuesToMeasure::rowsNow());
                if (result.outcome != Outcome::Restored && result.outcome != Outcome::AlreadyEngines) {
                    return ChangeOutcome::failure(QStringLiteral("Engine's row %1 for %2 could not be given its "
                                                                 "original analysis back: %3")
                                                      .arg(row)
                                                      .arg(subject(), QString::fromStdString(result.reason)));
                }
                engineRestored = true;
                done.push_back("Engine id " + std::to_string(row) + ": the player's analysis put back");
            }
            forgetGridInLedgerAfterCommit(ctx, stickRoot, id(), key);
            engineSession->noteItemApplied();
            catalogs.invalidate("engine", m_enginePath.toStdString());
        }

        // The cues back onto the original grid, last.
        if (cuesMove) {
            if (const int under = std::max(cueSwitch, 0); under > 0) {
                done.push_back("its cue points moved back on their own, every move under " + std::to_string(under)
                               + " ms");
            }
            // The analysis files the restore has put back by now: the
            // OneLibrary rows naming any of them, whatever spelling of the
            // audio path they store, are one cue list with this row
            // (contentIdsSharingFiles()); found by the path alone, a row in
            // another spelling kept the cue table it had (#166).
            std::vector<std::string> written;
            for (const std::string &dat : m_keptDatPaths) {
                for (const std::string &file : anlzFilesOf(dat)) {
                    written.push_back(file);
                }
            }
            // The cue origins record (#192) follows the cues back, before
            // they move: a line of Analyse again's (or of an earlier move)
            // that left a cue where it is now gets its new last place. It
            // never starts a line: the place a cue goes back to is the
            // one Analyse again found, which a line already holds, and
            // a line started here would call Analyse again's place the DJ's.
            try {
                domain::Track file;
                file.filePath = m_audioFile;
                // The files put back, spelled as the catalogs spell a row's
                // analysis file (from the stick's root).
                std::vector<std::string> writtenOnStick;
                for (const std::string &written1 : written) {
                    writtenOnStick.push_back(stickRelativeAnalysisFile(stickRoot, written1));
                }
                std::vector<std::string> own;
                for (const RowCues &row : oneLibraryRows) {
                    own.push_back(row.analysisFile);
                }
                // The OneLibrary rows with files of their own the mirror
                // writes into: `cues` over theirs.
                const auto oneLibraryLines = [&](const std::vector<std::string> &device,
                                                 const std::vector<domain::CuePoint> &cues) {
                    if (!infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneer)) {
                        return;
                    }
                    for (const std::string &dat : oneLibraryFilesMovedAlong(own, device, writtenOnStick)) {
                        for (const RowCues &row : oneLibraryRows) {
                            if (row.analysisFile == dat) {
                                recordCueMoves(ctx, pioneer, file, cueOriginsLibraryOf("onelibrary", dat), row.cues,
                                               cues, "restore-analysis", domain::CueOriginLines::ContinueOnly);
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
                    // Every row written: lines of its own analysis file.
                    for (const auto &[id, moved] : deviceLibraryCues) {
                        for (const RowCues &row : deviceLibraryRows) {
                            if (row.sourceId == id) {
                                recordCueMoves(ctx, pioneer, file, cueOriginsLibraryOf("rekordbox", row.analysisFile),
                                               row.cues, moved, "restore-analysis",
                                               domain::CueOriginLines::ContinueOnly);
                                break;
                            }
                        }
                    }
                    oneLibraryLines(device, deviceLibraryCues.front().second);
                } else if (oneLibraryCues) {
                    oneLibraryLines({}, *oneLibraryCues);
                }
                for (const auto &[row, moved] : engineCues) {
                    for (const EngineCues &before : engineRows) {
                        if (before.id != row) {
                            continue;
                        }
                        const double shift = engineAnalysisWriterFor(ctx, *engineSession, stickRoot)
                                                 .cueTimelineShiftMs(std::to_string(row));
                        recordCueMoves(ctx, m_enginePath.toStdString(), file, "engine",
                                       onEngineTimeline(before.cues, shift), onEngineTimeline(moved, shift),
                                       "restore-analysis", domain::CueOriginLines::ContinueOnly);
                    }
                }
            } catch (const std::exception &e) {
                // A restore never waits on the record: it goes on without it.
                ctx.log().record(std::string(Label) + ": went on without the cue origins of " + m_stickPath + ": "
                                 + e.what());
            }
            // The save shares the OneLibrary writer: off again when done.
            struct LostNames
            {
                infrastructure::onelibrary::OneLibraryCueWriter *writer = nullptr;
                ~LostNames()
                {
                    if (writer) {
                        writer->setGivesLostNamesBack(false);
                    }
                }
            } lostNames;
            if (namesGivenBack > 0) {
                if (infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneer)) {
                    lostNames.writer = &sharedOneLibraryWriter(ctx, pioneer);
                    lostNames.writer->setGivesLostNamesBack(true);
                }
                done.push_back("rekordbox: name or colour of " + std::to_string(namesGivenBack)
                               + " cue point(s) given back from the cue origins");
            }
            if (!deviceLibraryCues.empty()) {
                infrastructure::rekordbox::RekordboxCueWriter writer(pioneer, sharedAnlzPathIndex(ctx, m_pioneerRoot));
                writer.setGivesLostNamesBack(namesGivenBack > 0);
                for (const auto &[row, moved] : deviceLibraryCues) {
                    writer.writeHotCues(row, moved);
                }
                if (infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneer)) {
                    const QString failed =
                        mirrorCuesToSharingRowsOrExplain(sharedOneLibraryWriter(ctx, pioneer), m_audioFile, written,
                                                          deviceLibraryCues.front().second, ctx, Label,
                                                          QStringLiteral("move the cue points back"));
                    if (!failed.isEmpty()) {
                        return ChangeOutcome::failure(failed);
                    }
                }
                m_written = RekordboxWrite{m_audioFile, deviceLibraryCues.front().second, std::nullopt};
                for (const RowCues &row : deviceLibraryRows) {
                    if (row.sourceId == deviceLibraryCues.front().first) {
                        m_written->cuesBefore = row.cues;
                    }
                }
                done.push_back("rekordbox: the cue points Analyse again moved put back where they were");
            } else if (oneLibraryCues) {
                const QString failed =
                    mirrorCuesToSharingRowsOrExplain(sharedOneLibraryWriter(ctx, pioneer), m_audioFile, written,
                                                      *oneLibraryCues, ctx, Label,
                                                      QStringLiteral("move the cue points back"));
                if (!failed.isEmpty()) {
                    return ChangeOutcome::failure(failed);
                }
                m_written = RekordboxWrite{m_audioFile, *oneLibraryCues, std::nullopt};
                m_written->cuesBefore = oneLibraryRows.back().cues;  // the row the set was made of
                done.push_back("OneLibrary: the cue points Analyse again moved put back where they were");
            }
            catalogs.invalidateWithOneLibraryMirror("rekordbox", pioneer);
            catalogs.invalidateWithOneLibraryMirror("onelibrary", pioneer);
            if (m_written) {
                m_written->cuesMoved = true;
                for (const EngineCues &row : engineRows) {
                    const auto moved = std::find_if(engineCues.begin(), engineCues.end(),
                                                    [&](const auto &cues) { return cues.first == row.id; });
                    m_written->addEngineMoved(row.cues, moved == engineCues.end() ? row.cues : moved->second);
                }
            }
            if (!engineCues.empty()) {
                auto &writer = engineAnalysisWriterFor(ctx, *engineSession, stickRoot);
                for (const auto &[row, moved] : engineCues) {
                    writer.writeHotCues(std::to_string(row), moved);
                }
                catalogs.invalidate("engine", m_enginePath.toStdString());
                done.push_back("Engine: the cue points Analyse again moved put back where they were");
            }
        }

        // What was kept has done its work: taken away in the save, so Undo
        // puts it back with the analysis it describes. Only what went back
        // is done with: where the player's analysis Analyse again kept
        // could not go back with rekordbox's, the entry stays, its record
        // naming that analysis and its Engine cue moves, without the moves
        // of rekordbox's cues that went back.
        if (rekordboxRestored && engineStays == EngineStays::CannotGoBack) {
            infrastructure::local::KeptRekordboxAnalysis rest = *kept;
            std::erase_if(rest.cueMoves, [](const auto &move) { return move.library != "engine"; });
            if (!(rest == *kept)) {
                saveKeptRekordboxStore(ctx, stickRoot).keep(rest, record);
            }
            done.push_back("what is kept stays, for the player's analysis");
        } else if (rekordboxRestored) {
            saveKeptRekordboxStore(ctx, stickRoot).drop(key);
        }
        // The summary's facts about the track, made of what this save did:
        // where Engine keeps the grid it has, and what became of the cue
        // points Analyse again moved, in each library.
        if (rekordboxRestored || engineRestored) {
            RestoreNotes::Restored said;
            const EngineStays stays = rekordboxRestored ? engineStays : EngineStays::No;
            const auto engineKeeps = [&](const QString &why) {
                said.facts.emplace(0, QStringLiteral("%1: original analysis back in rekordbox's libraries. Engine "
                                                     "keeps its grid")
                                          + why);
            };
            switch (stays) {
            case EngineStays::No:
                break;
            case EngineStays::CopiedElsewhere:
                engineKeeps(QStringLiteral(". The player's analysis that Copy Beat Grids kept goes back on the Beat "
                                           "Grids & Waveforms page, with Restore Engine's Analysis."));
                if (engineMovesRecorded) {
                    said.facts.emplace(1, QStringLiteral("%1: cue points in Engine will not move back with Restore "
                                                         "Engine's Analysis."));
                }
                break;
            case EngineStays::NothingKept:
                engineKeeps(QStringLiteral(", because no player analysis was kept."));
                break;
            case EngineStays::NotAnalyseAgains:
                engineKeeps(QStringLiteral(", because the player analysis kept is not the one Analyse again kept."));
                break;
            case EngineStays::CannotGoBack:
                engineKeeps(QStringLiteral(", because the player analysis cannot go back to the Engine row. It stays "
                                           "kept."));
                break;
            }
            const auto cueFact = [&](int place, CueFate fate, const QString &in) {
                switch (fate) {
                case CueFate::Back:
                    said.facts.emplace(place, QStringLiteral("%1: cue points in ") + in
                                                  + QStringLiteral(" moved back with the grid, except any you changed "
                                                                   "since."));
                    break;
                case CueFate::NotAsked:
                    said.facts.emplace(place, QStringLiteral("%1: cue points in ") + in
                                                  + QStringLiteral(" stayed where they are, so they no longer match "
                                                                   "the restored grid."));
                    break;
                case CueFate::Gone:
                    said.facts.emplace(place, QStringLiteral("%1: the cue points in ") + in
                                                  + QStringLiteral(" had changed since, so they were left alone."));
                    break;
                case CueFate::OnKeptGrid:
                    said.facts.emplace(place, QStringLiteral("%1: cue points in Engine still match Engine's grid."));
                    break;
                case CueFate::None:
                    break;
                }
            };
            cueFact(2, rekordboxCues, QStringLiteral("rekordbox's libraries"));
            cueFact(3, engineCueFate, QStringLiteral("Engine"));
            const auto stayed = [](CueFate fate) { return fate == CueFate::NotAsked || fate == CueFate::Gone; };
            said.worthSaying = stays != EngineStays::No || stayed(rekordboxCues) || stayed(engineCueFate);
            if (said.worthSaying) {
                QStringList words;
                for (const auto &fact : said.facts) {
                    words << fact.second.arg(trackCount(1));
                }
                ctx.log().record(std::string(Label) + ": " + name + ": for the summary: "
                                 + words.join(QLatin1Char(' ')).toStdString());
            }
            saveNotesOf(ctx).restored[id()] = std::move(said);
        }
        // The analysis ledger after the commit: no entry when no library
        // keeps Seabass's analysis of the track, else the entry without
        // the grid of the library that got its own back.
        const auto *ledger = saveAnalysisLedger(ctx, stickRoot);
        const auto entry = ledger ? ledger->find(key) : infrastructure::local::AnalysisLedger::const_iterator{};
        if (ledger && entry != ledger->end()) {
            // What was said of the audio stays with the entry: a library
            // that keeps Seabass's grid keeps the grid made from that
            // decode. Where no library keeps it, the entry goes, the remark
            // with it.
            infrastructure::local::AnalysisLedgerEntry next = entry->second;
            if (rekordboxRestored) {
                next.rekordboxGrid.clear();
            }
            if (engineRestored) {
                next.engineGrid.clear();
            }
            const bool engineStillSeabass = !next.engineGrid.empty() && !engineRows.empty();
            const bool rekordboxStillSeabass = !next.rekordboxGrid.empty() && !m_pioneerRoot.isEmpty();
            if (!engineStillSeabass && !rekordboxStillSeabass) {
                forgetAnalysisAfterCommit(ctx, stickRoot, id(), key, Label);
            } else {
                recordAnalysisAfterCommit(ctx, stickRoot, id(), next, Label);
            }
        } else {
            forgetAnalysisAfterCommit(ctx, stickRoot, id(), key, Label);
        }
    } catch (const infrastructure::engine::UnknownEngineRateError &) {
        throw;  // the save puts back what this change wrote and goes on (#433)
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }

    std::string line;
    for (const std::string &part : done) {
        line += (line.empty() ? "" : "; ") + part;
    }
    ctx.log().record(std::string(Label) + ": restored the original analysis of " + name + ": " + line);
    noteRowsNotTold(ctx, subject(), besideNotTold);
    return ChangeOutcome::success();
}

}  // namespace seabass::gui
