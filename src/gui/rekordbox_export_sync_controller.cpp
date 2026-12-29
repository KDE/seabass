// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/rekordbox_export_sync_controller.hpp"
#include "gui/product_names.hpp"
#include "gui/unsupported_schema.hpp"

#include "domain/unread_cues.hpp"
#include "gui/unread_cues_text.hpp"
#include "infrastructure/database_read_copy.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "application/phased_progress.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/ports/track_metadata_probe.hpp"
#include "application/use_cases/carry_cues_to_new_grid.hpp"
#include "application/use_cases/copy_beat_grids.hpp"
#include "application/sync_analysis_policy.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "application/use_cases/summarize_engine_update.hpp"
#include "domain/cue_tolerance.hpp"
#include "domain/engine_tag_planning.hpp"
#include "domain/engine_update_planning.hpp"
#include "domain/metadata_restore.hpp"
#include "domain/rekordbox_baseline.hpp"
#include "domain/track_matching.hpp"
#include "gui/analysis_settings.hpp"
#include "gui/seabass_settings.hpp"
#include "gui/edit/changes/add_engine_track_change.hpp"
#include "gui/edit/changes/copy_analysis_change.hpp"
#include "gui/edit/changes/engine_membership_change.hpp"
#include "gui/edit/changes/engine_playlist_changes.hpp"
#include "gui/edit/changes/engine_tag_tree_change.hpp"
#include "gui/edit/changes/owned_change.hpp"
#include "gui/edit/changes/record_rekordbox_baseline_change.hpp"
#include "gui/edit/changes/remove_engine_track_change.hpp"
#include "gui/edit/changes/restore_metadata_change.hpp"
#include "gui/edit/changes/sync_plan_change.hpp"
#include "gui/edit/engine_tag_staging.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/rekordbox_baseline_ledger.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/preferences_category_names.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_path.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_waveform_reader.hpp"
#include "infrastructure/local/analysis_file_facts.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/local/beat_grid_ledger_file.hpp"
#include "infrastructure/local/cached_sample_rates.hpp"
#include "infrastructure/local/engine_update_stick_facts.hpp"
#include "infrastructure/local/kept_engine_analysis_file.hpp"
#include "infrastructure/local/kept_rekordbox_analysis_file.hpp"
#include "infrastructure/local/rekordbox_analysis_source.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/rekordbox/anlz_analysis_merge.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/anlz_path_index.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#ifdef SEABASS_HAVE_TAGLIB
#include "infrastructure/audio/taglib_metadata_probe.hpp"
#endif

namespace seabass::gui
{

// What one analysis read and decided, built on the worker with no access
// to the controller, and kept for stageSelected(): the baseline a save
// records is computed from the same reads as the proposal it answers.
// #236: tracks Seabass analysed whose analysis a rekordbox Export has
// replaced since, Engine still holding the grid Seabass left there.
struct ReplacedAnalysis
{
    int count = 0;
    // The ones rekordbox's grid may go over the one Seabass left on Engine
    // unasked, its own or one it copied from rekordbox before (#414), by
    // rekordbox track id: the save settles their cues too. A track with a
    // move row only while that row is ticked (`move` set). Every other one's
    // grid is a question, as it was before, and gets no permission.
    std::map<std::string, SyncAnalysisChange::Track::OverEngineGrid> settled;
    // Those whose analysis file still holds Seabass's own grid, rounded to
    // whole ms there: a sync copies no grid for them.
    std::set<std::string> stillSeabass;
};

struct RekordboxExportSyncAnalysis
{
    domain::EngineUpdateProposal proposal;
    // As read, for domain::nextBaseline.
    std::vector<domain::Track> rekordbox;
    std::vector<domain::PlaylistInfo> rekordboxPlaylists;
    // Track entries of a damaged export.pdb left out of `rekordbox` (#508).
    std::size_t rekordboxTracksLeftOut = 0;
    bool rekordboxTracksUncounted = false;
    bool rekordboxTracksMissing() const { return rekordboxTracksLeftOut > 0 || rekordboxTracksUncounted; }
    // The record as read; with what was left out shown again, as if nobody
    // had left that out (domain::offeringAgain).
    std::optional<domain::RekordboxBaseline> baseline;
    // How many rows an earlier save left out ("Leave Out", #570), and, shown
    // again, their items with rekordbox's state then.
    int keptOut = 0;
    std::map<std::string, std::string> shownKeptOut;
    std::uint64_t currentSequence = 0;
    std::string stickRoot;
    // The keys of this stick's tracks (#474), the proposal's and the
    // record's.
    std::function<std::string(const std::string &)> pathKeyOf;
    // A track by its baseline pathKey, to the file Engine finds it by: the
    // file of the Engine row the planner paired with it, when there is
    // one, else rekordbox's. A membership names its track and its "after"
    // anchor by key and by rekordbox's row, and EngineMembershipChange
    // finds the Engine row by file; a pair matched by name (a row whose
    // file is missing, OneStick) has two different files, and only
    // Engine's names its row there. A track added in the same save gets
    // rekordbox's file, which is the one AddEngineTrackChange writes.
    std::map<std::string, std::string> engineFileByKey;
    // Engine's playlists as read, by path, to the keys of the tracks in
    // them: who brought an entry (#559, settleItemOrigins).
    std::map<std::string, std::set<std::string>> engineMembers;
    // The My Tags of both sides (#369), as planned; null without any.
    std::shared_ptr<const domain::TagPlanInput> tags;
    // The grids and waveforms the save's rider leaves to an answer (#136),
    // by rekordbox track id: the ones the record says were answered with
    // Engine's side, unchanged since (not asked), and the ones asked again
    // over a write the rider would otherwise make.
    std::map<std::string, std::set<domain::AnalysisEdit::Part>> rememberedAnalysisAnswers;
    // Tracks whose analysis could not be compared, rekordbox track id to
    // title: said on the page, and left alone by the save.
    std::map<std::string, std::string> uncomparedAnalysis;
    // Tracks whose analysis differs but whose rekordbox answer could not be
    // carried out (Engine's own analysis cannot be kept first), rekordbox
    // track id to title and what was kept of it before: not asked, said on
    // the page, left alone.
    std::map<std::string, std::pair<std::string, application::EngineAnalysisFacts::Kept>> unkeepableAnalysis;
    ReplacedAnalysis replacedAnalysis;
    // The tracks whose cues were left alone, unread (#263).
    std::vector<domain::Track> unreadCues;
    // #440: OneLibrary's rating of each track whose rating the page may
    // write onto rekordbox, by file path, as read now, so the save can tell
    // a rating OneLibrary got since. `oneLibrary` false: the stick had no
    // OneLibrary; `oneLibraryRatingsRead` false: it had one and it could
    // not be read. A file missing from the map could not be told either.
    std::map<std::string, infrastructure::onelibrary::OneLibraryRatingsAsRead> oneLibraryRatings;
    bool oneLibrary = false;
    bool oneLibraryRatingsRead = false;
    // The ratings it can never give, and why: the save names the reason.
    infrastructure::onelibrary::OneLibraryRatingsLeftOut oneLibraryRatingsLeftOut;
    QString errorMessage;
    bool cancelled = false;
};

namespace
{

using domain::CueEdit;
using domain::EngineUpdateEdit;
using domain::MembershipEdit;
using domain::MetadataEdit;
using domain::PlaylistCreate;
using domain::PlaylistDelete;
using domain::PlaylistRename;
using domain::SyncPlan;
using domain::TrackToAdd;
using domain::TrackToRemove;
using Row = RekordboxExportSyncListModel::Row;
using Section = RekordboxExportSyncListModel::Section;

// A change this page stages with something of its own said about it: an
// id of its own (the chosen cues of a conflict, staged after the track's
// other cue write, which has the same id), a description (a rating sent
// to Engine is not "put back"), the unit and verb the save's summary
// is told in, or the units a cancel does not split
// (RekordboxExportSyncController::unitKeysOf()). Everything else
// is the wrapped change's, as OwnedChange has it. A change this page
// already owns keeps its id unless one is given:
// wrapping it a second time must not rename it.
class PageChange final : public OwnedChange
{
public:
    struct Said
    {
        QString id;
        QString description;
        QString unit;
        QString verb;
        QStringList unitKeys;
    };

    PageChange(std::unique_ptr<PendingChange> inner, Said said)
        : OwnedChange(rekordboxExportSyncOwner(), std::move(inner)), m_said(std::move(said))
    {
    }

    QString id() const override
    {
        if (!m_said.id.isEmpty()) {
            return m_said.id;
        }
        return inner().owner() == rekordboxExportSyncOwner() ? inner().id() : OwnedChange::id();
    }
    QString description() const override
    {
        return m_said.description.isEmpty() ? OwnedChange::description() : m_said.description;
    }
    QString unit() const override { return m_said.unit.isEmpty() ? OwnedChange::unit() : m_said.unit; }
    QString verb() const override { return m_said.verb.isEmpty() ? OwnedChange::verb() : m_said.verb; }
    QStringList unitKeys() const override
    {
        if (!m_said.unitKeys.isEmpty()) {
            return m_said.unitKeys;
        }
        return inner().owner() == rekordboxExportSyncOwner() ? inner().unitKeys() : OwnedChange::unitKeys();
    }

private:
    Said m_said;
};


QString q(const std::string &text)
{
    return QString::fromStdString(text);
}

// Whether a write onto rekordbox puts back what Seabass wrote there (the
// export dropped it) rather than Engine's value over rekordbox's. The
// planner says which.
bool restoresSeabassWrite(const domain::MetadataEdit &edit)
{
    return edit.restoresSeabassWrite;
}

QString titleOf(const domain::Track &track)
{
    return q(track.title.empty() ? track.filename : track.title);
}

int depthOf(const std::string &path)
{
    return static_cast<int>(std::count(path.begin(), path.end(), '/'));
}

std::shared_ptr<application::TrackMetadataProbe> metadataProbe()
{
#ifdef SEABASS_HAVE_TAGLIB
    return std::make_shared<infrastructure::audio::TagLibMetadataProbe>();
#else
    return std::make_shared<application::NullTrackMetadataProbe>();
#endif
}

// #136, with "Copy beat grids/waveforms from rekordbox to Engine when
// syncing" on: the tracks whose analysis a save of this proposal would copy
// (an Engine row the plan writes a rating, a comment or cues to, a
// conflict's choice included; a track the save adds has no analysis of
// Engine's own) are previewed through the writer with nothing written, as
// SyncAnalysisChange will write them, under differingIsConflict. A part
// both sides hold, and that differs, is a conflict of its own: rekordbox's
// side puts rekordbox's part over Engine's, Engine's side writes nothing.
// Until it is answered, the save's rider leaves that part alone. An empty
// side is never one: rekordbox without a grid or a waveform leaves Engine's
// as it is, and Engine without one (never analysed, or marked analysed with
// nothing stored) gets rekordbox's, or is left alone, as the rider decides.
// A track whose preview fails raises nothing: the rider then reads it again
// and leaves it alone if it still cannot. Runs on the analysis' worker.
//
// Answered with Engine's side (both left as they are), a conflict is
// recorded in the record's declined items under its key, with both sides'
// part as they were then (header.rekordboxState,
// infrastructure::local::analysisConflictState): rekordbox's grid or
// waveform, and Engine's as the player reads it. It is not raised again
// while that is the same; a change on either side raises it again. The
// parts so remembered come back in `remembered` (rekordbox track id to
// parts), for the stage: the save's rider leaves them out, as it leaves
// out a part answered now.
//
// A row whose flag is down over the player's own waveform takes
// rekordbox's only as a completion (the writer raises the difference only
// where one is possible): the answer then writes rekordbox's whole
// analysis (AnalysisEdit::completesRow).
using RememberedAnalysisAnswers = std::map<std::string, std::set<domain::AnalysisEdit::Part>>;

void raiseAnalysisConflicts(domain::EngineUpdateProposal &proposal, const QString &rekordboxPath,
                            const QString &enginePath, const SyncAnalysisStaging &staging,
                            const std::optional<domain::RekordboxBaseline> &baseline,
                            RememberedAnalysisAnswers &remembered, std::map<std::string, std::string> &uncompared,
                            std::map<std::string, std::pair<std::string, application::EngineAnalysisFacts::Kept>> &unkeepable,
                            ReplacedAnalysis &replaced,
                            const application::CancellationToken &cancel)
{
    struct Pair
    {
        domain::Track rekordbox;
        domain::Track engine;
        std::string pathKey;
    };
    std::vector<Pair> pairs;
    std::set<std::string> seen;
    std::map<std::string, int> perEngineRow;
    // #236: the keys of the rows (not a conflict's) that bring each track
    // into the save, by rekordbox track id; and the tracks, by path key,
    // with a cue row or a cue conflict, either way. Those cues were settled
    // when the page was read, for the places they have now: a move of
    // Engine's beside them would leave the two libraries apart.
    std::map<std::string, std::vector<std::string>> rowKeys;
    std::set<std::string> cueRows;
    // Those with nothing about their cues but one row, rekordbox's onto
    // Engine: Engine's cues as it leaves them.
    std::map<std::string, std::vector<domain::CuePoint>> cuesAfterRow;
    const auto add = [&](const domain::Track &rekordbox, const domain::Track &engine, const std::string &pathKey) {
        if (rekordbox.sourceId.empty() || engine.sourceId.empty() || rekordbox.filePath.empty() || pathKey.empty()
            || !seen.insert(rekordbox.sourceId).second) {
            return;
        }
        ++perEngineRow[engine.sourceId];
        pairs.push_back({rekordbox, engine, pathKey});
    };
    // #368: a genre is written alone. It brings no track in for the
    // analysis copy, or a genre would put rekordbox's grid over Engine's.
    const auto addEdit = [&](const EngineUpdateEdit &edit) {
        if (const auto *m = std::get_if<MetadataEdit>(&edit); m && m->direction == MetadataEdit::Direction::ToEngine
            && m->field != MetadataEdit::Field::Genre) {
            add(m->rekordbox, m->engine, m->pathKey);
        } else if (const auto *c = std::get_if<CueEdit>(&edit); c && c->plan.direction == SyncPlan::Direction::ToB) {
            add(c->plan.match.trackA, c->plan.match.trackB, c->pathKey);
        }
    };
    for (const auto &e : proposal.metadataToEngine) {
        addEdit(e);
        if (e.direction == MetadataEdit::Direction::ToEngine && e.field != MetadataEdit::Field::Genre) {
            rowKeys[e.rekordbox.sourceId].push_back(e.header.key);
        }
    }
    for (const auto &e : proposal.cuesToEngine) {
        addEdit(e);
        cueRows.insert(e.pathKey);
        if (e.plan.direction == SyncPlan::Direction::ToB) {
            cuesAfterRow.emplace(e.pathKey, e.plan.cuesToApply);
        }
    }
    for (const auto &e : proposal.cuesToRekordbox) {
        cueRows.insert(e.pathKey);
        cuesAfterRow.erase(e.pathKey);
    }
    for (const auto &conflict : proposal.conflicts) {
        for (const auto &e : conflict.rekordboxChoice) {
            addEdit(e);
        }
        if (!conflict.header.cueItems.empty()) {
            cueRows.insert(conflict.pathKey);
            cuesAfterRow.erase(conflict.pathKey);
        }
        for (const auto *choice : {&conflict.rekordboxChoice, &conflict.engineChoice}) {
            for (const auto &e : *choice) {
                if (const auto *c = std::get_if<CueEdit>(&e)) {
                    cueRows.insert(c->pathKey);
                    cuesAfterRow.erase(c->pathKey);
                }
            }
        }
    }
    // Two rekordbox tracks for one Engine row: the rider leaves the row
    // alone (tracksForAnalysis), so there is nothing to ask.
    std::erase_if(pairs, [&](const Pair &p) { return perEngineRow[p.engine.sourceId] > 1; });
    if (pairs.empty() || !staging.any()) {
        return;
    }
    // #236: what Seabass analysed on this stick. With beat grids not copied
    // Engine's cues stay right on Engine's grid, and nothing is read.
    const SeabassAnalysisRecord seabassRecord =
        staging.options.grids ? SeabassAnalysisRecord::read(staging.stickRoot) : SeabassAnalysisRecord{};

    const std::string pioneer = rekordboxPath.toStdString();
    const std::string &stickRoot = staging.stickRoot;
    std::string ledgerError;
    const auto ledger = infrastructure::local::readBeatGridLedger(pathFromUtf8(stickRoot), &ledgerError);
    std::unique_ptr<infrastructure::rekordbox::AnlzPathIndex> index;
    try {
        index = std::make_unique<infrastructure::rekordbox::AnlzPathIndex>(pioneer);
    } catch (const std::exception &) {
        // Each track then finds its analysis file the slow way.
    }
    // The preview reads m.db from a copy when a read of the stick's own
    // would write beside it (#110); the audio and overview files it looks
    // at are the stick's own.
    const infrastructure::StickDatabaseRead read = infrastructure::StickDatabaseRead::engine(enginePath.toStdString());
    infrastructure::engine::LibdjinteropEngineCueWriter writer(read.rootUtf8());
    writer.setAudioRoot(enginePath.toStdString());
    writer.setOverviewFileRoot(enginePath.toStdString());
    // Read only: a preview finds what is kept and never writes it.
    infrastructure::local::StickKeptEngineAnalysisStore kept(pathFromUtf8(stickRoot));
    writer.setKeptAnalysisStore(&kept);
    const auto probe = SyncAnalysisStaging::metadataProbe();
    infrastructure::local::CachedSampleRates rates(stickRoot, *probe);
    writer.setLeadInSource([&rates](const std::string &file) { return rates.leadInOf(file); });
    writer.setSampleRateSource([&rates](const std::string &file) { return rates.rateOf(file); });

    // #236: where the track's grids stand against Seabass's own record
    // (seabassGridOnEngine): Replaced is counted on the page; the copy
    // below is given what that state asks (adjustForSeabassGrid).
    const auto seabassCheckOf = [&](const Pair &pair, const application::BeatGridCopyItem &item) {
        return seabassGridOnEngine(seabassRecord, stickRoot, pair.rekordbox, item.ledgerKey, pair.engine.sourceId,
                                   writer);
    };
    const double cueFollowMs = storedCueFollowThresholdMs(openSeabassSettings());
    const application::AnalysisFileFactsSource facts = [&rates](const application::BeatGridCopyItem &item) {
        return infrastructure::local::analysisFileFactsOf(item, rates);
    };
    application::AnalysisCopyOptions options = staging.options;
    options.previewOnly = true;
    options.overwriteEngineEdits = false;
    options.overwritePlayerWaveforms = false;
    options.differingIsConflict = true;
    options.skipOverviewFile = false;
    options.zeroLoudness = false;

    using Outcome = application::BeatGridWriteResult::Outcome;
    using Waveform = application::AnalysisImportResult::Waveform;
    using Part = domain::AnalysisEdit::Part;
    // #236: the one place that decides whether rekordbox's grid may go over
    // the one Seabass left on Engine, its own or one it copied from rekordbox
    // before (#414: `seabass` NotSeabass): settled, the track in `settled`, or a
    // question, and then what its conflict adds to say why. Settled only when
    // this save settles the track's cues, which were set against Seabass's
    // grid: there are none, the grid does not move at any of them
    // (application::gridAtCues()), or a move row takes them along. In doubt,
    // and with `mustAsk`, a question.
    const std::string cuesStay = " With rekordbox's, Engine's cue points stay where they are and may be off the beat.";
    const auto decideReplacedGrid = [&](const Pair &pair, const application::RekordboxAnalysis &analysis,
                                        const SeabassGridCheck &seabass, bool mustAsk) -> std::string {
        const bool copied = seabass.state == SeabassGridCheck::State::NotSeabass;
        const std::string replacedText =
            std::string(copied ? " Seabass copied this track's beat grid from rekordbox before, and rekordbox's has changed "
                                 "since: Engine has the earlier one"
                               : " Seabass analysed this track, and a rekordbox Export has replaced that analysis since: "
                                 "Engine's beat grid is Seabass's")
            + (pair.engine.cues.empty() ? "." : ", and its cue points were set against it.");
        SyncAnalysisChange::Track::OverEngineGrid over;
        over.engine = pair.engine;
        over.engineGrid = seabass.engineGrid;
        over.datGrid = seabass.datGrid;
        const std::string &id = pair.rekordbox.sourceId;
        const auto settledUnlessAsked = [&]() -> std::string {
            if (mustAsk) {
                return replacedText;
            }
            replaced.settled.emplace(id, std::move(over));
            return {};
        };
        if (domain::unreadAmong({&pair.engine}) != nullptr || pair.engine.cueRateUnverified) {
            return replacedText + " Seabass could not read those cue points whole, so it cannot tell whether they are "
                                  "on rekordbox's beats.";
        }
        if (pair.engine.cues.empty()) {
            return settledUnlessAsked();
        }
        // Engine's beats where the cues are: the reader puts an MP3's cues on
        // rekordbox's timeline, and gives the grid as Engine has it (#50).
        std::vector<double> engineBeats;
        try {
            for (const double beat : writer.playedBeatsMs(pair.engine.sourceId)) {
                engineBeats.push_back(beat + pair.engine.engineCueWriteShiftMs);
            }
        } catch (const std::exception &) {
            engineBeats.clear();
        }
        std::vector<double> newBeats;
        for (const domain::Beat &beat : analysis.beats) {
            newBeats.push_back(beat.timeMs);
        }
        // rekordbox's cues go over Engine's in this save, and they belong to
        // rekordbox's grid. None of Engine's own is left beside them.
        // The main cue the player set by itself is no one's to keep on a beat.
        std::optional<double> untouched = writer.untouchedMainCueMs(pair.engine.sourceId);
        if (untouched) {
            *untouched += pair.engine.cueTimelineShiftMs;
        }
        const auto stranded = [&](const std::vector<domain::CuePoint> &cues) {
            return application::gridOverCues(application::withoutMainCueAt(cues, untouched), engineBeats, newBeats)
                != application::GridOverCues::GoesIn;
        };
        if (const auto after = cuesAfterRow.find(pair.pathKey); !mustAsk && after != cuesAfterRow.end()
            && domain::unreadAmong({&pair.rekordbox}) == nullptr && !domain::rekordboxCuesUnread(pair.rekordbox)
            && !stranded(after->second)) {
            over.onlyWithCueRow = true;
            return settledUnlessAsked();
        }
        using application::GridAtCues;
        // A cue row of this save brings cue points of its own: only the test
        // above looks at those.
        const bool cueRow = cueRows.count(pair.pathKey) > 0;
        switch (application::gridAtCues(pair.engine.cues, engineBeats, newBeats)) {
        case GridAtCues::NoOldGrid:
            return replacedText + " Seabass could not read that beat grid, so it cannot tell whether they are on "
                                  "rekordbox's beats.";
        case GridAtCues::TooDifferent:
            if (!cueRow && !stranded(pair.engine.cues)) {
                return settledUnlessAsked();
            }
            return replacedText + " The two beat grids differ too much to tell which beat a cue point was on: with "
                                  "rekordbox's, Engine's cue points stay where they are and may be off the beat.";
        case GridAtCues::Same:
            // Engine's own cues stay on their beats. The ones this save
            // brings have not passed the test above.
            if (!cueRow) {
                return settledUnlessAsked();
            }
            return replacedText + " This sync also changes this track's cue points, and Seabass cannot tell whether they "
                                  "would all be on the beat with rekordbox's grid.";
        case GridAtCues::Moves:
            break;
        }
        const application::CueGridPlan plan = application::planCueGridMoves(pair.engine.cues, engineBeats, newBeats);
        const auto keys = rowKeys.find(id);
        // Nothing to move with the grid, and nothing it takes off a beat.
        if (!cueRow && plan.verdict != application::CueGridPlan::Verdict::Moves && !stranded(pair.engine.cues)) {
            return settledUnlessAsked();
        }
        if (mustAsk || plan.verdict != application::CueGridPlan::Verdict::Moves || cueRow || keys == rowKeys.end()) {
            return replacedText + cuesStay;
        }
        // rekordbox's own cues were set against rekordbox's grid. One that is
        // level with Engine's may have come from there, set against Seabass's:
        // which it is cannot be told.
        if (domain::unreadAmong({&pair.engine, &pair.rekordbox}) != nullptr || domain::rekordboxCuesUnread(pair.rekordbox)) {
            return replacedText + " Seabass could not read rekordbox's cue points whole, so it cannot tell where these "
                                  "belong."
                + cuesStay;
        }
        const application::CounterpartsLeft apart = application::counterpartsLeft(
            pair.engine.cues, plan, pair.engine.engineCueWriteShiftMs, pair.rekordbox.cues,
            domain::cueToleranceFor(pair.rekordbox.bpm, pair.engine.bpm).unsureUpToMs);
        if (!apart.none()) {
            return replacedText
                + (apart.level > 0 ? " rekordbox has at least one of them at the same place as Engine now, so moving them "
                                     "with the beat grid would take the two apart."
                                   : "")
                + (apart.apart > 0 ? " rekordbox has at least one of them at another place, and not where the beat grid "
                                     "would move it."
                                   : "")
                + cuesStay;
        }
        domain::CueGridMoveEdit move;
        move.header.key = domain::cueGridMoveItemKey(pair.pathKey);
        move.header.rekordboxState = seabass.datGrid + "|" + seabass.engineGrid;
        // Left unticked before, both grids as they were then: a question.
        if (baseline) {
            const auto left = baseline->declined.find(move.header.key);
            if (left != baseline->declined.end() && left->second == move.header.rekordboxState) {
                return replacedText + cuesStay;
            }
        }
        move.header.reason = domain::EngineUpdateReason::RekordboxChanged;
        move.header.reasonText =
            std::string(copied ? "Seabass copied this track's beat grid from rekordbox before, and rekordbox's has changed "
                                 "since. Engine's cue points were set against the earlier one"
                               : "Seabass analysed this track, and a rekordbox Export has replaced that analysis since. "
                                 "Engine's cue points were set against Seabass's beat grid")
            + ": ticked, rekordbox's goes to Engine and they move with it; unticked, neither is written.";
        move.header.checkedByDefault = application::cuesFollowOnTheirOwn(plan, cueFollowMs);
        move.header.dependsOnOneOf = keys->second;
        move.rekordbox = pair.rekordbox;
        move.engine = pair.engine;
        move.pathKey = pair.pathKey;
        move.largestMoveMs = application::largestCueMoveMs(plan);
        move.cuesMoving = static_cast<int>(plan.moves.size());
        for (std::size_t i = 0; i < pair.engine.cues.size(); ++i) {
            const bool moves = std::any_of(plan.moves.begin(), plan.moves.end(),
                                           [i](const application::CueGridMove &m) { return m.cueIndex == i; });
            if (!moves && application::gridAtCues({pair.engine.cues[i]}, engineBeats, newBeats) == GridAtCues::Moves) {
                ++move.cuesStaying;
            }
        }
        move.engineGrid = seabass.engineGrid;
        over.move = SyncAnalysisChange::Track::OverEngineGrid::CueMove{std::move(engineBeats), move.largestMoveMs,
                                                                                pair.rekordbox.cues};
        replaced.settled.emplace(id, std::move(over));
        proposal.cueMovesToEngine.push_back(std::move(move));
        return {};
    };
    for (const Pair &pair : pairs) {
        cancel.throwIfCancelled();
        const application::BeatGridCopyItem item =
            application::beatGridCopyItemFor(pair.rekordbox, pair.engine.sourceId, stickRoot);
        application::RekordboxAnalysis analysis;
        application::AnalysisItemOutcome outcome;
        std::optional<domain::TrackAnalysis> engineNow;
        const SeabassGridCheck seabass = seabassCheckOf(pair, item);
        std::map<std::string, std::string> ownLedger;
        // #236: why the grid is asked about all the same, for the conflict.
        std::string seabassReason;
        // An answer the record holds for a part of this track: a write the
        // rider would now make there without a difference (a grid of the
        // ledger's unlocked since) is no longer what was answered, and is
        // asked again rather than written.
        const auto answeredBefore = [&](Part part) {
            return baseline && baseline->declined.count(domain::analysisItemKey(part, pair.pathKey)) > 0;
        };
        const auto asked = [&](Part part) {
            const bool grid = part == Part::Grid;
            if (grid ? outcome.result.grid.outcome == Outcome::DiffersFromEngine
                     : outcome.result.waveform == Waveform::DiffersFromEngine) {
                return true;
            }
            return answeredBefore(part)
                && (grid ? outcome.result.grid.outcome == Outcome::Written
                         : outcome.result.waveform == Waveform::Written);
        };
        try {
            analysis = infrastructure::local::rekordboxAnalysisOf(pioneer, item, index.get(), options.grids,
                                                                   options.waveforms);
            application::AnalysisCopyOptions copy = options;
            const std::map<std::string, std::string> *own = &ledger;
            adjustForSeabassGrid(seabass, item.ledgerKey, copy, own, ownLedger);
            outcome = application::importAnalysisItem(item, analysis, writer, *own, copy, facts);
            // #430: beat data that is there and cannot be read is not "no
            // grid". playsGrid() throws for it: the track is not compared.
            if (outcome.result.grid.outcome == Outcome::Written) {
                writer.playsGrid(item.engineTrackId);
            }
            if (seabass.state == SeabassGridCheck::State::Unchanged) {
                replaced.stillSeabass.insert(pair.rekordbox.sourceId);
            } else if (seabass.state == SeabassGridCheck::State::Replaced) {
                ++replaced.count;
                const bool locked = outcome.result.grid.outcome == Outcome::DiffersFromEngine;
                if (locked || outcome.result.grid.outcome == Outcome::Written) {
                    seabassReason = decideReplacedGrid(pair, analysis, seabass, answeredBefore(Part::Grid) || locked);
                }
                if (locked) {
                    seabassReason += " It is locked on Engine.";
                } else if (!seabassReason.empty()) {
                    application::AnalysisCopyOptions ask = options;
                    ask.mayReplaceGrid = false;
                    outcome = application::importAnalysisItem(item, analysis, writer, ledger, ask, facts);
                }
            } else if (seabass.state == SeabassGridCheck::State::Unknown) {
                seabassReason = seabass.halfRecord
                    ? " Seabass's own record of this track's analysis is incomplete, so it cannot tell whether a rekordbox "
                      "Export has replaced that analysis."
                    : " Seabass could not read its own record of this track's analysis, so it cannot tell whether Engine's "
                      "beat grid is Seabass's.";
                if (!pair.engine.cues.empty()) {
                    seabassReason += cuesStay;
                }
            } else if (outcome.result.grid.outcome == Outcome::Written) {
                // #414: over a grid Seabass copied before. Into a row
                // without one it goes unasked: no cue was set against it.
                SeabassGridCheck copied = seabass;
                readGridsNow(copied, stickRoot, pair.rekordbox, item.engineTrackId, writer);
                if (!copied.engineGrid.empty()) {
                    seabassReason = decideReplacedGrid(pair, analysis, copied, answeredBefore(Part::Grid));
                }
                if (!seabassReason.empty()) {
                    application::AnalysisCopyOptions ask = options;
                    ask.mayReplaceGrid = false;
                    outcome = application::importAnalysisItem(item, analysis, writer, ledger, ask, facts);
                }
            }
            if (asked(Part::Grid) || asked(Part::Waveform)) {
                engineNow = infrastructure::engine::readTrackAnalysis(enginePath.toStdString(), pair.engine.sourceId);
            }
        } catch (const std::exception &e) {
            // This track alone, named on the page; the save leaves its
            // analysis alone (the rider skips it), so nothing is said to
            // differ that was not compared.
            qWarning("Sync after %s Export: the analysis of \"%s\" (%s track %s) was not compared: %s",
                     productName(domain::product_names::kRekordbox).toUtf8().constData(), pair.rekordbox.title.c_str(),
                     productName(domain::product_names::kEngineDj).toUtf8().constData(), item.engineTrackId.c_str(), e.what());
            uncompared[pair.rekordbox.sourceId] =
                pair.rekordbox.title.empty() ? pair.rekordbox.filename : pair.rekordbox.title;
            // Nor is a move offered that the save would skip.
            replaced.settled.erase(pair.rekordbox.sourceId);
            std::erase_if(proposal.cueMovesToEngine, [&](const domain::CueGridMoveEdit &move) {
                return move.rekordbox.sourceId == pair.rekordbox.sourceId;
            });
            continue;
        }
        for (const Part part : {Part::Grid, Part::Waveform}) {
            const bool grid = part == Part::Grid;
            if (!asked(part)) {
                continue;
            }
            // Asked again over a write the rider would make: the rider
            // leaves the part to the conflict.
            if (grid ? outcome.result.grid.outcome == Outcome::Written
                     : outcome.result.waveform == Waveform::Written) {
                remembered[pair.rekordbox.sourceId].insert(part);
            }
            // A flag down over the player's waveform: rekordbox's goes in
            // only with the rest of its analysis, a completion.
            const bool completesRow =
                !grid && (outcome.result.grid.outcome == Outcome::RowNotAnalysed || outcome.result.completedRow);
            // The digest of what the answer reads, as SyncAnalysisChange
            // reads it: this part alone, or both for a completion.
            application::RekordboxAnalysis shown = analysis;
            if (!grid && !completesRow) {
                shown.beats.clear();
            } else if (grid) {
                shown.threeBandPreview.reset();
                shown.colourPreview.reset();
                shown.scrollEntries.reset();
            }
            domain::EngineUpdateConflict conflict;
            conflict.header.key = domain::analysisItemKey(part, pair.pathKey);
            conflict.header.rekordboxState =
                infrastructure::local::analysisConflictState(grid, analysis, *engineNow, outcome.result.rowLocked);
            if (baseline) {
                // Answered with Engine's side, and neither side changed since.
                const auto answered = baseline->declined.find(conflict.header.key);
                if (answered != baseline->declined.end() && answered->second == conflict.header.rekordboxState) {
                    remembered[pair.rekordbox.sourceId].insert(part);
                    continue;
                }
            }
            // The answer as it would be staged, previewed: one that cannot
            // be carried out (Engine's own analysis cannot be kept first,
            // what was kept of it before being unreadable) is not offered.
            // The track is named on the page instead, and left alone.
            {
                application::AnalysisCopyOptions answer = options;
                answer.differingIsConflict = false;
                answer.grids = grid || completesRow;
                answer.waveforms = !grid;
                answer.overwriteEngineEdits = answer.grids;
                answer.overwritePlayerWaveforms = answer.waveforms;
                bool keepable = true;
                try {
                    const auto answered = application::importAnalysisItem(item, analysis, writer, ledger, answer, facts);
                    keepable = answered.result.grid.outcome != Outcome::CannotKeepEngines
                        && answered.result.waveform != Waveform::CannotKeepEngines;
                } catch (const std::exception &) {
                    keepable = false;
                }
                if (!keepable) {
                    auto kept = application::EngineAnalysisFacts::Kept::None;
                    try {
                        kept = writer.engineAnalysisFacts(item.engineTrackId, item.ledgerKey).kept;
                    } catch (const std::exception &) {
                    }
                    unkeepable[pair.rekordbox.sourceId] = {
                        pair.rekordbox.title.empty() ? pair.rekordbox.filename : pair.rekordbox.title, kept};
                    continue;
                }
            }
            conflict.header.conflict = true;
            conflict.header.reason = domain::EngineUpdateReason::AnalysisDiffers;
            conflict.header.reasonText = grid
                ? "rekordbox and Engine each have a beat grid for this track, and they differ. Seabass never "
                  "writes a beat grid into rekordbox, so keeping Engine's leaves both as they are."
                : "rekordbox and Engine each have a waveform for this track, and they differ. Seabass never "
                  "writes a waveform into rekordbox, so keeping Engine's leaves both as they are.";
            if (grid) {
                conflict.header.reasonText += seabassReason;
            }
            if (completesRow) {
                conflict.header.reasonText += " The player has not finished analysing the track, so rekordbox's "
                                              "waveform goes in only with the rest of rekordbox's analysis: its "
                                              "beat grid, tempo and key too. The player's waveform is kept on the "
                                              "stick first.";
                if (!pair.engine.cues.empty()) {
                    conflict.header.reasonText += cuesStay;
                }
            }
            conflict.pathKey = pair.pathKey;
            conflict.rekordboxSide = grid ? "Use rekordbox's beat grid on Engine"
                : completesRow            ? "Use rekordbox's analysis (beat grid, waveform, tempo and key) on Engine"
                                          : "Use rekordbox's waveform on Engine";
            conflict.engineSide = grid ? "Keep Engine's beat grid, and leave both as they are"
                                       : "Keep Engine's waveform, and leave both as they are";
            domain::AnalysisEdit edit;
            edit.header = conflict.header;
            edit.header.conflict = false;
            edit.header.checkedByDefault = true;
            edit.part = part;
            edit.completesRow = completesRow;
            edit.engineLocked = outcome.result.rowLocked;
            edit.rekordbox = pair.rekordbox;
            edit.engine = pair.engine;
            edit.pathKey = pair.pathKey;
            edit.analysisDigest = infrastructure::local::rekordboxAnalysisDigest(shown);
            conflict.rekordboxChoice.push_back(std::move(edit));
            proposal.conflicts.push_back(std::move(conflict));
        }
    }
    rates.save();
}


// #440: OneLibrary's ratings of the tracks whose rating the proposal may
// write onto rekordbox (a restore, or either side of a conflict), in one
// query, and only when there is such a track: none, and nothing is read.
void readOneLibraryRatings(RekordboxExportSyncAnalysis &result, const std::string &pioneer)
{
    std::vector<std::string> files;
    const auto take = [&files](const domain::EngineUpdateEdit &edit) {
        if (const auto *m = std::get_if<MetadataEdit>(&edit); m && m->field == MetadataEdit::Field::Rating
            && m->direction == MetadataEdit::Direction::ToRekordbox && !m->rekordbox.filePath.empty()) {
            files.push_back(m->rekordbox.filePath);
        }
    };
    for (const auto &m : result.proposal.restoresToRekordbox) {
        take(m);
    }
    for (const auto &c : result.proposal.conflicts) {
        for (const auto &edit : c.rekordboxChoice) {
            take(edit);
        }
        for (const auto &edit : c.engineChoice) {
            take(edit);
        }
    }
    if (files.empty() || !infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneer)) {
        return;
    }
    result.oneLibrary = true;
    infrastructure::onelibrary::OneLibraryRatingsLeftOut &leftOut = result.oneLibraryRatingsLeftOut;
    try {
        result.oneLibraryRatings = infrastructure::onelibrary::oneLibraryRatingsOf(pioneer, files, &leftOut);
        // No rating column: nothing was read, and the save leaves the
        // ratings alone (nullopt to RestoreMetadataChange).
        result.oneLibraryRatingsRead = !leftOut.noRatingColumn;
    } catch (const std::exception &) {
        // Not a failed analysis: the save leaves these ratings alone and
        // says so (RestoreMetadataChange::setOneLibraryRatingAsRead()).
        // The rows stay ticked with no remark: nothing is written over,
        // and whether the database can be read at Save is not known here.
        // A missing rating column and a file in two other spellings are
        // not this case: they are for good, so their rows say so below
        // and are not ticked, as choosing anew can never help them.
        return;
    }

    // A rating OneLibrary holds that is neither the one the row would
    // write nor the one export.pdb holds now, or rows of the track there
    // that hold different ratings: the page would otherwise never show
    // it, and a tick taken as given would write over it. The row's reason
    // line names it and says what a tick does, and the row is not ticked
    // by itself, so writing over it is a choice; left unticked it is
    // offered again, not declined (#448). Either side
    // of a conflict that writes onto rekordbox names it too; a conflict is
    // never ticked by itself. A rating there that cannot be read already
    // now, or never can (no rating column, two other spellings): the save
    // would leave it alone in both halves (Unreadable), so the row says
    // so, and what helps instead, and is not ticked.
    const auto starsWords = [](const std::optional<int64_t> &stars) {
        return !stars ? std::string("no rating")
            : *stars == 1 ? std::string("1 star")
                          : std::to_string(*stars) + " stars";
    };
    // What the row says of OneLibrary's rating: `several` when it is the
    // ratings of rows that disagree, `unreadable` when one cannot be read.
    struct Otherwise
    {
        std::string text;
        bool several = false;
        bool unreadable = false;
    };
    const std::string unreadableText =
        "OneLibrary holds a rating for this track that Seabass cannot read, so a save leaves its rating alone in "
        "rekordbox and in OneLibrary. To change it, set the rating in rekordbox and export to this stick again.";
    // The same for a rating Seabass can never read: none of a OneLibrary
    // that keeps no ratings, or a track it lists under two other spellings.
    const std::string noRatingColumnText =
        "OneLibrary on this stick keeps no ratings, so a save leaves this track's rating alone in rekordbox and in "
        "OneLibrary. To change it, set the rating in rekordbox and export to this stick again.";
    const std::string twoSpellingsText =
        "OneLibrary lists this track under two other spellings of its file name, so Seabass cannot tell which "
        "rating is its, and a save leaves its rating alone in rekordbox and in OneLibrary. To change it, set the "
        "rating in rekordbox and export to this stick again.";
    const auto oneLibraryOtherwise = [&](const MetadataEdit &m) -> std::optional<Otherwise> {
        switch (leftOut.of(m.rekordbox.filePath)) {
        case infrastructure::onelibrary::OneLibraryRatingNever::NoRatingColumn:
            return Otherwise{noRatingColumnText, false, true};
        case infrastructure::onelibrary::OneLibraryRatingNever::TwoSpellings:
            return Otherwise{twoSpellingsText, false, true};
        case infrastructure::onelibrary::OneLibraryRatingNever::No:
            break;
        }
        const auto found = result.oneLibraryRatings.find(m.rekordbox.filePath);
        if (found == result.oneLibraryRatings.end() || found->second.empty()) {
            return std::nullopt;
        }
        const auto &rows = found->second;
        if (std::any_of(rows.begin(), rows.end(), [](const auto &r) { return !r.readable; })) {
            return Otherwise{unreadableText, false, true};
        }
        std::optional<int64_t> oneLibrary;
        if (!infrastructure::onelibrary::oneRatingOf(rows, &oneLibrary)) {
            std::set<std::optional<int64_t>> held;
            for (const auto &r : rows) {
                held.insert(infrastructure::onelibrary::oneLibraryStars(r.rating));
            }
            std::string list;
            std::size_t i = 0;
            for (const auto &stars : held) {
                list += (i == 0 ? "" : i + 1 == held.size() ? " and " : ", ") + starsWords(stars);
                ++i;
            }
            return Otherwise{"OneLibrary lists this track " + std::to_string(rows.size())
                                 + " times, with different ratings (" + list + ")",
                             true, false};
        }
        const auto stars = [](const std::optional<int> &rating) {
            return infrastructure::onelibrary::oneLibraryStars(rating ? std::optional<int64_t>(*rating) : std::nullopt);
        };
        if (oneLibrary == stars(m.rating) || oneLibrary == stars(m.rekordbox.rating)) {
            return std::nullopt;
        }
        return Otherwise{"OneLibrary has " + starsWords(oneLibrary)};
    };
    const auto over = [](const Otherwise &o) { return o.several ? std::string(" over them.") : std::string(" over it."); };
    const auto written = [&](const MetadataEdit &m) {
        return starsWords(m.rating ? std::optional<int64_t>(*m.rating) : std::nullopt);
    };
    const auto remark = [](domain::EngineUpdateItemHeader &header, const std::string &text) {
        std::string &reason = header.reasonText;
        if (!reason.empty()) {
            reason += reason.back() == '.' ? " " : ". ";
        }
        reason += text;
    };
    for (auto &m : result.proposal.restoresToRekordbox) {
        if (m.field != MetadataEdit::Field::Rating || m.direction != MetadataEdit::Direction::ToRekordbox) {
            continue;
        }
        if (const auto o = oneLibraryOtherwise(m)) {
            remark(m.header, o->unreadable ? o->text : o->text + ": ticking this row writes " + written(m) + over(*o));
            m.header.checkedByDefault = false;
        }
    }
    for (auto &c : result.proposal.conflicts) {
        for (auto *choice : {&c.rekordboxChoice, &c.engineChoice}) {
            for (auto &edit : *choice) {
                auto *m = std::get_if<MetadataEdit>(&edit);
                if (!m || m->field != MetadataEdit::Field::Rating
                    || m->direction != MetadataEdit::Direction::ToRekordbox) {
                    continue;
                }
                if (const auto o = oneLibraryOtherwise(*m)) {
                    remark(m->header, o->unreadable ? o->text : o->text + ": this answer writes " + written(*m) + over(*o));
                    if (c.header.reasonText.find(o->text) == std::string::npos) {
                        remark(c.header, o->unreadable ? o->text : o->text + ".");
                    }
                }
            }
        }
    }
}

RekordboxExportSyncAnalysis runAnalysis(const QString &rekordboxPath, const QString &enginePath,
                                        const SyncAnalysisStaging &analysisStaging, bool showKeptOut,
                                        const std::shared_ptr<QtProgressReporter> &reporter,
                                        application::CancellationToken cancel)
{
    RekordboxExportSyncAnalysis result;
    try {
        if (rekordboxPath.isEmpty() || enginePath.isEmpty()) {
            throw std::runtime_error("Sync after " + std::string(domain::product_names::kRekordbox)
                                     + " Export needs a stick with both a " + std::string(domain::product_names::kRekordbox)
                                     + " export and an " + std::string(domain::product_names::kEngineDjLibrary) + ".");
        }
        // The cache is keyed by the path as the session names it, so a
        // save's invalidation reaches these entries.
        const std::string pioneer = rekordboxPath.toStdString();
        const std::string engine = enginePath.toStdString();

        // First: a damaged record fails here, before the long reads, and
        // the page falls back only for a stick that has none.
        application::EngineUpdateStickFacts facts = infrastructure::local::readEngineUpdateStickFacts(
            pathToUtf8(pathFromQString(rekordboxPath)), pathToUtf8(pathFromQString(enginePath)));
        cancel.throwIfCancelled();

        auto &cache = LibraryCatalogCache::instance();
        std::optional<size_t> planned = 0;
        const auto addUnits = [&planned](std::optional<size_t> units) {
            if (planned && units) {
                *planned += *units;
            } else {
                planned = std::nullopt;
            }
        };
        addUnits(cache.plannedUnits("rekordbox", pioneer, LibraryCatalogCache::Detail::Full, cancel));
        addUnits(cache.plannedUnits("engine", engine, LibraryCatalogCache::Detail::Full, cancel));
        application::PhasedProgress progress(*reporter, "Comparing the libraries", planned.value_or(0));

        // Full: the file checks and lengths matching needs, and Engine's
        // cues at each file's own rate (the Cues stage's sample-rate
        // source), so a 48 kHz file's cues are not read 9 percent late.
        //
        // A damaged export.pdb entry (#508): a track left out is planned
        // around (no removal offered while one is missing), damaged
        // playlists stop the page, as every damaged entry used to.
        LibraryCatalogCache::StagedTracks rekordboxRead =
            cache.stagedTracksAllowingDamage("rekordbox", pioneer, LibraryCatalogCache::Detail::Full, progress, cancel);
        if (!rekordboxRead.damage.playlistsUnread.empty()) {
            throw domain::CatalogDamaged(rekordboxRead.damage);
        }
        std::vector<domain::Track> rekordboxTracks = std::move(rekordboxRead.tracks);
        LibraryCatalogCache::StagedTracks engineRead =
            cache.stagedTracksFor("engine", engine, LibraryCatalogCache::Detail::Full, progress, cancel);
        cancel.throwIfCancelled();
        // Engine's likewise: the playlists' names may read where their songs
        // do not, and every song would count as taken out in Engine, a
        // playlist as one with nothing in it to lose (#643).
        if (!engineRead.enginePlaylistsUnread.empty()) {
            cache.invalidate("engine", engine);
            throw std::runtime_error(
                enginePlaylistsUnreadMessage(engineRead.enginePlaylistsUnread,
                                             QStringLiteral("Seabass did not compare them with rekordbox's: every song "
                                                            "would look as if you had taken it out in Engine"))
                    .toStdString());
        }
        std::vector<domain::Track> engineTracks = std::move(engineRead.tracks);

        // #361: the record this save makes holds rekordbox as planned,
        // each "<name> tracks" child read back as its folder's tracks.
        application::foldEngineUpdateTracksChildren(rekordboxTracks, facts);
        application::settleEngineUpdateTrackKeys(rekordboxTracks, engineTracks, facts);
        application::settleEngineUpdateTwinRows(rekordboxTracks, engineTracks, facts);
        result.pathKeyOf = application::trackKeyFunction(facts.trackKeys);
        result.rekordbox = rekordboxTracks;
        result.rekordboxPlaylists = facts.rekordboxPlaylists;
        result.baseline = facts.baseline;
        result.currentSequence = facts.currentSequence;
        result.stickRoot = facts.stickRoot;
        const auto keyOf = [&result](const domain::Track &track) {
            return result.pathKeyOf(baselineStickRelativePath(result.stickRoot, track.filePath));
        };
        for (const auto &track : result.rekordbox) {
            if (const std::string key = keyOf(track); !key.empty()) {
                result.engineFileByKey.emplace(key, track.filePath);
            }
        }
        {
            // The planner's own pairing, so the file a membership is
            // written to is the row the planner compared (#337).
            std::set<std::string> notCompared;
            std::set<const domain::Track *> paired;
            for (const auto &[r, e] : application::engineUpdatePairs(result.rekordbox, engineTracks, facts)) {
                paired.insert(e);
                if (const std::string key = keyOf(*r); !key.empty()) {
                    for (const auto &membership : e->playlists) {
                        result.engineMembers[membership.name].insert(key);
                    }
                }
                if (const std::string key = keyOf(*r); !key.empty() && !e->filePath.empty()) {
                    result.engineFileByKey[key] = e->filePath;
                    if (const domain::Track *unread = domain::unreadAmong({r, e})) {
                        result.unreadCues.push_back(*unread);
                        notCompared.insert(r->sourceId);
                    }
                }
            }
            // A row of Engine's that pairs with none, such as the second one
            // of a file, has its playlists' entries under its own key, as the
            // planner has it: Engine had those too (#579).
            for (const auto &row : engineTracks) {
                if (paired.count(&row) || !row.streamingSource.empty()) {
                    continue;
                }
                if (const std::string key = keyOf(row); !key.empty()) {
                    for (const auto &membership : row.playlists) {
                        result.engineMembers[membership.name].insert(key);
                    }
                }
            }
            // For nextBaseline: Engine's side unread is not "applied" either.
            for (auto &track : result.rekordbox) {
                track.cuesDamaged = track.cuesDamaged || notCompared.count(track.sourceId) > 0;
            }
        }

        domain::EngineUpdateInput input =
            application::buildEngineUpdateInput(std::move(rekordboxTracks), std::move(engineTracks), std::move(facts));
        // The save's own path functions (rekordbox_baseline_ledger.hpp),
        // so the keys of this proposal are the keys the record is made
        // with. buildEngineUpdateInput's are the same rule spelled in the
        // application layer; these are the ones the save uses.
        input.stickRelativeOf = [root = result.stickRoot](const std::string &filePath) {
            return baselineStickRelativePath(root, filePath);
        };
        input.pathKeyOf = result.pathKeyOf;
        result.tags = input.tags;
        input.rekordboxTracksLeftOut = rekordboxRead.damage.tracksLeftOut;
        input.rekordboxTracksUncounted = rekordboxRead.damage.tracksUncounted;
        result.rekordboxTracksLeftOut = rekordboxRead.damage.tracksLeftOut;
        result.rekordboxTracksUncounted = rekordboxRead.damage.tracksUncounted;
        result.proposal = domain::EngineUpdatePlanner::plan(input);
        result.keptOut = domain::keptOutCount(result.proposal.keptOut);
        if (showKeptOut && result.keptOut > 0 && result.baseline) {
            for (const auto &key : result.proposal.keptOut) {
                if (const auto was = result.baseline->declined.find(key); was != result.baseline->declined.end()) {
                    result.shownKeptOut.insert(*was);
                }
            }
            result.baseline = domain::offeringAgain(std::move(*result.baseline), result.proposal.keptOut);
            input.baseline = result.baseline;
            result.proposal = domain::EngineUpdatePlanner::plan(input);
        }
        raiseAnalysisConflicts(result.proposal, rekordboxPath, enginePath, analysisStaging, result.baseline,
                               result.rememberedAnalysisAnswers, result.uncomparedAnalysis, result.unkeepableAnalysis,
                               result.replacedAnalysis,
                               cancel);
        readOneLibraryRatings(result, pioneer);
    } catch (const application::OperationCancelled &) {
        result.cancelled = true;
    } catch (const std::exception &e) {
        result.errorMessage = userFacingReadError(QString::fromUtf8(e.what()));
    }
    return result;
}

// The rows one change is made of, and how to make it once the save's
// Engine change count is known.
struct Planned
{
    std::vector<std::size_t> rows;
    bool engine = true;
    std::function<std::unique_ptr<PendingChange>(int engineChanges)> make;
};

// An item's key and its cue items' keys.
std::vector<std::string> withCueItems(const domain::EngineUpdateItemHeader &header)
{
    std::vector<std::string> keys{header.key};
    for (const auto &item : header.cueItems) {
        keys.push_back(item.key);
    }
    return keys;
}

// The items an answer's row settles beyond its own key: its conflict's
// heldWhileOpen, for the rows that carry the conflict's key. `conflictRows`:
// each conflict row by its uid (conflictRowsByUid), so thousands of answer
// rows do not scan the page once each.
std::vector<std::string> heldWithAnswer(const std::map<int, const Row *> &conflictRows, const Row &row)
{
    if (row.fromConflictUid < 0) {
        return {};
    }
    std::vector<std::string> held;
    const auto conflictRow = conflictRows.find(row.fromConflictUid);
    if (conflictRow == conflictRows.end()) {
        return held;
    }
    for (const auto *conflict : RekordboxExportSyncListModel::conflictsOf(*conflictRow->second)) {
        if (conflict->header.key == row.header.key) {
            held.insert(held.end(), conflict->heldWhileOpen.begin(), conflict->heldWhileOpen.end());
        }
    }
    return held;
}

std::map<int, const Row *> conflictRowsByUid(const std::vector<Row> &rows)
{
    std::map<int, const Row *> byUid;
    for (const Row &row : rows) {
        if (row.section == Section::Conflicts) {
            byUid.emplace(row.uid, &row);
        }
    }
    return byUid;
}

// What a stage records beside its changes (domain::nextBaseline): every
// item the page offered, the items it applies (the ticked rows', and the
// conflicts decided without a write), and the items declined: left out
// until rekordbox changes them ("Leave Out"), or a question answered so. A
// row merely left unticked is offered again (#570). anyTicked: some ticked
// row makes a change of its own.
// stageSelected() records this; canStage() asks whether it holds anything.
struct RecordPlan
{
    std::set<std::string> offered;
    std::set<std::string> applied;
    std::map<std::string, std::string> declined;
    bool anyTicked = false;
    // A conflict on a stick with a record answered with a side that writes
    // nothing: decided all the same, and only the record says so.
    bool answeredWithoutAWrite = false;
    // A row was left out, or one left out before is offered again.
    bool keptOutChanged = false;
    // Set where the page lists new tracks it could not tell from deleted
    // ones, and each is ticked or left out: those left out, which the save
    // notes as such (RecordRekordboxBaselineChange::settlesLostDeletions).
    // With one undecided the note stays lost, and the page asks again.
    std::optional<std::vector<domain::DeletedTrack>> leftOut;

    // Whether a stick that has a record has anything to save.
    bool worthSaving() const { return anyTicked || keptOutChanged || answeredWithoutAWrite; }
};

RecordPlan recordPlanOf(const std::vector<Row> &rows, const RekordboxExportSyncAnalysis &analysis)
{
    RecordPlan record;
    std::set<std::string> &offered = record.offered;
    std::set<std::string> &applied = record.applied;
    std::map<std::string, std::string> &declined = record.declined;
    for (const Row &row : rows) {
        for (const auto &key : withCueItems(row.header)) {
            offered.insert(key);
        }
    }
    for (const auto &key : analysis.proposal.declinedSuppressed) {
        offered.insert(key);
    }
    applied.insert(analysis.proposal.namedBack.begin(), analysis.proposal.namedBack.end());
    // Shown again, and left out still until the person says otherwise.
    for (const auto &[key, state] : analysis.shownKeptOut) {
        offered.insert(key);
        declined[key] = state;
    }
    if (analysis.proposal.deletionNotes == domain::DeletionNotes::Unreadable) {
        bool undecided = false;
        for (const Row &row : rows) {
            const auto *add = row.edit ? std::get_if<domain::TrackToAdd>(&*row.edit) : nullptr;
            if (!add || row.header.reason != domain::EngineUpdateReason::DeletionsUnread) {
                continue;
            }
            if (!record.leftOut) {
                record.leftOut.emplace();
            }
            undecided = undecided || (!row.included && !row.keptOut);
            if (row.keptOut) {
                const domain::Track &track = add->rekordbox;
                record.leftOut->push_back({{}, track.artist, track.title, track.durationSeconds, add->stickRelativePath});
            }
        }
        if (undecided) {
            record.leftOut.reset();
        }
    }
    std::set<int> answeredByARow;
    for (const Row &row : rows) {
        if (RekordboxExportSyncListModel::writable(row.section) && row.included && row.fromConflictUid >= 0) {
            answeredByARow.insert(row.fromConflictUid);
        }
    }
    for (const Row &row : rows) {
        if (row.section == Section::Conflicts) {
            // An answer whose side writes nothing is decided all the same:
            // the item advances, and Engine keeps what it has.
            // Each conflict the row answers: its own, or a group's.
            for (const auto *conflict : RekordboxExportSyncListModel::conflictsOf(row)) {
                const bool emptyAnswer = !row.resolvedSide.isEmpty()
                    && (row.resolvedSide == QLatin1String("rekordbox") ? conflict->rekordboxChoice.empty()
                                                                       : conflict->engineChoice.empty());
                // #136: a grid or a waveform answered with Engine's side is
                // recorded with both sides' state, and asked again only
                // once either changes (raiseAnalysisConflicts). Left open,
                // it is asked again, with or without a record.
                if (conflict->header.reason == domain::EngineUpdateReason::AnalysisDiffers) {
                    if (emptyAnswer && !answeredByARow.count(row.uid)) {
                        declined[conflict->header.key] = conflict->header.rekordboxState;
                        record.answeredWithoutAWrite = true;
                    }
                    continue;
                }
                // #368: a genre's question answered with Engine's side is
                // remembered as declined with its state: the record keeps
                // no genre for it, so advancing the item would not stop it
                // coming back. Left open, it is asked again, as above.
                // The one question about the genres nothing recorded,
                // track by track (each its own key and both its genres), so
                // a genre changed later brings back that track alone.
                // A My Tag's (#369) likewise.
                if (domain::isGenreItemKey(conflict->header.key) || domain::isTagItemKey(conflict->header.key)) {
                    if (emptyAnswer && !answeredByARow.count(row.uid)) {
                        if (conflict->header.key == domain::UnrecordedGenresItemKey) {
                            for (const auto &edit : conflict->rekordboxChoice) {
                                const auto &m = std::get<MetadataEdit>(edit);
                                declined[m.header.key] = m.header.rekordboxState;
                            }
                        } else {
                            declined[conflict->header.key] = conflict->header.rekordboxState;
                        }
                        record.answeredWithoutAWrite = true;
                    }
                    continue;
                }
                // Left open (unanswered, or its answer unticked), it is
                // asked again, with or without a record: one row ticked
                // and saved does not decide the others (#570). The record
                // marks what it could not tell apart from a change of
                // Engine's own (settleLeftOpen).
                // Held only while the conflict is open: answered, they go
                // with the answer (EngineUpdateConflict::heldWhileOpen).
                if (!emptyAnswer && !answeredByARow.count(row.uid)) {
                    offered.insert(conflict->heldWhileOpen.begin(), conflict->heldWhileOpen.end());
                }
                if (emptyAnswer && !answeredByARow.count(row.uid)) {
                    if (conflict->keepDeclines && row.resolvedSide != QLatin1String("rekordbox")) {
                        declined[conflict->header.key] = conflict->header.rekordboxState;
                    } else {
                        for (const auto &key : withCueItems(conflict->header)) {
                            applied.insert(key);
                        }
                    }
                    // Not for rekordbox playlists sharing one path: the
                    // planner raises that conflict from the libraries as
                    // they are, whatever the record says, so a save of the
                    // answer alone would change nothing.
                    record.answeredWithoutAWrite = record.answeredWithoutAWrite
                        || conflict->header.reason != domain::EngineUpdateReason::RekordboxPathShared;
                }
            }
            continue;  // unanswered: comes back, never declined
        }
        // Ticked, it is applied below, through the change it rides in.
        // Unticked, for whatever reason, it is offered again.
        if (row.keptOutBefore && !row.keptOut) {
            record.keptOutChanged = true;
            for (const auto &key : withCueItems(row.header)) {
                declined.erase(key);
            }
        }
        if (!row.keptOut) {
            continue;
        }
        record.keptOutChanged = record.keptOutChanged || !row.keptOutBefore;
        declined[row.header.key] = row.header.rekordboxState;
        for (const auto &item : row.header.cueItems) {
            declined[item.key] = item.rekordboxState;
        }
    }
    // What the ticked rows apply: each rides in one change of the save.
    for (const Row &row : rows) {
        if (!RekordboxExportSyncListModel::writable(row.section) || !row.included || !row.edit) {
            continue;
        }
        record.anyTicked = true;
        for (const auto &key : withCueItems(row.header)) {
            applied.insert(key);
        }
    }
    for (const auto &key : applied) {
        declined.erase(key);
    }
    return record;
}

// Whether something of the library stays as it was after this save, neither
// applied nor declined: a record that could not say who changed what still
// cannot (RekordboxBaseline::authorUnknown). Not cues and analysis, whose
// writes a record has always had, and not the one question about the
// genres nothing recorded (#368) or a My Tag (#369), which has a record of
// its own: left open it is asked again, and says nothing about who changed
// what else.
bool leavesOpen(const std::vector<Row> &rows, const RecordPlan &record)
{
    const auto open = [&](const std::string &key) {
        return key.rfind("cue:", 0) != 0 && key.rfind("analysis:", 0) != 0 && key != domain::UnrecordedGenresItemKey
            && !domain::isTagItemKey(key) && !record.applied.count(key) && !record.declined.count(key);
    };
    // That question's answers carry their tracks' own keys.
    std::set<int> genreQuestions;
    for (const Row &row : rows) {
        if (row.section == Section::Conflicts && row.header.key == domain::UnrecordedGenresItemKey) {
            genreQuestions.insert(row.uid);
        }
    }
    return std::any_of(rows.begin(), rows.end(), [&](const Row &row) {
        if (row.section == Section::Conflicts) {
            const auto conflicts = RekordboxExportSyncListModel::conflictsOf(row);
            return std::any_of(conflicts.begin(), conflicts.end(),
                               [&](const auto *conflict) { return open(conflict->header.key); });
        }
        // Nor what is only about a track the DJ deleted: who took it out is
        // known, and it is left alone at every Sync.
        return RekordboxExportSyncListModel::writable(row.section) && !genreQuestions.count(row.fromConflictUid)
            && !row.header.forDeletedTrack
            && open(row.header.key);
    });
}

// The tracks a save writes to or creates on the Engine side, for
// "Copy beat grids/waveforms from rekordbox to Engine when syncing": the
// ticked adds (rows the save creates, found by rekordbox's file, which is
// the one AddEngineTrackChange writes), ratings and comments to Engine,
// and cues to Engine (a conflict's answer included), each track once, in
// that order, with the keys of every row that writes it. Not memberships,
// renames or deletes, which write playlists and not a track's row. Two
// tracks for one Engine row or one file are left alone (and counted), as
// Beat Grids & Waveforms leaves them: which analysis goes where is a guess.
std::vector<SyncAnalysisChange::Track> tracksForAnalysis(const std::vector<Row> &rows,
                                                         const std::vector<std::size_t> &adds,
                                                         const std::vector<std::size_t> &metadataToEngine,
                                                         const std::vector<std::size_t> &cuesToEngine,
                                                         const std::string &stickRoot)
{
    std::vector<SyncAnalysisChange::Track> tracks;
    std::map<std::string, std::size_t> byRekordboxId;
    const auto add = [&](std::size_t rowIndex, const domain::Track &rekordbox, const domain::Track *engine) {
        if (rekordbox.sourceId.empty() || rekordbox.filePath.empty()) {
            return;
        }
        const QString key = QString::fromStdString(rows[rowIndex].header.key);
        if (const auto known = byRekordboxId.find(rekordbox.sourceId); known != byRekordboxId.end()) {
            QStringList &keys = tracks[known->second].unitKeys;
            if (!keys.contains(key)) {
                keys << key;
            }
            return;
        }
        SyncAnalysisChange::Track track;
        track.rekordbox = rekordbox;
        if (engine) {
            track.engineTrackId = engine->sourceId;
            track.engineFilePath = engine->filePath;
        } else {
            track.engineFilePath = rekordbox.filePath;
        }
        track.unitKeys << key;
        byRekordboxId[rekordbox.sourceId] = tracks.size();
        tracks.push_back(std::move(track));
    };
    for (std::size_t i : adds) {
        add(i, std::get<TrackToAdd>(*rows[i].edit).rekordbox, nullptr);
    }
    for (std::size_t i : metadataToEngine) {
        const auto &e = std::get<MetadataEdit>(*rows[i].edit);
        if (e.field == MetadataEdit::Field::Genre) {
            continue;  // #368: a genre brings no track in (raiseAnalysisConflicts)
        }
        add(i, e.rekordbox, &e.engine);
    }
    for (std::size_t i : cuesToEngine) {
        const SyncPlan &plan = std::get<CueEdit>(*rows[i].edit).plan;
        add(i, plan.match.trackA, &plan.match.trackB);
    }
    std::map<std::string, int> perEngineRow;
    std::map<std::string, int> perFile;
    // Each track's ledger key worked out once.
    std::vector<std::string> ledgerKeys;
    ledgerKeys.reserve(tracks.size());
    for (const auto &track : tracks) {
        if (!track.engineTrackId.empty()) {
            ++perEngineRow[track.engineTrackId];
        }
        ledgerKeys.push_back(application::beatGridCopyItemFor(track.rekordbox, {}, stickRoot).ledgerKey);
        if (!ledgerKeys.back().empty()) {
            ++perFile[ledgerKeys.back()];
        }
    }
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        auto &track = tracks[i];
        const std::string &ledgerKey = ledgerKeys[i];
        if ((!track.engineTrackId.empty() && perEngineRow[track.engineTrackId] > 1)
            || (!ledgerKey.empty() && perFile[ledgerKey] > 1)) {
            track.leaveAloneBecause = QStringLiteral("two rekordbox tracks for one Engine row");
        }
    }
    return tracks;
}

// rekordbox analysed the track: its row names an analysis file and holds
// the tempo rekordbox read from its beat grid.
bool rekordboxAnalysed(const domain::Track &track)
{
    return !track.analysisFile.empty() && track.bpm > 0.0;
}

// #178: what a save says of rekordbox's analysis it leaves out because
// copying is switched off in Preferences. `grids` and `waveforms` are the
// parts concerned; the sentences name only those.
QString copyingInWords(bool grids, bool waveforms)
{
    return grids && waveforms ? QStringLiteral("copying beat grids and waveforms")
        : grids               ? QStringLiteral("copying beat grids")
                              : QStringLiteral("copying waveforms");
}

QString partsInWords(bool grids, bool waveforms, const QString &joiner)
{
    return grids && waveforms ? QStringLiteral("beat grid %1 waveform").arg(joiner)
        : grids               ? QStringLiteral("beat grid")
                              : QStringLiteral("waveform");
}

QString tracksThisSyncWrites(int tracks)
{
    return tracks == 1 ? QStringLiteral("One track this sync writes to Engine gets")
                       : QStringLiteral("%1 tracks this sync writes to Engine get").arg(tracks);
}

// On the page, once staged, while the parts are still off.
QString analysisOffPageNote(int tracks, bool grids, bool waveforms)
{
    return tracksThisSyncWrites(tracks)
        + QStringLiteral(" no %1 from rekordbox, because %2 is off in Preferences, under %3.")
              .arg(partsInWords(grids, waveforms, QStringLiteral("or")), copyingInWords(grids, waveforms),
                   QLatin1String(PreferencesCuesAndGridsName));
}

QString tracksWereWritten(int tracks)
{
    return tracks == 1 ? QStringLiteral("One track was") : QStringLiteral("%1 tracks were").arg(tracks);
}

// In the summary, of what landed, by the switches as they were at the save.
QString analysisOffSummaryNote(int tracks, bool grids, bool waveforms)
{
    return tracksWereWritten(tracks)
        + QStringLiteral(" written to Engine without rekordbox's %1, because %2 is off in Preferences, under %3.")
              .arg(partsInWords(grids, waveforms, QStringLiteral("and")), copyingInWords(grids, waveforms),
                   QLatin1String(PreferencesCuesAndGridsName));
}

QString analysisSwitchedOnSummaryNote(int tracks, bool grids, bool waveforms)
{
    return tracksWereWritten(tracks)
        + QStringLiteral(" written to Engine without rekordbox's %1, because %2 was switched on only after this "
                         "save was staged.")
              .arg(partsInWords(grids, waveforms, QStringLiteral("and")), copyingInWords(grids, waveforms));
}

// The record of a save (staged with every save, last), carrying #178's
// summary sentence. The switches are read when the save starts, so a part
// switched on since staging is never said to be off; the tracks are
// counted after the commit from the changes that landed (not skipped, not
// left alone), each track once however many of its changes did, so a
// save that went back says nothing.
class AnalysisOffNoteChange final : public OwnedChange
{
public:
    AnalysisOffNoteChange(std::unique_ptr<PendingChange> record, std::vector<QStringList> changeIdsPerTrack,
                          bool grids, bool waveforms)
        : OwnedChange(rekordboxExportSyncOwner(), std::move(record)),
          m_changeIdsPerTrack(std::move(changeIdsPerTrack)), m_grids(grids), m_waveforms(waveforms)
    {
    }

    // The record's own id and keys, as staged without the sentence.
    QString id() const override { return inner().id(); }
    QStringList unitKeys() const override { return inner().unitKeys(); }

    void beforeSave(SaveContext &ctx) override
    {
        OwnedChange::beforeSave(ctx);
        // With Experimental off now, the switches are not on the page:
        // nothing points at them.
        if (!application::SyncAnalysisPolicy::experimentalEnabled()) {
            return;
        }
        const bool gridsOn = m_grids && application::SyncAnalysisPolicy::copyBeatGrids();
        const bool waveformsOn = m_waveforms && application::SyncAnalysisPolicy::copyWaveforms();
        const bool gridsOff = m_grids && !gridsOn;
        const bool waveformsOff = m_waveforms && !waveformsOn;
        ctx.onAfterCommit([&ctx, tracks = m_changeIdsPerTrack, gridsOff, waveformsOff, gridsOn,
                           waveformsOn](const SaveContext::AfterCommit &after) {
            const auto landedChange = [&](const QString &id) {
                return after.appliedIds.contains(id) && !after.skippedIds.contains(id)
                    && !after.leftAloneIds.contains(id);
            };
            const auto trackLanded = [&](const QStringList &ids) {
                return std::any_of(ids.begin(), ids.end(), landedChange);
            };
            const int landed = static_cast<int>(std::count_if(tracks.begin(), tracks.end(), trackLanded));
            if (landed == 0) {
                return;
            }
            QStringList notes;
            if (gridsOff || waveformsOff) {
                notes << analysisOffSummaryNote(landed, gridsOff, waveformsOff);
            }
            if (gridsOn || waveformsOn) {
                notes << analysisSwitchedOnSummaryNote(landed, gridsOn, waveformsOn);
            }
            for (const QString &note : std::as_const(notes)) {
                ctx.addSummaryNote(note);
                ctx.log().record("beat grids: " + note.toStdString());
            }
        });
    }

private:
    std::vector<QStringList> m_changeIdsPerTrack;
    bool m_grids;
    bool m_waveforms;
};

bool g_stageByHand = false;

QString waitsFromBeforeText()
{
    return QStringLiteral("What was selected here before is still waiting to be saved. Sync Engine writes it. Anything "
                          "you select now replaces it.");
}

}  // namespace

void RekordboxExportSyncController::setStageByHandForTesting(bool byHand)
{
    g_stageByHand = byHand;
    RekordboxExportSyncListModel::setTickedAtOpening(byHand);
}

RekordboxExportSyncController::RekordboxExportSyncController(QObject *parent) : StagedCueEditController(parent)
{
    m_stageSoon.setSingleShot(true);
    m_stageSoon.setInterval(0);
    connect(&m_stageSoon, &QTimer::timeout, this, &RekordboxExportSyncController::stageNow);
    // Every count the page shows comes from the rows, and the rows change
    // from many places: an analysis, a tick, an answer, a row leaving once
    // its change landed. The model says so for all of them.
    connect(&m_model, &RekordboxExportSyncListModel::countsChanged, this, &RekordboxExportSyncController::listChanged);
    // canStage reads the rows and the analysis, and the rows change before
    // the analysis they came from is in place.
    connect(this, &RekordboxExportSyncController::listChanged, this, &RekordboxExportSyncController::canStageChanged);
    connect(this, &RekordboxExportSyncController::analysisChanged, this,
            &RekordboxExportSyncController::canStageChanged);
    connect(this, &RekordboxExportSyncController::stagedChanged, this,
            &RekordboxExportSyncController::analysisOffNoteChanged);
}

RekordboxExportSyncController::~RekordboxExportSyncController() = default;

QString RekordboxExportSyncController::analysisOffNote() const
{
    // Counted against what the session still holds, so a save that landed
    // part of it leaves the rest said; and against the switches as they
    // are now, so a part switched on since staging is never said to be off.
    const LibraryEditSession *s = session();
    const auto stillStaged = [&](const QStringList &ids) {
        return std::any_of(ids.begin(), ids.end(), [&](const QString &id) { return s->hasChange(id); });
    };
    const int pending = s == nullptr ? 0
                                     : static_cast<int>(std::count_if(m_analysisLeftOut.begin(),
                                                                      m_analysisLeftOut.end(), stillStaged));
    if (pending == 0 || !application::SyncAnalysisPolicy::experimentalEnabled()) {
        return {};
    }
    const bool gridsOff = m_analysisLeftOutGrids && !application::SyncAnalysisPolicy::copyBeatGrids();
    const bool waveformsOff = m_analysisLeftOutWaveforms && !application::SyncAnalysisPolicy::copyWaveforms();
    return gridsOff || waveformsOff ? analysisOffPageNote(pending, gridsOff, waveformsOff) : QString();
}

bool RekordboxExportSyncController::hasBaseline() const
{
    return m_analysis && m_analysis->proposal.hasBaseline;
}

qint64 RekordboxExportSyncController::baselineSequence() const
{
    return m_analysis ? static_cast<qint64>(m_analysis->proposal.baselineSequence) : 0;
}

qint64 RekordboxExportSyncController::currentSequence() const
{
    return m_analysis ? static_cast<qint64>(m_analysis->proposal.currentSequence) : 0;
}

QString RekordboxExportSyncController::tracksLeftOutNote() const
{
    if (!m_analysis || !m_analysis->rekordboxTracksMissing()) {
        return {};
    }
    const std::size_t leftOut = m_analysis->rekordboxTracksLeftOut;
    const QString remedy = QStringLiteral(" Export your library from rekordbox again.");
    if (m_analysis->rekordboxTracksUncounted) {
        return QStringLiteral("Some tracks could not be read from export.pdb, because part of its track list is "
                              "damaged, so this Sync leaves them out, and removes no track from Engine DJ until they "
                              "read.")
            + remedy;
    }
    if (leftOut == 1) {
        return QStringLiteral("1 track could not be read from export.pdb, because its entry is damaged, so this "
                              "Sync leaves it out, and removes no track from Engine DJ until it reads.")
            + remedy;
    }
    return QStringLiteral("%1 tracks could not be read from export.pdb, because their entries are damaged, so this "
                          "Sync leaves them out, and removes no track from Engine DJ until they read.")
               .arg(leftOut)
        + remedy;
}

QString RekordboxExportSyncController::introText() const
{
    if (!m_analysis) {
        return {};
    }
    QString text = QString::fromStdString(application::engineUpdateIntroText(m_analysis->proposal));
    // #136: a track whose beat grid and waveform could not be compared is
    // said here, and the save leaves its analysis alone.
    if (!m_analysis->unreadCues.empty()) {
        text += QLatin1Char(' ') + unreadCuesText(m_analysis->unreadCues);
    }
    const auto &uncompared = m_analysis->uncomparedAnalysis;
    if (!uncompared.empty()) {
        QStringList titles;
        for (const auto &[id, title] : uncompared) {
            titles << QStringLiteral("\"%1\"").arg(QString::fromStdString(title));
        }
        text += (text.isEmpty() ? QString() : QStringLiteral(" "))
            + (uncompared.size() == 1
                   ? QStringLiteral("The beat grid and waveform of %1 could not be compared with rekordbox's, so "
                                    "this sync leaves them as they are.")
                   : QStringLiteral("The beat grids and waveforms of %1 could not be compared with rekordbox's, so "
                                    "this sync leaves them as they are."))
                  .arg(titles.join(QStringLiteral(", ")));
    }
    // A difference whose rekordbox answer could not be carried out: not
    // asked, said here, and left alone.
    const auto &unkeepable = m_analysis->unkeepableAnalysis;
    if (!unkeepable.empty()) {
        // One sentence for each reason, in what was kept before.
        std::map<application::EngineAnalysisFacts::Kept, QStringList> byReason;
        for (const auto &[id, track] : unkeepable) {
            byReason[track.second] << QStringLiteral("\"%1\"").arg(QString::fromStdString(track.first));
        }
        for (const auto &[kept, titles] : byReason) {
            QString why;
            QString next;
            switch (kept) {
            case application::EngineAnalysisFacts::Kept::Damaged:
                why = QStringLiteral(" (what was kept of it before cannot be read)");
                next = QStringLiteral(" Let the Player Analyse Again in Beat Grids & Waveforms clears what was kept.");
                break;
            case application::EngineAnalysisFacts::Kept::Unread:
                why = QStringLiteral(" (what was kept of it before could not be read)");
                next = QStringLiteral(" Check the stick, then sync again.");
                break;
            case application::EngineAnalysisFacts::Kept::Foreign:
                why = QStringLiteral(" (what was kept of it before is in a form this Seabass does not read)");
                next = QStringLiteral(" A newer Seabass may be able to read it.");
                break;
            default:
                break;
            }
            text += (text.isEmpty() ? QString() : QStringLiteral(" "))
                + QStringLiteral("Engine's own analysis of %1 differs from rekordbox's, but cannot be kept on the "
                                 "stick first%2, so this sync leaves it as it is.%3")
                      .arg(titles.join(QStringLiteral(", ")), why, next);
        }
    }
    // #236: Seabass's analysis replaced by a rekordbox Export since.
    if (const ReplacedAnalysis &replaced = m_analysis->replacedAnalysis; replaced.count > 0) {
        text += (text.isEmpty() ? QString() : QStringLiteral(" "))
            + (replaced.count == 1 ? QStringLiteral("1 track Seabass analysed has had its analysis replaced by a "
                                                    "rekordbox Export since.")
                                   : QStringLiteral("%1 tracks Seabass analysed have had their analysis replaced by "
                                                    "a rekordbox Export since.")
                                         .arg(replaced.count))
            + QStringLiteral(" Where rekordbox's beat grid would leave Engine's cue points off the beat, the rows and "
                             "conflicts below ask what to do.");
    }
    return text;
}

bool RekordboxExportSyncController::proposalEmpty() const
{
    return m_analysis && m_analysis->proposal.empty();
}

// The same test stageNow() finds nothing to stage with. Without a record,
// libraries that match are worth one; otherwise the first comes with the
// first choice.
bool RekordboxExportSyncController::canStage() const
{
    if (!m_analysis) {
        return false;
    }
    return (!m_analysis->proposal.hasBaseline && m_analysis->proposal.empty())
        || recordPlanOf(m_model.rows(), *m_analysis).worthSaving();
}

// Nothing to write or decide, and the stick has no record yet. One that is
// only older than export.pdb moves on with the next save on the stick,
// whichever it is (recordOriginLedger, #451).
bool RekordboxExportSyncController::canRememberExport() const
{
    if (!m_analysis || !m_analysis->proposal.empty()) {
        return false;
    }
    // A first record from a list with track entries left out (#508) would
    // lack them, with no earlier record to keep them from: a track the DJ
    // then deletes in Engine would read as new. A Sync of the whole list
    // makes it.
    return !m_analysis->proposal.hasBaseline && !m_analysis->rekordboxTracksMissing();
}

void RekordboxExportSyncController::rememberExport()
{
    if (busy() || !canRememberExport()) {
        return;  // only for matching libraries, and a stick without a record
    }
    attachSession();
    LibraryEditSession *s = session();
    if (!s) {
        setErrorMessage("This stick's library could not be identified; nothing was changed.");
        return;
    }
    if (s->writing()) {
        setErrorMessage(s->writeRefusalText());
        return;
    }
    // The save writes everything staged; the record is saved alone.
    if (s->dirty()) {
        setErrorMessage("Save or discard the staged changes first; nothing was changed.");
        return;
    }
    setErrorMessage({});
    setStatusMessage({});

    const RekordboxExportSyncAnalysis &analysis = *m_analysis;
    const RecordPlan record = recordPlanOf(m_model.rows(), analysis);
    const auto stickRelativeOf = [root = analysis.stickRoot](const std::string &filePath) {
        return baselineStickRelativePath(root, filePath);
    };
    domain::RekordboxBaseline next =
        domain::nextBaseline(nullptr, analysis.rekordbox, analysis.rekordboxPlaylists, analysis.currentSequence,
                             record.offered, record.applied, record.declined, stickRelativeOf,
                             analysis.pathKeyOf);
    domain::settleItemOrigins(next, nullptr, record.applied, record.offered, &analysis.engineMembers);  // #559
    // Said as what the user knows of the export, not as "1 record".
    const auto tracks = static_cast<int>(next.tracks.size());
    const auto playlists = static_cast<int>(
        std::count_if(next.playlists.begin(), next.playlists.end(), [](const auto &p) { return !p.folder; }));
    const QString text = QStringLiteral("Remembered this export: %1 %2 and %3 %4.")
                             .arg(tracks)
                             .arg(tracks == 1 ? QStringLiteral("track") : QStringLiteral("tracks"))
                             .arg(playlists)
                             .arg(playlists == 1 ? QStringLiteral("playlist") : QStringLiteral("playlists"));

    std::vector<std::unique_ptr<PendingChange>> changes;
    auto remember = std::make_unique<RecordRekordboxBaselineChange>(analysis.stickRoot, std::move(next),
                                                                    RecordRekordboxBaselineChange::AppliedBy{});
    remember->keyTracksBy(analysis.pathKeyOf);
    changes.push_back(std::move(remember));
    if (!s->stageAll(std::move(changes))) {
        return;  // the session said why (a lock, a read-only backup, another page)
    }
    m_stagedIds = {RecordRekordboxBaselineChange::idString()};
    m_rememberedText = text;
    // Saved at once, as Undo Last Save is: there is nothing to choose, so
    // nothing is left staged for a Save button to offer.
    s->save();
}

bool RekordboxExportSyncController::onlyCues() const
{
    return m_analysis && m_analysis->proposal.onlyCues();
}

bool RekordboxExportSyncController::cuesDiffer() const
{
    if (!m_analysis || application::engineUpdateWaitsForLibrary(m_analysis->proposal)) {
        return false;
    }
    const auto &p = m_analysis->proposal;
    const auto ofCue = [](const auto &item) { return item.header.key.rfind("cue:", 0) == 0; };
    return !p.cuesToEngine.empty() || !p.cueMovesToEngine.empty() || !p.cuesToRekordbox.empty()
        || std::any_of(p.conflicts.begin(), p.conflicts.end(), ofCue)
        || std::any_of(p.engineOwnKept.begin(), p.engineOwnKept.end(), ofCue);
}

QString RekordboxExportSyncController::analysisKey() const
{
    return m_rekordboxPath + QLatin1Char('\n') + m_enginePath;
}

void RekordboxExportSyncController::analyze(const QString &stickLabel, const QString &rekordboxPath,
                                            const QString &enginePath)
{
    if (rekordboxPath + QLatin1Char('\n') + enginePath == analysisKey() && scanServes(analysisKey())) {
        return;  // the analysis this asks for is the one running
    }
    m_stickLabel = stickLabel;
    m_rekordboxPath = rekordboxPath;
    m_enginePath = enginePath;
    m_showKeptOut = false;
    m_choices.reset();
    startAnalysis(false);
}

int RekordboxExportSyncController::keptOutCount() const
{
    return m_analysis ? m_analysis->keptOut : 0;
}

bool RekordboxExportSyncController::keptOutShown() const
{
    return m_analysis && !m_analysis->shownKeptOut.empty();
}

void RekordboxExportSyncController::showKeptOut()
{
    if (busy() || keptOutCount() == 0 || keptOutShown()) {
        return;
    }
    m_choices = m_model.choices();
    m_showKeptOut = true;
    startAnalysis(true);
}

void RekordboxExportSyncController::setKeptOut(int row, bool keptOut)
{
    if (mayChoose()) {
        m_model.setKeptOut(row, keptOut);
        stageSoon();
    }
}

void RekordboxExportSyncController::startAnalysis(bool restart)
{
    attachSession();
    setErrorMessage({});
    setScanProgress(0, 0);
    auto reporter = makeReporter();
    const QString rekordboxPath = m_rekordboxPath;
    const QString enginePath = m_enginePath;
    // Preferences read here, on the GUI thread, as a stage reads them.
    const SyncAnalysisStaging analysisStaging = SyncAnalysisStaging::fromPreferences(rekordboxPath);
    startScan<RekordboxExportSyncAnalysis>(
        analysisKey(), stickRootOf(enginePath.isEmpty() ? rekordboxPath : enginePath), restart,
        [rekordboxPath, enginePath, analysisStaging, show = m_showKeptOut, reporter](application::CancellationToken cancel) {
            return runAnalysis(rekordboxPath, enginePath, analysisStaging, show, reporter, std::move(cancel));
        },
        [this](RekordboxExportSyncAnalysis &&result) { onAnalyzeFinished(std::move(result)); });
}

void RekordboxExportSyncController::onAnalyzeFinished(RekordboxExportSyncAnalysis &&result)
{
    const auto chosen = std::exchange(m_choices, std::nullopt);
    if (result.cancelled) {
        m_showKeptOut = keptOutShown();
        emit scanCancelled();
        return;
    }
    if (!result.errorMessage.isEmpty()) {
        // Refuse, never fall back: nothing of an earlier analysis stays
        // listed to be staged against a stick it no longer describes.
        // What is staged stays staged, and is ticked again in the next list.
        m_choices = chosen;
        m_analysis.reset();
        m_model.clear();
        setErrorMessage(result.errorMessage);
        emit analysisChanged();
        return;
    }
    auto analysis = std::make_shared<RekordboxExportSyncAnalysis>(std::move(result));
    m_model.setProposal(analysis->proposal, analysis->stickRoot);
    std::set<std::string> shown;
    for (const auto &[key, state] : analysis->shownKeptOut) {
        shown.insert(key);
    }
    m_model.showKeptOut(shown);
    m_analysis = std::move(analysis);
    if (chosen) {
        m_model.choose(*chosen);
    }
    // Rows staged before this analysis keep their mark while they are
    // still listed; the changes themselves live in the session.
    for (const auto &[key, info] : m_stagedByKey) {
        const int index = indexOfStagedKey(key);
        if (index >= 0) {
            m_model.setStaged(index, true, info.description);
        }
    }
    emit analysisChanged();
    LibraryEditSession *s = session();
    if (g_stageByHand || !s || s->writing()) {
        return;
    }
    const auto &pending = s->pendingChanges();
    const bool waitsFromBefore = std::any_of(pending.begin(), pending.end(), [this](const auto &change) {
        return change->owner() == rekordboxExportSyncOwner() && !m_stagedIds.contains(change->id());
    });
    // Read again with nothing chosen (Show Them) replaces nothing.
    if (chosen && (!waitsFromBefore || canStage())) {
        // Staged from the list before this one. Not after a save cut off
        // half way: Carry On puts that back first, and saves what was staged
        // for the stick as it was.
        if (!s->saveFinishesInterruptedFirst()) {
            stageSoon();
        }
        return;
    }
    if (waitsFromBefore) {
        setStatusMessage(waitsFromBeforeText());
    }
}

void RekordboxExportSyncController::reanalyzeAfterUndo()
{
    if (!m_rekordboxPath.isEmpty() && !m_enginePath.isEmpty()) {
        m_showKeptOut = false;
        startAnalysis(true);
    }
}

void RekordboxExportSyncController::onStagedCleared()
{
    m_stagedIds.clear();
    m_analysisLeftOut.clear();
    m_choices.reset();
    if (statusMessage() == waitsFromBeforeText()) {
        setStatusMessage({});
    }
    if (!g_stageByHand) {
        // Discarded: a tick with nothing staged for it would say otherwise.
        m_stageSoon.stop();
        m_model.selectNone();
    }
    emit analysisOffNoteChanged();
}

void RekordboxExportSyncController::attachSession()
{
    attachSessionForPath(m_rekordboxPath.isEmpty() ? m_enginePath : m_rekordboxPath);
    LibraryEditSession *s = session();
    if (!s) {
        return;
    }
    s->setLibraryPaths(m_rekordboxPath, m_enginePath);
    if (!m_stickLabel.isEmpty()) {
        s->setStickLabel(m_stickLabel);
    }
    // The base disconnects everything from a session it leaves, this
    // included, so it is made again for a new one and once only.
    if (s != m_connectedSession) {
        m_connectedSession = s;
        connect(s, &LibraryEditSession::saveFinished, this, &RekordboxExportSyncController::onSessionSaveFinished);
        connect(s, &LibraryEditSession::aboutToSave, this, &RekordboxExportSyncController::onAboutToSave);
        // analysisOffNote counts what the session holds, which another page
        // (a cue unstaged from the track panel) can change too.
        connect(s, &LibraryEditSession::pendingChanged, this,
                &RekordboxExportSyncController::analysisOffNoteChanged);
    }
}

// A save of this stick ended (this page's, or the undo of one): what is
// staged of ours is whatever the session still holds, and the page is
// analysed again, so it shows what is left.
void RekordboxExportSyncController::onSessionSaveFinished(const QVariantMap &summary)
{
    LibraryEditSession *s = session();
    // Said again by the next list if it still waits.
    if (statusMessage() == waitsFromBeforeText()) {
        setStatusMessage({});
    }
    // A save of the record and nothing else counts no unit, so the
    // session's summary has nothing to say about it ("0 records
    // recorded"): the page says it in the words given here.
    const QString record = RecordRekordboxBaselineChange::idString();
    const bool recordLanded = m_stagedIds.contains(record) && !(s && s->hasChange(record));
    const QString remembered = std::exchange(m_rememberedText, QString());
    const bool whole = summary.value(QStringLiteral("error")).toString().isEmpty()
        && summary.value(QStringLiteral("warning")).toString().isEmpty()
        && !summary.value(QStringLiteral("cancelled")).toBool();
    if (recordLanded && whole && summary.value(QStringLiteral("total")).toInt() == 0) {
        emit recordSaved(remembered.isEmpty() ? QStringLiteral("Recorded your choices for the next sync.") : remembered);
    }
    // "Remember this export" stages the record only to save it at once. A
    // save that ended without it (refused, failed and rolled back,
    // cancelled) takes it back out, so nothing is left staged for a Save
    // to offer and the button can be pressed again; the page says why.
    QString notRemembered;
    if (!remembered.isEmpty() && s && s->hasChange(record)) {
        unstageAll();
        const QString error = summary.value(QStringLiteral("error")).toString();
        notRemembered = error.isEmpty() ? QStringLiteral("the save was cancelled.")
            : error + (error.endsWith(QLatin1Char('.')) ? QString() : QStringLiteral("."));
        notRemembered.prepend(QStringLiteral("This export was not remembered: "));
    }
    QStringList still;
    for (const QString &id : std::as_const(m_stagedIds)) {
        if (s && s->hasChange(id)) {
            still << id;
        }
    }
    m_stagedIds = still;
    bool dropped = false;
    // Of the tracks left without rekordbox's analysis, those still staged
    // (none once the record landed): the page counts them anew.
    emit analysisOffNoteChanged();
    // The base drops one row per landed change; a membership change is
    // many rows, so the rest of them go here.
    for (auto it = m_stagedByKey.begin(); it != m_stagedByKey.end();) {
        if (!s || !s->hasChange(it->second.changeId)) {
            it = m_stagedByKey.erase(it);
            dropped = true;
        } else {
            ++it;
        }
    }
    if (dropped) {
        clearStagedStatusIfNothingStaged();
        emit stagedChanged();
    }
    if (m_stagedIds.isEmpty()) {
        m_analysisLeftOut.clear();
    }
    if (!g_stageByHand && m_analysis) {
        m_choices.reset();
        if (!m_stagedIds.isEmpty()) {
            m_choices = stillStaged();
        }
    }
    m_showKeptOut = false;
    // Not when an undo already asked for it (reanalyzeAfterUndo).
    if (!m_rekordboxPath.isEmpty() && !m_enginePath.isEmpty() && !scanServes(analysisKey())) {
        startAnalysis(true);
    }
    // After the analysis has started, which clears the page's error.
    if (!notRemembered.isEmpty()) {
        setErrorMessage(notRemembered);
    }
}

RekordboxExportSyncListModel::Choices RekordboxExportSyncController::stillStaged() const
{
    RekordboxExportSyncListModel::Choices left;
    const LibraryEditSession *s = session();
    const bool recordWaits = s && s->hasChange(RecordRekordboxBaselineChange::idString());
    std::set<int> answeredByARow;
    std::set<int> waiting;
    for (const Row &row : m_model.rows()) {
        if (!RekordboxExportSyncListModel::writable(row.section) || !row.included) {
            continue;
        }
        const bool staged = m_stagedByKey.count(row.planKey) != 0;
        if (row.fromConflictUid >= 0) {
            answeredByARow.insert(row.fromConflictUid);
            if (staged) {
                waiting.insert(row.fromConflictUid);
            }
        } else if (staged && !row.brought && !left.ticks.count(row.header.key)) {
            // What was only brought along comes with what needs it.
            left.ticks.emplace(row.header.key, m_model.choiceOf(row.header.key, true));
        }
    }
    for (const Row &row : m_model.rows()) {
        // An answer that writes nothing is in the record alone.
        if (row.section == Section::Conflicts && !row.resolvedSide.isEmpty()
            && (waiting.count(row.uid) || (recordWaits && !answeredByARow.count(row.uid)))) {
            for (const auto *conflict : RekordboxExportSyncListModel::conflictsOf(row)) {
                left.answers.emplace(conflict->header.key,
                                     RekordboxExportSyncListModel::choiceOf(
                                         *conflict, row.resolvedSide == QLatin1String("rekordbox")));
            }
        }
    }
    const RekordboxExportSyncListModel::Choices all = m_model.choices();
    for (const auto &[key, tick] : all.ticks) {
        if (!tick.yes) {
            left.ticks.emplace(key, tick);
        }
    }
    if (recordWaits) {
        left.keptOut = all.keptOut;
    }
    left.waiting = all.waiting;
    left.brought = all.brought;
    left.outOfAnswers = all.outOfAnswers;
    return left;
}

bool RekordboxExportSyncController::mayChoose()
{
    if (g_stageByHand) {
        return true;
    }
    if (busy()) {
        setErrorMessage("Not changed: the stick is being read. Try again when the list is there.");
        return false;
    }
    if (!m_analysis) {
        return false;
    }
    attachSession();
    LibraryEditSession *s = session();
    if (!s) {
        setErrorMessage("Not changed: this stick's library could not be identified, so nothing can be saved to it. "
                        "Take the stick out, put it back and open this page again.");
        return false;
    }
    if (s->writing()) {
        // What runs, and what to do meanwhile: a save in the background
        // (#371) has no dialog on screen that says it.
        setErrorMessage(s->writeRefusalText());
        return false;
    }
    if (s->saveFinishesInterruptedFirst()) {
        setErrorMessage("Not changed: the last save to this stick did not finish. Press Carry On or Undo Last Save "
                        "first, then choose again.");
        return false;
    }
    if (!s->prepareToStage(rekordboxExportSyncOwner())) {
        return false;  // the session said why (a lock, a read-only backup, another page)
    }
    setErrorMessage({});
    setStatusMessage({});
    return true;
}

void RekordboxExportSyncController::stageSoon()
{
    if (!g_stageByHand) {
        m_stageSoon.start();
    }
}

// What is on the page is what is saved: a choice made just now, and what
// Preferences copies now (#178).
void RekordboxExportSyncController::onAboutToSave()
{
    const LibraryEditSession *s = session();
    if (g_stageByHand || !s || s->saveFinishesInterruptedFirst()) {
        return;
    }
    const bool copiesMore = !m_analysisLeftOut.empty()
        && ((m_analysisLeftOutGrids && application::SyncAnalysisPolicy::copyBeatGrids())
            || (m_analysisLeftOutWaveforms && application::SyncAnalysisPolicy::copyWaveforms()));
    if (m_stageSoon.isActive() || copiesMore) {
        stageNow();
    }
}

void RekordboxExportSyncController::setIncluded(int row, bool included)
{
    if (mayChoose()) {
        m_model.setIncluded(row, included);
        stageSoon();
    }
}

void RekordboxExportSyncController::setSectionIncluded(const QString &section, bool included)
{
    const auto s = RekordboxExportSyncListModel::sectionFromName(section);
    if (s && mayChoose()) {
        m_model.setSectionIncluded(*s, included);
        stageSoon();
    }
}

void RekordboxExportSyncController::includeSafe()
{
    if (mayChoose()) {
        m_model.includeSafe();
        stageSoon();
    }
}

void RekordboxExportSyncController::selectNone()
{
    if (mayChoose()) {
        m_model.selectNone();
        stageSoon();
    }
}

void RekordboxExportSyncController::resolveConflict(int row, bool rekordboxSide)
{
    if (mayChoose()) {
        m_model.resolveConflict(row, rekordboxSide);
        stageSoon();
    }
}

void RekordboxExportSyncController::clearConflictResolution(int row)
{
    if (mayChoose()) {
        m_model.clearResolution(row);
        stageSoon();
    }
}

void RekordboxExportSyncController::resolveAllConflicts(bool rekordboxSide)
{
    if (mayChoose()) {
        m_model.resolveAllConflicts(rekordboxSide);
        stageSoon();
    }
}

void RekordboxExportSyncController::keepEngineForTheRest()
{
    if (mayChoose()) {
        m_model.resolveAllConflicts(false, true);
        stageSoon();
    }
}

void RekordboxExportSyncController::clearAllConflictResolutions()
{
    if (mayChoose()) {
        m_model.clearAllResolutions();
        stageSoon();
    }
}

void RekordboxExportSyncController::unstageAll()
{
    if (m_stagedIds.isEmpty() && m_stagedByKey.empty()) {
        return;
    }
    if (LibraryEditSession *s = session(); s && !m_stagedIds.isEmpty()) {
        s->unstageAll(m_stagedIds);
    }
    m_stagedIds.clear();
    m_stagedByKey.clear();
    m_analysisLeftOut.clear();
    m_model.clearStaged();
    clearStagedStatusIfNothingStaged();
    emit stagedChanged();
}

QStringList RekordboxExportSyncController::unitKeysOf(const std::vector<Row> &rows,
                                                      const std::vector<std::size_t> &rowIndexes)
{
    // The planner's own graph: a row's key and every key it depends on,
    // the same links the page ticks rows together by. A membership depends
    // on its playlist's create or rename and on those of the folders above
    // it, and on the add of a track not yet in Engine; whatever a cancel
    // lets land, it lets what that needs land with it.
    QStringList keys;
    const auto add = [&keys](const std::string &key) {
        const QString text = QString::fromStdString(key);
        if (!text.isEmpty() && !keys.contains(text)) {
            keys << text;
        }
    };
    for (std::size_t i : rowIndexes) {
        add(rows[i].header.key);
        for (const auto &key : rows[i].header.dependsOn) {
            add(key);
        }
        // A conflict's chosen cues are a change of their own, staged after
        // the track's other cue write and linked to nothing else in the
        // graph: the track is the unit both write.
        if (rows[i].edit) {
            if (const auto *cues = std::get_if<domain::CueEdit>(&*rows[i].edit)) {
                add("cues-of|" + cues->pathKey);
            }
        }
    }
    return keys;
}

QString RekordboxExportSyncController::describeMetadataWrite(const std::vector<domain::MetadataEdit> &edits,
                                                            bool toEngine)
{
    using domain::MetadataEdit;
    if (edits.empty()) {
        return {};
    }
    QStringList fields;
    QString ratingText;
    bool restore = true;
    for (const MetadataEdit &e : edits) {
        if (e.field == MetadataEdit::Field::Rating) {
            fields << QStringLiteral("rating");
            ratingText = e.rating && *e.rating > 0 ? QStringLiteral("%1 star(s)").arg(*e.rating)
                                                   : QStringLiteral("unrated");
        } else if (e.field == MetadataEdit::Field::Genre) {
            fields << QStringLiteral("genre");
        } else {
            fields << QStringLiteral("comment");
        }
        restore = restore && restoresSeabassWrite(e);
    }
    const bool ratingAlone = fields.size() == 1 && fields.front() == QLatin1String("rating");
    const QString what = fields.join(QStringLiteral(" and "));
    if (toEngine) {
        const QString title = titleOf(edits.front().engine);
        return ratingAlone ? QStringLiteral("Set the rating of \"%1\" in Engine to %2").arg(title, ratingText)
                           : QStringLiteral("Set the %1 of \"%2\" in Engine as rekordbox has it").arg(what, title);
    }
    const QString title = titleOf(edits.front().rekordbox);
    if (restore) {
        // The export dropped what Seabass wrote there: it goes back.
        return QStringLiteral("Put the %1 Seabass wrote back on \"%2\" in rekordbox").arg(what, title);
    }
    // Nothing recorded who wrote rekordbox's value (an answer toward
    // Engine of an OriginUnknown conflict): Engine's goes over it, and is
    // not called Seabass's.
    return ratingAlone ? QStringLiteral("Set the rating of \"%1\" in rekordbox to %2, Engine's").arg(title, ratingText)
                       : QStringLiteral("Set the %1 of \"%2\" in rekordbox to Engine's").arg(what, title);
}

void RekordboxExportSyncController::stageSelected()
{
    if (busy() || !m_analysis) {
        return;
    }
    attachSession();
    LibraryEditSession *s = session();
    if (!s) {
        setErrorMessage("This stick's library could not be identified; nothing was changed.");
        return;
    }
    if (s->writing()) {
        // What runs, and what to do meanwhile: a save in the background
        // (#371) has no dialog on screen that says it.
        setErrorMessage(s->writeRefusalText());
        return;
    }
    setErrorMessage({});
    setStatusMessage({});
    stageNow();
}

void RekordboxExportSyncController::stageNow()
{
    m_stageSoon.stop();
    LibraryEditSession *s = session();
    if (busy() || !m_analysis || !s || s->writing()) {
        return;
    }
    const RekordboxExportSyncAnalysis &analysis = *m_analysis;
    const std::vector<Row> &rows = m_model.rows();

    // The ticked rows by what they are, in the model's order.
    std::vector<std::size_t> creates, adds, renames, members, metadataToEngine, cuesToEngine, deletes, removals,
        restoresMetadata, restoresCues, analysisAnswers, cueMoves, tags;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const Row &row = rows[i];
        if (!RekordboxExportSyncListModel::writable(row.section) || !row.included || !row.edit) {
            continue;
        }
        const EngineUpdateEdit &edit = *row.edit;
        if (std::holds_alternative<PlaylistCreate>(edit)) {
            creates.push_back(i);
        } else if (std::holds_alternative<TrackToAdd>(edit)) {
            adds.push_back(i);
        } else if (std::holds_alternative<PlaylistRename>(edit)) {
            renames.push_back(i);
        } else if (std::holds_alternative<MembershipEdit>(edit)) {
            members.push_back(i);
        } else if (const auto *m = std::get_if<MetadataEdit>(&edit)) {
            (m->direction == MetadataEdit::Direction::ToEngine ? metadataToEngine : restoresMetadata).push_back(i);
        } else if (const auto *c = std::get_if<CueEdit>(&edit)) {
            (c->plan.direction == SyncPlan::Direction::ToB ? cuesToEngine : restoresCues).push_back(i);
        } else if (std::holds_alternative<PlaylistDelete>(edit)) {
            deletes.push_back(i);
        } else if (std::holds_alternative<TrackToRemove>(edit)) {
            removals.push_back(i);
        } else if (std::holds_alternative<domain::AnalysisEdit>(edit)) {
            analysisAnswers.push_back(i);
        } else if (std::holds_alternative<domain::CueGridMoveEdit>(edit)) {
            cueMoves.push_back(i);
        } else if (std::holds_alternative<domain::TagEdit>(edit)) {
            tags.push_back(i);
        }
    }
    // Parents first for creates, deepest first for deletes, whatever order
    // an answer's rows joined in; and a conflict's chosen cues after the
    // track's other cue write, so the complete set is written last.
    std::stable_sort(creates.begin(), creates.end(), [&](std::size_t a, std::size_t b) {
        return depthOf(std::get<PlaylistCreate>(*rows[a].edit).path)
            < depthOf(std::get<PlaylistCreate>(*rows[b].edit).path);
    });
    std::stable_sort(deletes.begin(), deletes.end(), [&](std::size_t a, std::size_t b) {
        return depthOf(std::get<PlaylistDelete>(*rows[a].edit).path)
            > depthOf(std::get<PlaylistDelete>(*rows[b].edit).path);
    });
    const auto answersLast = [&](std::vector<std::size_t> &list) {
        std::stable_partition(list.begin(), list.end(), [&](std::size_t i) { return rows[i].fromConflictUid < 0; });
    };
    answersLast(cuesToEngine);
    answersLast(restoresCues);

    const QString rekordboxPath = m_rekordboxPath;
    const QString enginePath = m_enginePath;
    std::vector<Planned> planned;

    const auto probe = metadataProbe();
    const auto stageAdds = [&] {
        for (std::size_t i : adds) {
            const auto e = std::get<TrackToAdd>(*rows[i].edit);
            planned.push_back({{i}, true, [enginePath, e, probe](int hint) -> std::unique_ptr<PendingChange> {
                                   return std::make_unique<AddEngineTrackChange>(enginePath, e.rekordbox, probe, hint);
                               }});
        }
    };
    // The My Tags (#369) before every playlist: their folder gives up the name
    // "My Tags" to one of rekordbox's. And after the tracks they hold, which
    // then go first of all.
    std::optional<EngineTagTreeChange::Edits> tagEdits;
    if (analysis.tags) {
        std::vector<const domain::TagEdit *> ticked;
        for (std::size_t i : tags) {
            ticked.push_back(&std::get<domain::TagEdit>(*rows[i].edit));
        }
        std::set<std::string> adding;
        for (std::size_t i : adds) {
            adding.insert(std::get<TrackToAdd>(*rows[i].edit).pathKey);
        }
        tagEdits = engineTagEdits(*analysis.tags, ticked, adding, !creates.empty() || !renames.empty());
    }
    if (tagEdits) {
        stageAdds();
        planned.push_back({tags, true, [enginePath, edits = *tagEdits](int hint) -> std::unique_ptr<PendingChange> {
                               return std::make_unique<EngineTagTreeChange>(enginePath, edits, hint);
                           }});
    }

    // The plan's staging order: create playlists, add tracks, renames,
    // memberships, metadata, cues to Engine, playlist deletes, track
    // removals, restores to rekordbox, record baseline. But a rename a
    // create depends on goes before that create (#127, below), and for an id
    // rekordbox reused (#99): the old playlist's delete before the new
    // one's create, when both are ticked; every such delete first, before
    // any create or rename. A save that stops between them then leaves
    // what the record can say: the old playlist gone and the new one not
    // yet made (nothing under the id), never the new one made and the old
    // one left (which the record cannot hold under the id together with
    // the new one). The reuse rule made sure nothing else needs the old
    // order: the paths differ, rekordbox has nothing at the old one,
    // Engine has exactly one item there and, for a folder, nothing inside
    // it. Staged before every rename of this save (also one a create
    // pulls ahead, #127), the delete names the old playlist where Engine
    // has it now: the path the reused key records, not the planner's path
    // after the renames.
    std::map<std::uint32_t, std::size_t> reusedDeleteOf;
    for (std::size_t i : deletes) {
        if (const auto reused = domain::parseReusedPlaylistItemKey(rows[i].header.key)) {
            reusedDeleteOf.emplace(reused->id, i);
        }
    }
    std::set<std::size_t> deletedEarly;
    // A create inside a folder rekordbox renamed in the same export needs
    // the folder at its new name (#127): it depends on the rename's key,
    // and the renames up to that one are staged before it, in their own
    // order (each one's from-path assumes the renames before it). A
    // rename in turn needs the folders above its new path: they are made
    // before it, whatever their depth, with what they wait for (#455).
    // That ends: each is staged once.
    // The renames themselves go in the plan's order, not in the one their
    // conflicts were answered in.
    std::stable_sort(renames.begin(), renames.end(), [&](std::size_t a, std::size_t b) {
        return std::get<PlaylistRename>(*rows[a].edit).turn < std::get<PlaylistRename>(*rows[b].edit).turn;
    });
    std::set<std::size_t> renamesStaged;
    // Every rename staged, in its order: what a later delete's path has
    // been through when it applies (#112).
    std::vector<domain::RenameStep> stagedRenames;
    const auto stageRename = [&](std::size_t i) {
        const auto e = std::get<PlaylistRename>(*rows[i].edit);
        stagedRenames.push_back({e.pdbId, e.fromPath, e.toPath});
        planned.push_back({{i}, true, [enginePath, e](int hint) -> std::unique_ptr<PendingChange> {
                               return std::make_unique<RenameEnginePlaylistChange>(enginePath, e.fromPath, e.toPath,
                                                                                   hint, e.toTitles, e.engineId);
                           }});
    };
    std::function<void(std::size_t)> stageCreate;
    const auto stageRenameOnce = [&](std::size_t i) {
        if (!renamesStaged.insert(i).second) {
            return;
        }
        // Its own key too: an answer that makes the folder again and moves
        // the playlist into it has both under one (#128).
        std::vector<std::string> before = rows[i].header.dependsOn;
        before.push_back(rows[i].header.key);
        for (const auto &key : before) {
            for (std::size_t c : creates) {
                if (rows[c].header.key == key) {
                    stageCreate(c);
                }
            }
        }
        stageRename(i);
    };
    const auto stageRenamesNeededBy = [&](std::size_t create) {
        const auto &deps = rows[create].header.dependsOn;
        std::size_t upTo = 0;
        for (std::size_t r = 0; r < renames.size(); ++r) {
            if (std::find(deps.begin(), deps.end(), rows[renames[r]].header.key) != deps.end()) {
                upTo = r + 1;
            }
        }
        for (std::size_t r = 0; r < upTo; ++r) {
            stageRenameOnce(renames[r]);
        }
    };
    for (std::size_t i : creates) {
        const auto e = std::get<PlaylistCreate>(*rows[i].edit);
        if (const auto d = reusedDeleteOf.find(e.pdbId); d != reusedDeleteOf.end() && !deletedEarly.count(d->second)) {
            const std::string oldPath = domain::parseReusedPlaylistItemKey(rows[d->second].header.key)->recordedPath;
            const std::int64_t oldId = std::get<PlaylistDelete>(*rows[d->second].edit).engineId;
            planned.push_back({{d->second}, true, [enginePath, oldPath, oldId](int hint) -> std::unique_ptr<PendingChange> {
                                   return deleteEnginePlaylistChange(enginePath, oldPath, hint, oldId);
                               }});
            deletedEarly.insert(d->second);
        }
    }
    // Two rows that create the same path (two answers that each make a
    // folder Engine deleted again, #128) make it once: the later row joins
    // the earlier row's change and is applied, and recorded, with it.
    // Staged as a change of its own it would fail, Engine refusing a path
    // that already names a playlist, and the whole save with it.
    std::map<std::string, std::size_t> createdAt;
    std::set<std::size_t> createsStaged;
    stageCreate = [&](std::size_t i) {
        if (!createsStaged.insert(i).second) {
            return;
        }
        const auto e = std::get<PlaylistCreate>(*rows[i].edit);
        if (const auto made = createdAt.find(e.path); made != createdAt.end()) {
            planned[made->second].rows.push_back(i);
            return;
        }
        stageRenamesNeededBy(i);
        createdAt.emplace(e.path, planned.size());
        planned.push_back({{i}, true, [enginePath, e](int hint) -> std::unique_ptr<PendingChange> {
                               return std::make_unique<CreateEnginePlaylistChange>(enginePath, e.path, hint, e.titles);
                           }});
    };
    for (std::size_t i : creates) {
        stageCreate(i);
    }
    if (!tagEdits) {
        stageAdds();
    }
    for (std::size_t i : renames) {
        stageRenameOnce(i);
    }
    {
        // One change per playlist with every ticked edit for it: removes
        // first, adds in rekordbox's order.
        std::vector<std::string> order;
        std::map<std::string, std::vector<std::size_t>> byPlaylist;
        std::map<std::string, std::vector<std::string>> engineTitles;
        for (std::size_t i : members) {
            const auto &e = std::get<MembershipEdit>(*rows[i].edit);
            if (!e.engineTitles.empty()) {
                engineTitles[e.playlistPath] = e.engineTitles;
            }
            if (!byPlaylist.count(e.playlistPath)) {
                order.push_back(e.playlistPath);
            }
            byPlaylist[e.playlistPath].push_back(i);
        }
        // The ones that stay out, also those an answer would have put in.
        domain::PlacesLeftOut leftOut;
        const auto stays = [&leftOut](const EngineUpdateEdit &edit) {
            const auto *e = std::get_if<MembershipEdit>(&edit);
            if (e && e->kind == MembershipEdit::Kind::Remove) {
                leftOut.keep(*e);
            } else if (e) {
                leftOut.leaveOut(*e);
            }
        };
        for (const Row &row : rows) {
            if (row.included && row.edit) {
                if (const auto *e = std::get_if<MembershipEdit>(&*row.edit); e && e->kind == MembershipEdit::Kind::Add) {
                    leftOut.keep(*e);
                }
            } else if (row.edit) {
                stays(*row.edit);
            }
            for (const auto *conflict : RekordboxExportSyncListModel::conflictsOf(row)) {
                for (const auto *choice : {&conflict->rekordboxChoice, &conflict->engineChoice}) {
                    // One that makes, renames or deletes a playlist fills it
                    // from the start: its places say nothing of the playlist
                    // the other answer leaves.
                    if (std::none_of(choice->begin(), choice->end(), [](const EngineUpdateEdit &edit) {
                            return std::holds_alternative<PlaylistCreate>(edit) || std::holds_alternative<PlaylistRename>(edit)
                                || std::holds_alternative<PlaylistDelete>(edit);
                        })) {
                        std::for_each(choice->begin(), choice->end(), stays);
                    }
                }
            }
        }
        for (const std::string &playlist : order) {
            std::vector<std::size_t> group = byPlaylist[playlist];
            std::stable_partition(group.begin(), group.end(), [&](std::size_t i) {
                return std::get<MembershipEdit>(*rows[i].edit).kind == MembershipEdit::Kind::Remove;
            });
            {
                // An answer's rows are not among the others' in place.
                const auto firstAdd = std::find_if(group.begin(), group.end(), [&](std::size_t i) {
                    return std::get<MembershipEdit>(*rows[i].edit).kind == MembershipEdit::Kind::Add;
                });
                const std::vector<std::size_t> added(firstAdd, group.end());
                std::vector<std::pair<std::string, std::string>> places;
                for (std::size_t i : added) {
                    const auto &e = std::get<MembershipEdit>(*rows[i].edit);
                    places.emplace_back(e.pathKey, leftOut.placeAfter(e));
                }
                auto to = firstAdd;
                for (std::size_t at : domain::inOrderOfPlaces(places)) {
                    *to++ = added[at];
                }
            }
            std::vector<EngineMembershipChange::Add> addList;
            std::vector<EngineMembershipChange::Remove> removeList;
            for (std::size_t i : group) {
                const auto &e = std::get<MembershipEdit>(*rows[i].edit);
                // The member's own item key, also for an answer's row, which
                // carries its conflict's (#488 S3).
                const std::string itemKey = rows[i].fromConflictUid >= 0 ? domain::memberItemKey(e.pdbId, e.pathKey)
                                                                         : rows[i].header.key;
                if (e.kind == MembershipEdit::Kind::Remove) {
                    removeList.push_back({e.track.sourceId, e.track.filePath, e.track.title, itemKey});
                    continue;
                }
                EngineMembershipChange::Add add;
                const auto own = analysis.engineFileByKey.find(e.pathKey);
                add.filePath = own != analysis.engineFileByKey.end() ? own->second : e.track.filePath;
                add.title = e.track.title;
                // rekordbox's own file too: the save asks whether the
                // paired row is that track's (#488).
                add.rekordboxFilePath = e.track.filePath;
                add.itemKey = itemKey;
                if (const std::string after = leftOut.placeAfter(e); !after.empty()) {
                    // The anchor by its file. A key no file is known for
                    // still goes as a path (a non-empty one that names
                    // nothing), so the writer appends rather than putting
                    // the track first.
                    const auto file = analysis.engineFileByKey.find(after);
                    add.afterFilePath = file != analysis.engineFileByKey.end() ? file->second : after;
                }
                addList.push_back(std::move(add));
            }
            const auto titlesIt = engineTitles.find(playlist);
            const std::vector<std::string> titles = titlesIt != engineTitles.end() ? titlesIt->second
                                                                                  : std::vector<std::string>{};
            planned.push_back({group, true,
                               [enginePath, playlist, addList, removeList,
                                titles](int hint) -> std::unique_ptr<PendingChange> {
                                   return std::make_unique<EngineMembershipChange>(enginePath, playlist, addList,
                                                                                   removeList, hint, titles);
                               }});
        }
    }
    // A track's rating and comment are one change: one id per track and
    // catalog, and a second would replace the first.
    const auto metadataChanges = [&](const std::vector<std::size_t> &list, bool toEngine) {
        std::vector<std::string> order;
        std::map<std::string, std::vector<std::size_t>> byTrack;
        for (std::size_t i : list) {
            const auto &e = std::get<MetadataEdit>(*rows[i].edit);
            const std::string id = toEngine ? e.engine.sourceId : e.rekordbox.sourceId;
            if (!byTrack.count(id)) {
                order.push_back(id);
            }
            byTrack[id].push_back(i);
        }
        for (const std::string &id : order) {
            const std::vector<std::size_t> group = byTrack[id];
            const auto &first = std::get<MetadataEdit>(*rows[group.front()].edit);
            domain::MetadataRestoreProposal proposal;
            proposal.stickTrack = toEngine ? first.engine : first.rekordbox;
            std::vector<MetadataEdit> edits;
            for (std::size_t i : group) {
                const auto &e = std::get<MetadataEdit>(*rows[i].edit);
                edits.push_back(e);
                if (e.field == MetadataEdit::Field::Rating) {
                    proposal.ratingOffered = true;
                    // 0 stars is unrated to every writer: a cleared rating
                    // is written as one.
                    proposal.rating = e.rating.value_or(0);
                } else if (e.field == MetadataEdit::Field::Genre) {
                    proposal.genreOffered = true;
                    proposal.genre = e.genre;
                } else {
                    proposal.commentOffered = true;
                    proposal.comment = e.comment;
                }
            }
            const QString description = describeMetadataWrite(edits, toEngine);
            const QString format = toEngine ? QStringLiteral("engine") : QStringLiteral("rekordbox");
            const QString path = toEngine ? enginePath : rekordboxPath;
            // #440: a rating onto rekordbox goes into OneLibrary too, and
            // only over the rating the scan read there. No OneLibrary when
            // the page read the stick: it listed the track nowhere. Not
            // read, or the track not told apart: nullopt.
            const bool checkRating = !toEngine && proposal.ratingOffered;
            std::optional<infrastructure::onelibrary::OneLibraryRatingsAsRead> ratingAsRead;
            const infrastructure::onelibrary::OneLibraryRatingNever never =
                analysis.oneLibraryRatingsLeftOut.of(proposal.stickTrack.filePath);
            if (checkRating && !analysis.oneLibrary) {
                ratingAsRead.emplace();
            } else if (checkRating && analysis.oneLibraryRatingsRead) {
                if (const auto found = analysis.oneLibraryRatings.find(proposal.stickTrack.filePath);
                    found != analysis.oneLibraryRatings.end()) {
                    ratingAsRead = found->second;
                }
            }
            planned.push_back({group, toEngine,
                               [format, path, id, proposal, description, checkRating, ratingAsRead,
                                never](int hint) -> std::unique_ptr<PendingChange> {
                                   auto inner = std::make_unique<RestoreMetadataChange>(format, path, q(id), proposal,
                                                                                        hint);
                                   if (checkRating) {
                                       inner->setOneLibraryRatingAsRead(ratingAsRead, never);
                                   }
                                   return std::make_unique<PageChange>(std::move(inner),
                                                                       PageChange::Said{{}, description, {}, {}});
                               }});
        }
    };
    const auto cueChanges = [&](const std::vector<std::size_t> &list, bool toEngine) {
        for (std::size_t i : list) {
            const SyncPlan plan = std::get<CueEdit>(*rows[i].edit).plan;
            const bool answer = rows[i].fromConflictUid >= 0;
            planned.push_back({{i}, toEngine,
                               [rekordboxPath, enginePath, plan, answer](int hint) -> std::unique_ptr<PendingChange> {
                                   auto inner = std::make_unique<SyncPlanChange>(rekordboxPath, enginePath, plan, hint);
                                   // Written only onto the cues the page read: a
                                   // player's cue set since, with the stick out
                                   // and back, is not written over (#424).
                                   inner->setCheckTargetAsRead(true);
                                   inner->setLeftAloneAsChosen(true);
                                   if (!answer) {
                                       return ownedByRekordboxExportSync(std::move(inner));
                                   }
                                   // The track's other cue write has this
                                   // id; both are staged, this one last.
                                   const QString id =
                                       rekordboxExportSyncOwner() + QStringLiteral(":answer:") + inner->id();
                                   return std::make_unique<PageChange>(std::move(inner),
                                                                       PageChange::Said{id, {}, {}, {}});
                               }});
        }
    };
    metadataChanges(metadataToEngine, true);
    cueChanges(cuesToEngine, true);
    // rekordbox's analysis of the tracks written to Engine goes here, after
    // every Engine write of a track and before the deletes, when
    // Preferences asks for it (application::SyncAnalysisPolicy). With both
    // off nothing is staged, and the save is the one it always was.
    const std::size_t analysisAt = planned.size();
    const SyncAnalysisStaging analysisStaging = SyncAnalysisStaging::fromPreferences(rekordboxPath);
    std::vector<SyncAnalysisChange::Track> analysisTracks = analysisStaging.any()
        ? tracksForAnalysis(rows, adds, metadataToEngine, cuesToEngine, analysisStaging.stickRoot)
        : std::vector<SyncAnalysisChange::Track>{};
    // #236, #414: the tracks whose grid goes over one Seabass left on Engine. With a
    // move row, only while it is ticked: the move rides in the rider, which
    // writes the grid with it. Unticked, or not decided by the page at all,
    // the rider has no permission and leaves the grid alone.
    {
        std::set<std::string> movesTicked;
        for (std::size_t i : cueMoves) {
            movesTicked.insert(std::get<domain::CueGridMoveEdit>(*rows[i].edit).rekordbox.sourceId);
        }
        std::set<std::string> cuesFromRekordbox;
        for (std::size_t i : cuesToEngine) {
            cuesFromRekordbox.insert(std::get<CueEdit>(*rows[i].edit).plan.match.trackA.sourceId);
        }
        using Permission = SyncAnalysisChange::Track::GridPermission;
        for (auto &track : analysisTracks) {
            const auto settled = analysis.replacedAnalysis.settled.find(track.rekordbox.sourceId);
            if (settled == analysis.replacedAnalysis.settled.end()
                || (settled->second.move && !movesTicked.count(track.rekordbox.sourceId))
                || (settled->second.onlyWithCueRow && !cuesFromRekordbox.count(track.rekordbox.sourceId))) {
                continue;
            }
            track.gridPermission = Permission::Settled;
            track.overEngineGrid = settled->second;
            track.overEngineGrid->cuesFromRekordbox = cuesFromRekordbox.count(track.rekordbox.sourceId) > 0;
        }
    }
    // The conflicts over a grid or a waveform answered with rekordbox's
    // (#136): each part a change of its own, after the track's rider, so
    // the part the rider left alone is written last.
    for (std::size_t i : analysisAnswers) {
        const auto e = std::get<domain::AnalysisEdit>(*rows[i].edit);
        SyncAnalysisChange::Track track;
        track.rekordbox = e.rekordbox;
        track.engineTrackId = e.engine.sourceId;
        track.engineFilePath = e.engine.filePath;
        track.analysisDigest = e.analysisDigest;
        application::AnalysisCopyOptions options;
        // A completion takes both parts: rekordbox's waveform goes into a
        // row the player has not finished only with rekordbox's grid.
        options.grids = e.part == domain::AnalysisEdit::Part::Grid || e.completesRow;
        options.waveforms = e.part == domain::AnalysisEdit::Part::Waveform;
        const std::string stickRoot = analysisStaging.stickRoot;
        const auto answerProbe = analysisStaging.probe;
        const bool lockedWhenAsked = e.engineLocked;
        planned.push_back({{i}, true,
                           [rekordboxPath, enginePath, stickRoot, track, options, answerProbe,
                            lockedWhenAsked](int hint) -> std::unique_ptr<PendingChange> {
                               auto change = std::make_unique<SyncAnalysisChange>(
                                   rekordboxExportSyncOwner(), rekordboxPath, enginePath, stickRoot, track, options,
                                   answerProbe, hint, true);
                               change->answerWithRekordboxs(lockedWhenAsked);
                               return change;
                           }});
    }
    for (std::size_t i : deletes) {
        if (deletedEarly.count(i)) {
            continue;
        }
        // Where Engine has the playlist when the delete applies: its path
        // before the save through the renames staged before it, not the
        // planner's path after every rename of the plan (#112). A rename
        // left unticked above it leaves it where it is, and a delete there
        // would find nothing and be skipped as if done.
        const auto &e = std::get<PlaylistDelete>(*rows[i].edit);
        const std::string path =
            domain::pathAfterRenames(e.pathNow.empty() ? e.path : e.pathNow, stagedRenames, e.movedBy);
        planned.push_back({{i}, true, [enginePath, path, id = e.engineId](int hint) -> std::unique_ptr<PendingChange> {
                               return deleteEnginePlaylistChange(enginePath, path, hint, id);
                           }});
    }
    for (std::size_t i : removals) {
        const auto e = std::get<TrackToRemove>(*rows[i].edit);
        planned.push_back({{i}, true, [enginePath, e](int hint) -> std::unique_ptr<PendingChange> {
                               return std::make_unique<RemoveEngineTrackChange>(enginePath, e.engine, hint);
                           }});
    }
    metadataChanges(restoresMetadata, false);
    cueChanges(restoresCues, false);

    // What the save may write into m.db: every Engine change, which is what
    // decides the scratch copy.
    const int engineChanges =
        static_cast<int>(std::count_if(planned.begin(), planned.end(), [](const Planned &p) { return p.engine; }))
        + static_cast<int>(analysisTracks.size());

    // The record: what the page offered, what it stages, what was left.
    RecordPlan record = recordPlanOf(rows, analysis);
    std::set<std::string> &offered = record.offered;
    std::set<std::string> &applied = record.applied;
    std::map<std::string, std::string> &declined = record.declined;

    std::vector<std::unique_ptr<PendingChange>> changes;
    RecordRekordboxBaselineChange::AppliedBy appliedBy;
    // Each change's rows with the change's own id and words, taken here:
    // the analysis riders are inserted among the changes below, so a
    // position in `changes` is not a position in `planned`.
    struct RowsOfChange
    {
        std::vector<std::size_t> rows;
        QString id;
        QString description;
    };
    std::vector<RowsOfChange> rowsOfChange;
    std::set<std::pair<QString, QString>> unitsAndVerbs;
    const std::map<int, const Row *> conflictRows = conflictRowsByUid(rows);
    for (Planned &p : planned) {
        std::unique_ptr<PendingChange> change = std::make_unique<PageChange>(
            p.make(engineChanges), PageChange::Said{{}, {}, {}, {}, unitKeysOf(rows, p.rows)});
        std::vector<std::string> keys;
        for (std::size_t i : p.rows) {
            std::vector<std::string> rowKeys = withCueItems(rows[i].header);
            // What an answer settles beyond its key goes with it: a save
            // that stops before it lands puts those items back too.
            const auto held = heldWithAnswer(conflictRows, rows[i]);
            rowKeys.insert(rowKeys.end(), held.begin(), held.end());
            for (const auto &key : rowKeys) {
                applied.insert(key);
                if (std::find(keys.begin(), keys.end(), key) == keys.end()) {
                    keys.push_back(key);
                }
            }
        }
        appliedBy.emplace_back(change->id().toStdString(), std::move(keys));
        rowsOfChange.push_back({p.rows, change->id(), change->description()});
        unitsAndVerbs.insert({change->unit(), change->verb()});
        changes.push_back(std::move(change));
    }
    for (const auto &key : applied) {
        declined.erase(key);
    }
    // An answer to remember (MetadataEdit::rememberAs): a rating Seabass
    // wrote, kept as Engine's over the one rekordbox's export brought
    // back. Recorded as a declined entry of its own, so the next export
    // that brings the same rating back puts Engine's back without asking.
    for (const Row &row : rows) {
        if (!RekordboxExportSyncListModel::writable(row.section) || !row.included || !row.edit) {
            continue;
        }
        if (const auto *edit = std::get_if<domain::MetadataEdit>(&*row.edit); edit && !edit->rememberAs.empty()) {
            declined[row.header.key] = edit->rememberAs;
        }
    }

    if (changes.empty() && !record.worthSaving() && (analysis.proposal.hasBaseline || !analysis.proposal.empty())) {
        if (s->replaceAll(rekordboxExportSyncOwner(), {})) {
            m_stagedIds.clear();
            m_stagedByKey.clear();
            m_analysisLeftOut.clear();
            m_model.clearStaged();
            emit stagedChanged();
        }
        return;
    }

    // The save's summary sums every change's units under the first
    // change's noun and verb: "12 of 12 playlists created" for a save that
    // also added tracks would not be true. A save of more than one kind of
    // change is told in changes.
    if (unitsAndVerbs.size() > 1) {
        changes.front() = std::make_unique<PageChange>(
            std::move(changes.front()), PageChange::Said{{}, {}, QStringLiteral("changes"), QStringLiteral("made")});
    }

    // The analysis rides with the tracks: it carries none of the save's
    // count (SyncAnalysisChange::unitsWritten) and says what it did in the
    // save's summary notes, so the count above is the sync's as it was.
    // A part whose conflict is answered, either way, now or remembered from
    // an earlier save, is the answer's alone: the rider leaves it out, so
    // the note never asks what was answered (Engine's side writes nothing;
    // rekordbox's is its own change, both parts for a completion).
    std::map<std::string, std::set<domain::AnalysisEdit::Part>> answeredParts = analysis.rememberedAnalysisAnswers;
    for (std::size_t i : analysisAnswers) {
        const auto &e = std::get<domain::AnalysisEdit>(*rows[i].edit);
        answeredParts[e.rekordbox.sourceId].insert(e.part);
        if (e.completesRow) {
            answeredParts[e.rekordbox.sourceId].insert(domain::AnalysisEdit::Part::Grid);
        }
    }
    for (const Row &row : rows) {
        if (row.section != Section::Conflicts || row.resolvedSide != QLatin1String("engine") || !row.conflict) {
            continue;
        }
        for (const auto &edit : row.conflict->rekordboxChoice) {
            if (const auto *e = std::get_if<domain::AnalysisEdit>(&edit)) {
                answeredParts[e->rekordbox.sourceId].insert(e->part);
            }
        }
    }
    if (!analysisTracks.empty()) {
        std::vector<std::unique_ptr<PendingChange>> riders;
        for (const auto &track : analysisTracks) {
            // Not compared when the page was read: left as it is, as the
            // page says, rather than written or said to differ unasked.
            if (analysis.uncomparedAnalysis.count(track.rekordbox.sourceId)
                || analysis.unkeepableAnalysis.count(track.rekordbox.sourceId)) {
                continue;
            }
            application::AnalysisCopyOptions options = analysisStaging.options;
            // #136: a part both sides hold, differently, is asked, never
            // written over Engine's own or left without saying so.
            options.differingIsConflict = true;
            if (const auto answered = answeredParts.find(track.rekordbox.sourceId); answered != answeredParts.end()) {
                options.grids = options.grids && !answered->second.count(domain::AnalysisEdit::Part::Grid);
                options.waveforms = options.waveforms && !answered->second.count(domain::AnalysisEdit::Part::Waveform);
            }
            // #236: the analysis file still holds Seabass's own grid.
            options.grids = options.grids && !analysis.replacedAnalysis.stillSeabass.count(track.rekordbox.sourceId);
            if (!options.grids && !options.waveforms) {
                continue;
            }
            riders.push_back(std::make_unique<SyncAnalysisChange>(rekordboxExportSyncOwner(), rekordboxPath,
                                                                  enginePath, analysisStaging.stickRoot, track,
                                                                  options, analysisStaging.probe, engineChanges,
                                                                  riders.empty()));
        }
        changes.insert(changes.begin() + static_cast<std::ptrdiff_t>(analysisAt),
                       std::make_move_iterator(riders.begin()), std::make_move_iterator(riders.end()));
    }

    const auto stickRelativeOf = [root = analysis.stickRoot](const std::string &filePath) {
        return baselineStickRelativePath(root, filePath);
    };
    carryRememberedAnswers(analysis.stickRoot, analysis.rekordbox,
                           analysis.baseline ? &*analysis.baseline : nullptr, applied, declined,
                           analysis.pathKeyOf);
    domain::RekordboxBaseline next =
        domain::nextBaseline(analysis.baseline ? &*analysis.baseline : nullptr, analysis.rekordbox,
                             analysis.rekordboxPlaylists, analysis.currentSequence, offered, applied, declined,
                             stickRelativeOf, analysis.pathKeyOf, nullptr, analysis.rekordboxTracksMissing());
    next.authorUnknown = analysis.baseline && analysis.baseline->authorUnknown && leavesOpen(rows, record);
    std::set<std::string> reusedIds;
    // Who put each track, playlist and entry there (#559).
    domain::settleItemOrigins(next, analysis.baseline ? &*analysis.baseline : nullptr, applied, offered,
                              &analysis.engineMembers);
    const std::set<std::string> asked = domain::askedWithoutRecord(analysis.proposal);
    domain::settleLeftOpen(next, analysis.baseline ? &*analysis.baseline : nullptr, asked, applied, declined,
                           analysis.proposal.leftOpenSettled);
    // #560: a Seabass mark both libraries settled goes.
    domain::dropSettledCueMarks(next, analysis.proposal.cueMarksSettled);
    std::set<std::string> leftOpen;
    std::set_difference(offered.begin(), offered.end(), applied.begin(), applied.end(),
                        std::inserter(leftOpen, leftOpen.end()));
    for (const auto &key : offered) {
        if (domain::parseReusedPlaylistItemKey(key)) {
            reusedIds.insert(key);
        }
    }
    // #178: copying rekordbox's analysis switched off in Preferences, with
    // Experimental on (off, the switches are not on the page and nothing
    // points at them). The tracks this save writes to Engine that
    // rekordbox analysed, as the riders would have taken them, each with
    // the ids of the changes that write it.
    const bool gridsOff = application::SyncAnalysisPolicy::experimentalEnabled()
        && !application::SyncAnalysisPolicy::copyBeatGrids();
    const bool waveformsOff = application::SyncAnalysisPolicy::experimentalEnabled()
        && !application::SyncAnalysisPolicy::copyWaveforms();
    std::vector<QStringList> analysisLeftOut;
    if (gridsOff || waveformsOff) {
        const auto written = tracksForAnalysis(rows, adds, metadataToEngine, cuesToEngine, analysisStaging.stickRoot);
        for (const auto &track : written) {
            if (!track.leaveAloneBecause.isEmpty() || !rekordboxAnalysed(track.rekordbox)) {
                continue;
            }
            QStringList ids;
            for (const RowsOfChange &staged : rowsOfChange) {
                for (std::size_t i : staged.rows) {
                    const QString key = QString::fromStdString(rows[i].header.key);
                    if (track.unitKeys.contains(key) && !ids.contains(staged.id)) {
                        ids << staged.id;
                    }
                }
            }
            if (!ids.isEmpty()) {
                analysisLeftOut.push_back(std::move(ids));
            }
        }
    }
    auto ownRecord = std::make_unique<RecordRekordboxBaselineChange>(analysis.stickRoot, std::move(next),
                                                                     std::move(appliedBy), std::move(reusedIds));
    ownRecord->keyTracksBy(analysis.pathKeyOf);
    ownRecord->leavesOpen(std::move(leftOpen));
    ownRecord->asksAgain(asked);
    if (analysis.baseline && analysis.baseline->authorUnknown) {
        ownRecord->replacesRecordNotInStep();
    }
    if (record.leftOut) {
        ownRecord->settlesLostDeletions(std::move(*record.leftOut));
    }
    std::unique_ptr<PendingChange> recordChange = std::move(ownRecord);
    std::vector<QStringList> leftOutForPage = analysisLeftOut;
    if (!analysisLeftOut.empty()) {
        recordChange = std::make_unique<AnalysisOffNoteChange>(std::move(recordChange), std::move(analysisLeftOut),
                                                               gridsOff, waveformsOff);
    }
    if (analysis.tags && analysis.tags->cannot.empty()) {
        // Answered with Engine's side, now or in an earlier Sync.
        std::set<std::string> leftAsIs(analysis.proposal.declinedSuppressed.begin(),
                                       analysis.proposal.declinedSuppressed.end());
        for (const auto &[key, state] : declined) {
            leftAsIs.insert(key);
        }
        recordChange = recordingEngineTags(std::move(recordChange), analysis.tags, std::move(leftAsIs), enginePath);
    }
    changes.push_back(std::move(recordChange));

    QStringList ids;
    for (const auto &change : changes) {
        ids << change->id();
    }
    if (!s->replaceAll(rekordboxExportSyncOwner(), std::move(changes))) {
        return;  // the session said why (a lock, a read-only backup, another page)
    }
    m_stagedIds = ids;
    m_analysisLeftOut = std::move(leftOutForPage);
    m_analysisLeftOutGrids = gridsOff;
    m_analysisLeftOutWaveforms = waveformsOff;
    m_stagedByKey.clear();
    std::vector<std::pair<std::size_t, QString>> stagedRows;
    for (const RowsOfChange &staged : rowsOfChange) {
        for (std::size_t i : staged.rows) {
            m_stagedByKey[rows[i].planKey] = {staged.id, staged.description};
            stagedRows.emplace_back(i, staged.description);
        }
    }
    m_model.setStagedRows(stagedRows);
    emit stagedChanged();
}

}  // namespace seabass::gui
