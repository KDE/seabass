// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "metadata_restore_controller.hpp"

#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <limits>
#include <exception>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <utility>

#include "application/genre_spelling.hpp"
#include "application/path_key.hpp"
#include "application/phased_progress.hpp"
#include "application/use_cases/collapse_catalog_rows.hpp"
#include "domain/metadata_merge.hpp"
#include "gui/stick_path.hpp"
#include "gui/unsupported_schema.hpp"
#include "gui/edit/changes/restore_backed_up_analysis_change.hpp"
#include "gui/edit/changes/restore_metadata_change.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/future_result.hpp"
#include "gui/main_thread_shared.hpp"
#include "gui/local_file_url.hpp"
#include "gui/metadata_row_text.hpp"
#include "gui/stick_catalogs.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/local/cue_origins_file.hpp"
#include "infrastructure/local/cue_origins_record.hpp"
#include "infrastructure/local/metadata_analysis_restore.hpp"
#include "infrastructure/local/metadata_store.hpp"
#include "infrastructure/media/volume_label.hpp"

namespace seabass::gui
{

using domain::MetadataRestoreProposal;
using infrastructure::local::MetadataStore;

namespace
{

// Two genres that are one for Sync are one for a restore (#368).
bool sameGenre(std::string_view a, std::string_view b)
{
    return application::sameGenre(a, b);
}

// The catalogs' rows folded into files first, so a track three catalogs
// list is one proposal carrying all three rows -- not three proposals,
// each of which would look like a separate track to restore.
// OneLibrary's rating and comment left out of the fold, as before its
// reader read them: see withoutOneLibraryAnnotations().
template<typename Catalogs>
std::vector<domain::Track> filesOf(const Catalogs &catalogs)
{
    std::vector<domain::Track> rows;
    for (const auto *catalog : {&catalogs.rekordbox, &catalogs.oneLibrary, &catalogs.engine}) {
        if (*catalog) {
            rows.insert(rows.end(), (*catalog)->begin(), (*catalog)->end());
        }
    }
    std::vector<domain::Track> files = application::collapseCatalogRows(application::withoutOneLibraryAnnotations(rows));
    // Each row's own rating and comment, OneLibrary's too: a save that
    // writes either into a catalog compares what it finds there with what
    // that catalog held (#424), and the fold above took OneLibrary's away.
    application::restoreOneLibraryRowAnnotations(files, rows);
    return files;
}

// Where a stored track was last backed up from, for the row and the stick
// picker. storedId is the row id as text, which is how the store spells it
// on a domain::Track; stoll is safe on anything readAll() produced and
// guarded for anything that was not: a row that cannot say where it came
// from is filed under "A stick with no name", not worth failing a scan.
template<typename Sources>
void sayWhereFrom(MetadataRestoreProposal &proposal, const Sources &sources)
{
    try {
        const auto found = sources.find(std::stoll(proposal.storedId));
        if (found != sources.end()) {
            proposal.storedFrom = found->second.stickLabel;
            proposal.storedFromLibraryId = found->second.libraryId;
        }
    } catch (const std::exception &) {
    }
}

// The names the stick's files have now, as the cue origins are kept by.
std::set<std::string> cueOriginsKeysOf(const std::vector<domain::Track> &stickTracks, const QString &libraryPath)
{
    std::set<std::string> keys;
    for (const domain::Track &track : stickTracks) {
        keys.insert(infrastructure::local::cueOriginsKeyOf(libraryPath.toStdString(), track));
    }
    return keys;
}

// Where the DJ first put the cues Seabass moved, as the backup has it.
// `own` are those kept from the stick on the page, `onStick` the names of
// the files on it. A record kept from this stick (`stick`) under a name none
// of them has, and that `store` says can be this very file's
// (earlierNamesOf()), is the track's file's before it got another (Moved
// Files carries only what the stick still had): its lines tell of the places
// the new name's do not (#269). Not added to another stick's record: whose
// the lines are is said once for a whole record (ofAnotherStick), and
// another stick's count for less than this one's.
//
// `others` are the blocks other sticks kept, the newest first: each of the
// file's, other than the one found, is asked after it cue by cue (#269).
// None where no record was found to ask first (no key, one stick chosen, or
// the block found is damaged): then nothing is asked, as before.
void addCueOrigins(MetadataRestoreProposal &proposal, MetadataStore &store, const std::string &stick,
                   const MetadataStore::CueOriginsBlocks &blocks,
                   const MetadataStore::CueOriginsBlocks &own, const std::set<std::string> &onStick,
                   const QString &libraryPath, const MetadataStore::CueOriginsBlockLists &others)
{
    using infrastructure::local::CueOriginsLookup;
    try {
        const std::int64_t storedId = std::stoll(proposal.storedId);
        const std::string key = infrastructure::local::cueOriginsKeyOf(libraryPath.toStdString(), proposal.stickTrack);
        const auto found = blocks.find({storedId, key});
        if (found != blocks.end()) {
            auto lookup = infrastructure::local::parseCueOriginsBlock(found->second);
            if (lookup.status == CueOriginsLookup::Status::Found) {
                proposal.cueOrigins = domain::BackedUpCueOrigins{std::move(lookup.record), own.count(found->first) == 0};
            }
        }
        if (key.empty()) {
            return;
        }
        const auto addOtherSticks = [&] {
            const auto list = others.find({storedId, key});
            if (!proposal.cueOrigins || list == others.end()) {
                return;
            }
            for (const std::string &block : list->second) {
                if (found != blocks.end() && block == found->second) {
                    continue;
                }
                auto lookup = infrastructure::local::parseCueOriginsBlock(block);
                if (lookup.status == CueOriginsLookup::Status::Found && !lookup.record.cues.empty()) {
                    proposal.cueOrigins->otherSticks.push_back(std::move(lookup.record));
                }
            }
        };
        if (proposal.cueOrigins && proposal.cueOrigins->ofAnotherStick) {
            addOtherSticks();
            return;
        }
        std::vector<domain::CueOrigins> before;
        std::optional<std::set<std::string>> earlierNames;
        for (auto it = own.lower_bound({storedId, std::string()}); it != own.end() && it->first.first == storedId; ++it) {
            if (it->first.second == key || onStick.count(it->first.second) > 0) {
                continue;
            }
            if (!earlierNames) {
                std::error_code ec;
                const auto size = std::filesystem::file_size(pathFromUtf8(proposal.stickTrack.filePath), ec);
                earlierNames = store.earlierNamesOf(storedId, stick, key, ec ? 0 : static_cast<std::uint64_t>(size));
            }
            if (earlierNames->count(it->first.second) == 0) {
                continue;
            }
            auto lookup = infrastructure::local::parseCueOriginsBlock(it->second);
            if (lookup.status == CueOriginsLookup::Status::Found && !lookup.record.cues.empty()) {
                before.push_back(std::move(lookup.record));
            }
        }
        // The name written to last counts before an older one.
        const auto lastWrite = [](const domain::CueOrigins &record) {
            std::int64_t last = 0;
            for (const domain::CueOrigin &line : record.cues) {
                last = std::max(last, line.lastUnix);
            }
            return last;
        };
        std::stable_sort(before.begin(), before.end(), [&](const domain::CueOrigins &a, const domain::CueOrigins &b) {
            return lastWrite(a) > lastWrite(b);
        });
        for (const domain::CueOrigins &record : before) {
            if (!proposal.cueOrigins) {
                proposal.cueOrigins = domain::BackedUpCueOrigins{domain::CueOrigins{key, {}, {}}, false};
            }
            proposal.cueOrigins->record = domain::withLinesOfOtherName(proposal.cueOrigins->record, record);
        }
        addOtherSticks();
    } catch (const std::exception &) {
        // No stored row to ask about.
    }
}

// The cue points the same save leaves on the track, where its cues go
// back with the grid (#453): each library's list as written, and the
// backup's own, on rekordbox's timeline (the one the scan gives and the
// grid check measures on: MetadataRestoreProposal::cuesNow() the other
// way round).
infrastructure::local::CuesAfterRestore cuesAfterRestore(const MetadataRestoreProposal &proposal)
{
    const auto &rows = proposal.stickTrack.catalogRows;
    // Each Engine row by its own shift (about 25 ms apart with the import
    // mark and without); the backup's own cue points by the first row's.
    const auto shiftOf = [&proposal](const domain::CatalogRowRef &row) {
        return proposal.cuesEngineShiftMs ? *proposal.cuesEngineShiftMs - row.cueTimelineShiftMs : 0.0;
    };
    const auto engine = std::find_if(rows.begin(), rows.end(), [](const auto &row) { return row.format == "engine"; });
    const double firstShiftMs = engine != rows.end() ? shiftOf(*engine) : 0.0;
    const auto onRekordboxTimeline = [](std::vector<domain::CuePoint> cues, double shiftMs) {
        for (domain::CuePoint &cue : cues) {
            cue.positionMs -= shiftMs;
            cue.loopEndMs -= cue.isLoop ? shiftMs : 0.0;
        }
        return cues;
    };
    infrastructure::local::CuesAfterRestore after;
    after.gridsOwn = onRekordboxTimeline(proposal.cues, firstShiftMs);
    for (const auto &row : rows) {
        if (!proposal.cuesGoTo(row, true)) {
            continue;
        }
        if (row.format == "engine") {
            try {
                after.engine[std::stoll(row.sourceId)] =
                    onRekordboxTimeline(proposal.cuesFor(row.format, row.sourceId), shiftOf(row));
            } catch (const std::exception &) {
                // Not a row id: the change measures the row's own cues.
            }
        } else if (!after.rekordbox) {
            after.rekordbox = onRekordboxTimeline(proposal.cuesFor(row.format, row.sourceId), firstShiftMs);
        }
    }
    return after;
}

// The stick against the backup's beat grids and waveforms (#149): every
// matched track, the ones with nothing else to restore too. On a
// background thread, like the scan.
MetadataRestoreAnalysisResult runAnalysisTask(QString libraryPath, int stickTrackCount,
                                              MetadataStore::AnalysisFrom from,
                                              std::shared_ptr<QtProgressReporter> reporter,
                                              application::CancellationToken cancel)
{
    MetadataRestoreAnalysisResult result;
    // Set by a save that waits for the planner's read of Engine's library
    // (held where it is read in place): the comparison stops for it, told
    // apart from the page's own cancel.
    application::CancellationToken saveWaits;
    try {
        const auto readUnits = plannedUnitsForAllStickCatalogs(libraryPath.toStdString(), cancel);
        application::PhasedProgress progress(*reporter, "Reading this stick",
                                             readUnits ? *readUnits + static_cast<size_t>(stickTrackCount) : 0);
        const auto read = readAllStickCatalogs(libraryPath.toStdString(), progress, cancel);
        auto stickTracks = std::make_shared<const std::vector<domain::Track>>(filesOf(read.catalogs));
        result.stickTracks = stickTracks;
        result.from = from;
        for (const auto &name : read.failed) {
            result.catalogsUnreadable << QString::fromStdString(name);
        }
        MetadataStore store;
        if (store.analysisTablesFromNewerBuild()) {
            result.errorMessage = QString::fromUtf8(MetadataStore::NewerAnalysisTables);
            return result;
        }
        const auto sources = store.stickSourcesByTrackId();
        auto matched = domain::planMetadataRestore(*stickTracks, store.readAll(),
                                                   catalogsLastModified(libraryPath.toStdString()), true, sameGenre,
                                                   application::normalizedPathKey);
        infrastructure::local::AnalysisRestorePlanner planner(store, *stickTracks,
                                                              pathFromQString(libraryPath).parent_path(), from, saveWaits);
        result.sticks = store.analysisSticks();
        const auto cueOrigins = store.cueOrigins(from.only ? *from.only : from.stick, !from.only);
        const auto ownCueOrigins = from.only && *from.only != from.stick ? MetadataStore::CueOriginsBlocks{}
                                                                        : store.cueOrigins(from.stick);
        // Only this stick's choice when one stick alone is asked.
        const auto otherSticks = from.only ? MetadataStore::CueOriginsBlockLists{}
                                           : store.cueOriginsOfOtherSticks(from.stick);
        const auto namesOnStick = cueOriginsKeysOf(*stickTracks, libraryPath);
        progress.start("Comparing beat grids and waveforms", matched.size());
        for (std::size_t i = 0; i < matched.size(); ++i) {
            if (cancel.cancelled() || saveWaits.cancelled()) {
                result.cancelled = true;
                result.stoppedForSave = saveWaits.cancelled() && !cancel.cancelled();
                return result;
            }
            progress.tick(i);
            MetadataRestoreProposal &proposal = matched[i];
            proposal.leaveOutUnread(read.failed);
            std::int64_t rowId = 0;
            try {
                rowId = std::stoll(proposal.storedId);
            } catch (const std::exception &) {
                continue;
            }
            // Measured too against the cue points the same save leaves where
            // the track's cues go back with its grid (#453).
            const auto cuesAfter = proposal.cuesOffered ? std::optional(cuesAfterRestore(proposal)) : std::nullopt;
            proposal.analysis = planner.offerFor(proposal.stickTrack, rowId, cuesAfter ? &*cuesAfter : nullptr);
            if (proposal.analysis.kind != domain::RestoreAnalysisOffer::Kind::Nothing) {
                sayWhereFrom(proposal, sources);
                addCueOrigins(proposal, store, from.stick, cueOrigins, ownCueOrigins, namesOnStick, libraryPath,
                              otherSticks);
                proposal.cueFileGone = infrastructure::local::rowsWithoutCueFile(
                    proposal.stickTrack, pathFromQString(libraryPath).parent_path());
                proposal.keepNewerCuesElsewhere();
                proposal.offerCuesWhereLost();
                result.proposals.push_back(std::move(proposal));
            }
        }
        progress.finish();
    } catch (const application::OperationCancelled &) {
        result.cancelled = true;
        result.stoppedForSave = saveWaits.cancelled() && !cancel.cancelled();
    } catch (const std::exception &e) {
        result.errorMessage = userFacingReadError(QString::fromUtf8(e.what()));
    }
    return result;
}

// The grids of `proposals` measured again under the cue points the save
// leaves now (#453): after a pad answer, which decides where the cues go.
// On a background thread, as the comparison.
MetadataRestoreGridMeasure measureGridsAgain(QString libraryPath,
                                             std::shared_ptr<const std::vector<domain::Track>> stickTracks,
                                             MetadataStore::AnalysisFrom from,
                                             std::vector<MetadataRestoreProposal> proposals,
                                             application::CancellationToken cancel)
{
    MetadataRestoreGridMeasure result;
    MetadataStore store;
    infrastructure::local::AnalysisRestorePlanner planner(store, *stickTracks, pathFromQString(libraryPath).parent_path(),
                                                          from, cancel);
    for (const MetadataRestoreProposal &proposal : proposals) {
        cancel.throwIfCancelled();
        std::int64_t rowId = 0;
        try {
            rowId = std::stoll(proposal.storedId);
        } catch (const std::exception &) {
            continue;
        }
        const auto cuesAfter = proposal.cuesOffered ? std::optional(cuesAfterRestore(proposal)) : std::nullopt;
        const auto offer = planner.offerFor(proposal.stickTrack, rowId, cuesAfter ? &*cuesAfter : nullptr);
        // Only for the very grid the row offers: another record (the
        // backup or the stick changed since) is the next comparison's.
        const auto &was = proposal.analysis.parts;
        const bool same = offer.kind == proposal.analysis.kind && offer.parts.size() == was.size()
                          && std::equal(offer.parts.begin(), offer.parts.end(), was.begin(), [](const auto &a, const auto &b) {
                                 return a.library == b.library && a.recordId == b.recordId && a.contentSha == b.contentSha;
                             });
        if (same) {
            result.rows.push_back({proposal.storedId, proposal.stickTrack.filePath, proposal.answer,
                                   offer.gridOverCuesWithCues, offer.cuesOffBeatWithCues});
        }
    }
    return result;
}

// Runs entirely on a background thread -- no access to the controller.
MetadataRestoreTaskResult runScanTask(QString libraryPath, std::string stick, std::shared_ptr<QtProgressReporter> reporter,
                                       application::CancellationToken cancel)
{
    MetadataRestoreTaskResult result;
    result.libraryPath = libraryPath;
    try {
        // One bar (#58): the catalog reads the cache still has to make,
        // then the store read.
        const auto readUnits = plannedUnitsForAllStickCatalogs(libraryPath.toStdString(), cancel);
        application::PhasedProgress progress(*reporter, "Reading this stick", readUnits ? *readUnits + 1 : 0);
        const auto read = readAllStickCatalogs(libraryPath.toStdString(), progress, cancel);
        // Present but unreadable: their rows are missing from everything
        // below, and the page says which catalogs rather than looking
        // complete (#158).
        for (const auto &name : read.failed) {
            result.catalogsUnreadable << QString::fromStdString(name);
        }
        if (read.catalogs.present().empty()) {
            result.errorMessage = read.failed.empty()
                ? QStringLiteral("No rekordbox or Engine library was found on this stick.")
                : QStringLiteral("Nothing can be restored to this stick now: Seabass couldn't read %1. Close any other "
                                 "program that uses the stick, then open this page again. If that doesn't help, restore the "
                                 "stick from a backup, or export to it again, first.")
                      .arg(unreadLibraryNames({read.failed.begin(), read.failed.end()}));
            return result;
        }

        const auto stickTracks = filesOf(read.catalogs);
        result.stickTrackCount = static_cast<int>(stickTracks.size());

        progress.start("Reading the metadata store", 0);
        MetadataStore store;
        const auto storedTracks = store.readAll();
        // For display and for the stick picker only, and fetched here
        // rather than carried on domain::Track so nothing in the matching
        // or merging can reach for it.
        const auto stickSources = store.stickSourcesByTrackId();
        const auto cueOrigins = store.cueOrigins(stick, true);
        const auto ownCueOrigins = store.cueOrigins(stick);
        const auto otherSticks = store.cueOriginsOfOtherSticks(stick);
        const auto namesOnStick = cueOriginsKeysOf(stickTracks, libraryPath);
        for (const auto &[trackId, source] : stickSources) {
            if (!source.stickLabel.empty() && !source.libraryId.empty()) {
                result.recordedIdsByLabel[source.stickLabel].insert(source.libraryId);
            }
        }
        // A row from before the id was recorded has the name as it was
        // then, on Linux with "_" for a space (#660). The stick's newer
        // rows have its real name.
        std::set<std::string> withoutId;
        for (const auto &[trackId, source] : stickSources) {
            if (!source.stickLabel.empty() && source.libraryId.empty()) {
                withoutId.insert(source.stickLabel);
            }
        }
        domain::addIdsOfRenamed(result.recordedIdsByLabel, withoutId, [](const std::string &old, const std::string &name) {
            return infrastructure::media::recordedLabelMayBe(old, name);
        });
        progress.finish();
        result.storedTrackCount = static_cast<int>(storedTracks.size());

        if (cancel.cancelled()) {
            result.cancelled = true;
            return result;
        }

        // When this stick's catalogs were last written. The merge rule
        // consults it only where nothing else separates two copies, but
        // where it does the answer turns on it, so it is read from the
        // files rather than assumed.
        result.proposals =
            domain::planMetadataRestore(stickTracks, storedTracks, catalogsLastModified(libraryPath.toStdString()), false, sameGenre,
                                        application::normalizedPathKey);

        // Tracks whose cues genuinely differ from the stored ones,
        // whichever side the rule then chose. How many of those the stick
        // kept is not counted here: the page says it of the pickers'
        // selection, so refreshScope() counts it over the scope.
        for (auto &proposal : result.proposals) {
            // The plan saw only the libraries that read (#661).
            proposal.leaveOutUnread(read.failed);
            if (proposal.cuesConflict) {
                result.conflictCount++;
            }
            sayWhereFrom(proposal, stickSources);
            if (proposal.cuesOffered) {
                addCueOrigins(proposal, store, stick, cueOrigins, ownCueOrigins, namesOnStick, libraryPath, otherSticks);
                proposal.cueFileGone = infrastructure::local::rowsWithoutCueFile(
                    proposal.stickTrack, pathFromQString(libraryPath).parent_path());
                proposal.keepNewerCuesElsewhere();
            }
        }
        // Nothing left to offer where rekordbox's other library has cues, or
        // OneLibrary could not be read.
        std::erase_if(result.proposals, [](const auto &proposal) { return !proposal.offersAnything(); });
    } catch (const application::OperationCancelled &) {
        result.cancelled = true;
    } catch (const std::exception &e) {
        result.errorMessage = userFacingReadError(QString::fromUtf8(e.what()));
    }
    return result;
}

// What Select All says of the tracks it left: `replacing` for something the
// stick has now, `unread` for a cue list that could not be read. Beside those,
// what is always chosen on the row, which alone is not worth a message: the
// page says it all along.
QString leftOutText(int replacing, int unread, int padTracks, int gridTracks)
{
    const int left = replacing + unread;
    QString text;
    if (replacing > 0 && unread > 0) {
        text = QStringLiteral("%1 tracks were left as they are: %2 because restoring would replace cues, their names, a "
                              "rating or a comment the stick has now, and %3 because the backup's cues would replace a cue list "
                              "that could not be read. Tick them by hand to restore them.")
                   .arg(left).arg(replacing).arg(unread);
    } else if (replacing > 0) {
        text = left == 1 ? QStringLiteral("1 track was left as it is: restoring it would replace cues, their names, a "
                                          "rating or a comment the stick has now. Tick it by hand to restore it.")
                         : QStringLiteral("%1 tracks were left as they are: restoring them would replace cues, their names, "
                                          "ratings or comments the stick has now. Tick them by hand to restore them.")
                               .arg(left);
    } else {
        text = left == 1 ? QStringLiteral("1 track was left as it is: it has a cue list on the stick that "
                                          "could not be read, and the backup's cues would replace it. Tick it "
                                          "by hand to restore it.")
                         : QStringLiteral("%1 tracks were left as they are: each has a cue list on the stick "
                                          "that could not be read, and the backup's cues would replace it. "
                                          "Tick them by hand to restore them.")
                               .arg(left);
    }
    QStringList choices;
    if (padTracks > 0) {
        choices << QStringLiteral("the pads of ") + metadataCounted(padTracks, "track");
    }
    if (gridTracks > 0) {
        choices << QStringLiteral("the beat %1 of ").arg(gridTracks == 1 ? QStringLiteral("grid") : QStringLiteral("grids"))
                       + metadataCounted(gridTracks, "track");
    }
    return choices.isEmpty() ? text
                             : text + QStringLiteral(" Still for you to choose: ") + metadataSpokenList(choices) + QLatin1Char('.');
}

// And of those it left because a library could not be read (#661).
QString unreadLibraryLeftText(int tracks, const std::set<std::string> &unread)
{
    const QString names = unreadLibraryNames(unread);
    return tracks == 1 ? QStringLiteral("1 track was left as it is: Seabass couldn't read %1, so it can't tell whether "
                                        "something newer is there. Tick it by hand to restore it anyway.")
                             .arg(names)
                       : QStringLiteral("%1 tracks were left as they are: Seabass couldn't read %2, so it can't tell "
                                        "whether something newer is there. Tick them by hand to restore them anyway.")
                             .arg(QString::number(tracks), names);
}

}  // namespace

// ---- controller -----------------------------------------------------

class MetadataRestoreController::AnalysisBatch
{
public:
    explicit AnalysisBatch(MetadataRestoreController &controller) : m_controller(controller)
    {
        m_controller.m_analysisBatchDepth++;
    }
    ~AnalysisBatch()
    {
        if (--m_controller.m_analysisBatchDepth == 0 && std::exchange(m_controller.m_analysisPending, false)) {
            emit m_controller.analysisChanged();
        }
    }
    AnalysisBatch(const AnalysisBatch &) = delete;
    AnalysisBatch &operator=(const AnalysisBatch &) = delete;

private:
    MetadataRestoreController &m_controller;
};

void MetadataRestoreController::noteAnalysisChanged()
{
    if (m_analysisBatchDepth > 0) {
        m_analysisPending = true;
        return;
    }
    emit analysisChanged();
}

MetadataRestoreController::MetadataRestoreController(QObject *parent) : QObject(parent)
{
}

MetadataRestoreController::~MetadataRestoreController()
{
    // m_scan cancels its read and lets it go.
}

bool MetadataRestoreController::writing() const
{
    return m_session && m_session->state() == QStringLiteral("writing");
}

void MetadataRestoreController::scan(const QString &libraryPath)
{
    // The same stick again is answered by the read already under way;
    // another supersedes it (AsyncRequest).
    if (m_scan.busy() && m_scan.key() == libraryPath) {
        return;
    }
    m_analyses.cancel();
    m_chooseAnalysesAfterScan = false;
    m_libraryPath = libraryPath;
    setErrorMessage({});
    m_catalogsUnreadable.clear();
    setProgress(0, 0);
    setCurrentPhase(QStringLiteral("Reading this stick"));
    auto reporter = makeReporter(m_scan.speaksForNext());
    m_scan.start(
        libraryPath, stickRootOf(libraryPath),
        [libraryPath, stick = thisStick(), reporter](application::CancellationToken cancel) {
            return runScanTask(libraryPath, stick, reporter, cancel);
        },
        {
            [this](MetadataRestoreTaskResult &&result) { onScanFinished(std::move(result)); },
            [this](const QString &message) {
                setCurrentPhase({});
                m_chooseAnalysesAfterScan = false;
                noteAnalysisChanged();
                setErrorMessage(message);
            },
            [this]() {
                setCurrentPhase({});
                m_chooseAnalysesAfterScan = false;
                noteAnalysisChanged();
            },
        });
}

void MetadataRestoreController::cancelScan()
{
    m_scan.cancel();
    m_analyses.cancel();
}

void MetadataRestoreController::onScanFinished(MetadataRestoreTaskResult &&result)
{
    setCurrentPhase({});
    const bool choose = std::exchange(m_chooseAnalysesAfterScan, false);
    if (!result.errorMessage.isEmpty()) {
        setErrorMessage(result.errorMessage);
        noteAnalysisChanged();
        return;
    }
    if (result.cancelled) {
        noteAnalysisChanged();
        return;
    }
    applyScanResult(std::move(result));
    if (choose && !busy() && !writing()) {
        compareAnalyses();
    }
}

void MetadataRestoreController::applyScanResult(MetadataRestoreTaskResult result)
{
    if (!result.libraryPath.isEmpty()) {
        m_libraryPath = result.libraryPath;
    }
    // A scan that found something supersedes one that failed before it.
    setErrorMessage({});
    // What the last scan could not read, so the page can say which
    // catalog's rows are missing from the proposals below (#158).
    m_catalogsUnreadable = std::move(result.catalogsUnreadable);
    // A list made anew starts without them, as the page does.
    m_analysisSticks.clear();
    m_analysisStickIndex = 0;
    m_analysesChosen = false;
    m_analysesRefused.clear();
    m_analysesRefusedCount = 0;
    m_analysisCatalogsUnreadable.clear();
    m_recordedIdsByLabel = result.recordedIdsByLabel;
    // Once, over the whole set: which stick an unstamped row belongs to
    // depends on every stick the store recorded under its label.
    domain::resolveRestoreSources(result.proposals, result.recordedIdsByLabel);
    m_model.setAnalysesCompared(false);
    m_offers++;
    m_measureAgain.clear();
    m_gridMeasure.cancel();
    m_model.setProposals(std::move(result.proposals));
    m_stickTrackCount = result.stickTrackCount;
    m_storedTrackCount = result.storedTrackCount;
    m_conflictCount = result.conflictCount;
    m_hasScanned = true;
    // A scope picked before this scan keeps applying when what it names
    // is still there, and falls back to everything when it is not: a
    // playlist this stick no longer has would otherwise narrow the list
    // to nothing with no picker entry to explain why.
    domain::MetadataRestoreScope scope = m_model.scope();
    const auto &proposals = m_model.proposals();
    if (!scope.sourceKey.empty()
        && std::none_of(proposals.begin(), proposals.end(), [&scope](const MetadataRestoreProposal &proposal) {
               return domain::restoreSourceKey(proposal) == scope.sourceKey;
           })) {
        scope.sourceKey.clear();
    }
    if (!scope.playlist.empty() && domain::restorePlaylistCounts(proposals, scope.sourceKey).count(scope.playlist) == 0) {
        scope.playlist.clear();
    }
    m_model.setScope(scope);
    refreshScope();
    emit analysisChanged();
}

void MetadataRestoreController::refreshScope()
{
    const auto &proposals = m_model.proposals();
    const auto &scope = m_model.scope();

    m_sourceSticks.clear();
    const auto sources = domain::restoreSources(proposals);
    for (const auto &source : sources) {
        QVariantMap entry;
        entry[QStringLiteral("key")] = QString::fromStdString(source.key);
        entry[QStringLiteral("label")] = QString::fromStdString(source.label);
        entry[QStringLiteral("count")] = source.proposalCount;
        entry[QStringLiteral("idNotRecorded")] = source.idNotRecorded;
        m_sourceSticks << entry;
    }

    m_sourceProposalCount = 0;
    const domain::MetadataRestoreScope wholeSource{scope.sourceKey, {}};
    for (const auto &proposal : proposals) {
        if (domain::proposalInRestoreScope(proposal, wholeSource)) {
            m_sourceProposalCount++;
        }
    }

    m_playlistNames.clear();
    m_playlistTrackCounts.clear();
    auto playlists = domain::restorePlaylistCounts(proposals, scope.sourceKey);
    // The picked playlist stays listed after a restore has emptied it,
    // at 0, so the picker still shows what the list is narrowed to.
    if (!scope.playlist.empty()) {
        playlists.emplace(scope.playlist, 0);
    }
    for (const auto &[name, count] : playlists) {
        m_playlistNames << QString::fromStdString(name);
        m_playlistTrackCounts.insert(QString::fromStdString(name), count);
    }

    // Counted over the scope, like everything else the page says about
    // the restore: a warning about comments that cannot go back is about
    // this restore, and a track outside the scope is not in it.
    m_conflictsLeftAlone = 0;
    m_padQuestions = 0;
    m_commentsRekordboxCannotTake = 0;
    for (const auto &proposal : proposals) {
        if (!domain::proposalInRestoreScope(proposal, scope)) {
            continue;
        }
        if (proposal.cuesConflict && !proposal.cuesOffered) {
            m_conflictsLeftAlone++;
        }
        if (proposal.padsOpen()) {
            m_padQuestions++;
        }
        // A comment can only be written where a format can grow one, and
        // export.pdb cannot (tests/pdb_rating_write_test.cpp). A track
        // that rekordbox alone catalogues therefore gets its rating back
        // and not its comment, and the page has to say so.
        if (!proposal.commentOffered) {
            continue;
        }
        // "No row anywhere but rekordbox", and a track with no catalog
        // rows at all is not that: collapseCatalogRows() leaves the list
        // empty for a row with no file path and for an Engine streaming
        // track, and counting those would have the banner warn about
        // DeviceLibrary on a stick that may carry no rekordbox catalog.
        if (proposal.stickTrack.catalogRows.empty()) {
            continue;
        }
        bool elsewhere = false;
        for (const auto &row : proposal.stickTrack.catalogRows) {
            if (row.format != "rekordbox") {
                elsewhere = true;
            }
        }
        if (!elsewhere) {
            m_commentsRekordboxCannotTake++;
        }
    }
}

void MetadataRestoreController::setSourceStick(const QString &key)
{
    domain::MetadataRestoreScope scope = m_model.scope();
    scope.sourceKey = key.toStdString();
    // A playlist belongs to the stick it was picked under only as far as
    // that stick's proposals are in it; one the new stick has nothing in
    // would narrow its list to nothing.
    if (!scope.playlist.empty()
        && domain::restorePlaylistCounts(m_model.proposals(), scope.sourceKey).count(scope.playlist) == 0) {
        scope.playlist.clear();
    }
    applyScope(std::move(scope));
}

void MetadataRestoreController::setPlaylist(const QString &name)
{
    domain::MetadataRestoreScope scope = m_model.scope();
    scope.playlist = name.toStdString();
    applyScope(std::move(scope));
}

void MetadataRestoreController::applyScope(domain::MetadataRestoreScope scope)
{
    const auto &current = m_model.scope();
    if (scope.sourceKey == current.sourceKey && scope.playlist == current.playlist) {
        return;
    }
    AnalysisBatch batch(*this);
    m_model.setScope(std::move(scope));
    // What the new scope leaves out is not part of this restore any
    // more, so it comes off the save rather than being written by it
    // out of sight.
    const auto outside = m_model.stagedOutsideScope();
    unstageIndices(outside);
    refreshScope();
    noteAnalysisChanged();
    if (!outside.empty()) {
        const int n = static_cast<int>(outside.size());
        emit actionNotice(n == 1 ? QStringLiteral("1 staged track is outside this selection and was unstaged.")
                                 : QStringLiteral("%1 staged tracks are outside this selection and were unstaged.")
                                       .arg(n));
    }
}

void MetadataRestoreController::setAnalysesChosen(bool chosen)
{
    if (chosen == m_analysesChosen || writing()) {
        return;
    }
    if (!chosen) {
        m_chooseAnalysesAfterScan = false;
        m_analysesChosen = false;
        m_analyses.cancel();
        clearAnalysisOffers();
        return;
    }
    if (m_scan.busy() && m_hasScanned) {
        m_chooseAnalysesAfterScan = true;
        noteAnalysisChanged();
        return;
    }
    if (busy() || !m_hasScanned) {
        return;
    }
    compareAnalyses();
}

void MetadataRestoreController::setAnalysisStickIndex(int index)
{
    if (index == m_analysisStickIndex || index < 0 || index > static_cast<int>(m_analysisSticks.size())
        || !m_analysesChosen || busy() || writing()) {
        return;
    }
    // What was ticked is of the other choice.
    clearAnalysisOffers();
    m_analysisStickIndex = index;
    compareAnalyses();
}

QStringList MetadataRestoreController::analysisSticks() const
{
    QStringList names{QStringLiteral("This stick, then the newest")};
    std::map<std::string, int> labels;
    for (const auto &stick : m_analysisSticks) {
        labels[stick.label]++;
    }
    for (const auto &stick : m_analysisSticks) {
        QString name = stick.key.empty()     ? QStringLiteral("Earlier backups")
                       : stick.label.empty() ? QStringLiteral("A stick with no name")
                                             : QString::fromStdString(stick.label);
        if (stick.key == m_thisStick) {
            name += QStringLiteral(" (this stick)");
        } else if (!stick.key.empty() && labels[stick.label] > 1) {
            // Two sticks of one name: told apart by when they were backed up.
            name += QStringLiteral(" (%1)").arg(QString::fromStdString(stick.lastSeen.substr(0, 10)));
        }
        names << name;
    }
    return names;
}

std::string MetadataRestoreController::thisStick() const
{
    return MetadataStore::stickKeyOf(EditSessionRegistry::instance()->libraryIdForPath(m_libraryPath).toStdString(),
                                     pathFromQString(m_libraryPath).parent_path());
}

void MetadataRestoreController::compareAnalyses()
{
    m_thisStick = thisStick();
    MetadataStore::AnalysisFrom from{m_thisStick, std::nullopt};
    if (m_analysisStickIndex > 0) {
        from.only = m_analysisSticks[static_cast<std::size_t>(m_analysisStickIndex) - 1].key;
    }
    m_analysesChosen = true;
    setErrorMessage({});
    setProgress(0, 0);
    setCurrentPhase(QStringLiteral("Comparing beat grids and waveforms"));
    noteAnalysisChanged();
    auto reporter = makeReporter(m_analyses.speaksForNext());
    const auto giveUp = [this](const QString &message) {
        setCurrentPhase({});
        m_analysesChosen = false;
        noteAnalysisChanged();
        setErrorMessage(message);
    };
    m_analyses.start(
        m_libraryPath, stickRootOf(m_libraryPath),
        [libraryPath = m_libraryPath, count = m_stickTrackCount, from, reporter](application::CancellationToken cancel) {
            return runAnalysisTask(libraryPath, count, from, reporter, cancel);
        },
        {
            [this, giveUp](MetadataRestoreAnalysisResult &&result) {
                if (result.cancelled && result.stoppedForSave) {
                    giveUp(QString::fromUtf8(ComparingStoppedForSave));
                    return;
                }
                if (result.cancelled || !result.errorMessage.isEmpty()) {
                    giveUp(result.errorMessage);
                    return;
                }
                setCurrentPhase({});
                applyAnalysisResult(std::move(result));
            },
            giveUp,
            [giveUp]() { giveUp({}); },
        });
}

void MetadataRestoreController::applyAnalysisResult(MetadataRestoreAnalysisResult result)
{
    using Kind = domain::RestoreAnalysisOffer::Kind;
    AnalysisBatch batch(*this);
    m_analysesChosen = true;
    // The one picked stays picked, wherever it is in the list now.
    if (m_analysisStickIndex > 0) {
        const std::string picked = m_analysisSticks[static_cast<std::size_t>(m_analysisStickIndex) - 1].key;
        const auto at = std::find_if(result.sticks.begin(), result.sticks.end(),
                                     [&](const auto &stick) { return stick.key == picked; });
        if (at == result.sticks.end()) {
            result.sticks.push_back(m_analysisSticks[static_cast<std::size_t>(m_analysisStickIndex) - 1]);
            m_analysisStickIndex = static_cast<int>(result.sticks.size());
        } else {
            m_analysisStickIndex = static_cast<int>(at - result.sticks.begin()) + 1;
        }
    }
    m_analysisSticks = std::move(result.sticks);
    m_analysisTracks = std::move(result.stickTracks);
    m_analysisFrom = std::move(result.from);
    // One the list could not read either is named already.
    m_analysisCatalogsUnreadable = std::move(result.catalogsUnreadable);
    m_analysisCatalogsUnreadable.removeIf([this](const QString &name) { return m_catalogsUnreadable.contains(name); });
    m_offers++;
    m_measureAgain.clear();
    m_gridMeasure.cancel();
    std::map<std::string, int> refusals;
    m_analysesRefusedCount = 0;
    for (const auto &proposal : result.proposals) {
        if (proposal.analysis.kind == Kind::Refused) {
            refusals[proposal.analysis.refusal]++;
            m_analysesRefusedCount++;
        }
    }
    m_analysesRefused.clear();
    for (const auto &[why, count] : refusals) {
        m_analysesRefused << QStringLiteral("%1: %2.")
                                 .arg(count == 1 ? QStringLiteral("1 track") : QStringLiteral("%1 tracks").arg(count),
                                      QString::fromStdString(why));
    }
    domain::resolveRestoreSources(result.proposals, m_recordedIdsByLabel);
    m_model.setAnalysesCompared(true);
    m_model.setAnalysisOffers(std::move(result.proposals));
    refreshScope();
    // What the stick has lost is ticked; another grid there is the DJ's
    // to decide about, track by track.
    std::vector<Wanted> gaps;
    for (int index = 0; index < m_model.totalCount(); ++index) {
        if (m_model.inScope(index) && m_model.proposals()[static_cast<std::size_t>(index)].analysis.kind == Kind::FillsAGap) {
            gaps.push_back({index, m_model.isMetadataStaged(index), true});
        }
    }
    stageAs(gaps, static_cast<int>(gaps.size()));
    noteAnalysisChanged();
}

void MetadataRestoreController::clearAnalysisOffers()
{
    AnalysisBatch batch(*this);
    std::vector<Wanted> without;
    for (int index = 0; index < m_model.totalCount(); ++index) {
        if (m_model.isAnalysisStaged(index)) {
            without.push_back({index, m_model.isMetadataStaged(index), false});
        }
    }
    stageAs(without, static_cast<int>(without.size()));
    m_offers++;
    m_measureAgain.clear();
    m_gridMeasure.cancel();
    m_analysisTracks.reset();
    m_model.setAnalysesCompared(false);
    m_model.setAnalysisOffers({});
    m_analysesRefused.clear();
    m_analysesRefusedCount = 0;
    m_analysisCatalogsUnreadable.clear();
    refreshScope();
    noteAnalysisChanged();
}

QVariantMap MetadataRestoreController::waveformSourceAt(int row) const
{
    const int index = m_model.sourceIndexOfRow(row);
    if (index < 0) {
        return {};
    }
    return metadataWaveformSource(m_model.proposals()[static_cast<std::size_t>(index)].stickTrack, m_libraryPath);
}

void MetadataRestoreController::attachSession()
{
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(m_libraryPath));
    if (session == m_session) {
        return;
    }
    if (m_session) {
        disconnect(m_session, nullptr, this, nullptr);
        m_model.clearChangedSinceChosen();  // another stick's
    }
    m_session = session;
    // The session may have a save to undo already, one kept from a page
    // since left (#79): its own canUndoChanged went before this listened.
    emit canUndoChanged();
    if (!m_session) {
        return;
    }
    // A save ends with changeApplied per landed change, then pendingChanged,
    // then stateChanged (the page's writingChanged), then saveFinished.
    // The landed rows are taken at the first of those that follows the
    // burst, before anything the page reads on them, so stagedCount is
    // already right when writing ends. Connected ahead of writingChanged
    // for that reason; taking an empty set is a no-op, so the later ones
    // (and every pendingChanged while staging) cost nothing.
    connect(m_session, &LibraryEditSession::pendingChanged, this, &MetadataRestoreController::takeAppliedChanges);
    connect(m_session, &LibraryEditSession::stateChanged, this, &MetadataRestoreController::takeAppliedChanges);
    connect(m_session, &LibraryEditSession::stateChanged, this, &MetadataRestoreController::writingChanged);
    connect(m_session, &LibraryEditSession::canUndoChanged, this, &MetadataRestoreController::canUndoChanged);
    // A save emits changeApplied once per landed change, back to back,
    // and then saveFinished. Each one is only noted here; the list is
    // brought up to date once, when the burst is over. Done per change,
    // each of them reset the list and recounted the whole scope, and a
    // save of fourteen hundred changes was quadratic on the UI thread.
    connect(m_session, &LibraryEditSession::changeApplied, this, [this](const QString &changeId) {
        m_appliedChanges.insert(changeId);
        // The end-of-save signals always follow, and take them. Queued as well, so
        // a burst that arrived without one is still not left pending.
        if (!m_takeAppliedQueued) {
            m_takeAppliedQueued = true;
            QMetaObject::invokeMethod(this, &MetadataRestoreController::takeAppliedChanges, Qt::QueuedConnection);
        }
    });
    connect(m_session, &LibraryEditSession::saveFinished, this, &MetadataRestoreController::takeAppliedChanges);
}

void MetadataRestoreController::takeAppliedChanges()
{
    m_takeAppliedQueued = false;
    if (m_appliedChanges.isEmpty()) {
        return;
    }
    const QSet<QString> applied = std::exchange(m_appliedChanges, {});
    // Applied and not written (ChangeOutcome::skip): no longer pending, and
    // still to offer.
    const QStringList skippedIds = m_session ? m_session->lastSkippedIds() : QStringList();
    const QSet<QString> skipped(skippedIds.begin(), skippedIds.end());
    // Of those, the ones that had changed on the stick since they were
    // chosen: Select All does not take them again (#425).
    const QStringList changedIds = m_session ? m_session->lastChangedSinceStagedIds() : QStringList();
    // A proposal disappears once every change it staged has landed: the
    // stick now has what the store had, so there is nothing left to
    // offer it. One that landed only in part keeps what is still to go.
    std::vector<int> landed;
    for (int index = 0; index < m_model.totalCount(); ++index) {
        QStringList changes = m_model.stagedChanges(index);
        const auto before = changes.size();
        if (before == 0) {
            continue;
        }
        bool metadataSkipped = false;
        bool analysisSkipped = false;
        if (std::any_of(changes.begin(), changes.end(), [&](const QString &changeId) {
                return applied.contains(changeId) && changedIds.contains(changeId);
            })) {
            m_model.markChangedSinceChosen(index);
        }
        changes.removeIf([&](const QString &changeId) {
            if (!applied.contains(changeId)) {
                return false;
            }
            if (skipped.contains(changeId)) {
                (RestoreProposalListModel::isAnalysisChange(changeId) ? analysisSkipped : metadataSkipped) = true;
            }
            return true;
        });
        if (changes.size() == before) {
            continue;
        }
        m_readAgainWhenSaved = true;
        const bool hadMetadata = m_model.isMetadataStaged(index);
        const bool hadAnalysis = m_model.isAnalysisStaged(index);
        m_model.setStagedChanges(index, changes);
        // Each half that landed whole is done with; the row stays while
        // the other has something to offer.
        m_model.landed(index, hadMetadata && !metadataSkipped && !m_model.isMetadataStaged(index),
                       hadAnalysis && !analysisSkipped && !m_model.isAnalysisStaged(index));
        const MetadataRestoreProposal &proposal = m_model.proposals()[static_cast<std::size_t>(index)];
        if (changes.isEmpty() && !proposal.offersAnything() && !proposal.analysis.offered()) {
            landed.push_back(index);
        }
    }
    m_model.removeAll(std::move(landed));
    refreshScope();
    noteAnalysisChanged();
    // After a save of this page the stick is read again, once nothing of
    // the page waits for a save (#424). A track left alone, its cues,
    // rating or comment changed on the stick since the page read them, is
    // offered again from what the stick holds now; and a row of the same
    // track in the other format, which this save may have written through
    // the OneLibrary mirror, is not staged later from what it read before.
    if (m_readAgainWhenSaved && m_model.stagedCount() == 0 && !m_libraryPath.isEmpty()) {
        m_readAgainWhenSaved = false;
        // The beat grids and waveforms chosen stay chosen across it.
        const bool chosen = m_analysesChosen;
        scan(m_libraryPath);
        m_chooseAnalysesAfterScan = chosen && m_scan.busy();
    }
}

void MetadataRestoreController::search(const QString &text)
{
    m_model.setFilter(text);
    emit analysisChanged();
}

void MetadataRestoreController::stage(int row)
{
    const int index = m_model.sourceIndexOfRow(row);
    if (index >= 0) {
        stageIndex(index);
    }
}

void MetadataRestoreController::stageIndex(int index)
{
    // One track staged on its own is one track's worth of writing, and
    // saying otherwise is not the safe direction.
    //
    // The obvious-looking alternative -- hint the whole list, since the
    // session is built by whichever change applies first and a running
    // total is always 1 there -- makes the wrong trade for SQLite. A
    // hint of 400 for a single staged Engine track has the save copy the
    // entire m.db to scratch and durably copy it back for one row
    // update, and a whole-file replace can lose the database in a way a
    // page-level write cannot. Staging four hundred tracks one at a time
    // therefore does not earn the scratch copy. Staging a selection,
    // which is how that is actually done, passes the real count and does.
    // Cues that can go nowhere without the beat grid and waveforms bring
    // them along where they fill a gap; a replace is the DJ's to tick.
    const MetadataRestoreProposal &proposal = m_model.proposals()[static_cast<std::size_t>(index)];
    const bool ticked = m_model.isAnalysisStaged(index);
    if (!proposal.ticksMetadata()) {
        stageAs({{index, false, true}}, 1);
    } else if (proposal.metadataCanBeTicked(ticked)) {
        stageAs({{index, true, proposal.analysisComesAlong(ticked)}}, 1);
    }
}

void MetadataRestoreController::unstage(int row)
{
    const int index = m_model.sourceIndexOfRow(row);
    if (index < 0) {
        return;
    }
    const bool metadata = m_model.proposals()[static_cast<std::size_t>(index)].ticksMetadata();
    stageAs({{index, false, metadata && m_model.isAnalysisStaged(index)}}, 1);
}

void MetadataRestoreController::answerPads(int row, bool engine)
{
    const int index = m_model.sourceIndexOfRow(row);
    if (index < 0 || writing()) {
        return;
    }
    // As it was before the answer, for the row staged again once measured.
    const bool analysisTicked = m_model.isAnalysisStaged(index);
    // The answer to the grid over cue points was for the cue points the
    // answer before left: the row asks again once measured, and a save in
    // between never takes the old answer (an answer to "cannot be told"
    // would cover any number of cue points off the beat).
    m_model.setGridOverCuesAnswered(index, false);
    // Off first: what is staged was made with the answer before.
    stageAs({{index, false, m_model.isAnalysisStaged(index)}}, 1);
    if (m_model.isMetadataStaged(index)) {
        return;
    }
    using Answer = MetadataRestoreProposal::PadAnswer;
    const Answer answer = engine ? Answer::Engine : Answer::Rekordbox;
    // The chosen side again takes the answer back.
    const bool same = m_model.proposals()[static_cast<std::size_t>(index)].answer == answer;
    m_model.setPadAnswer(index, same ? Answer::Open : answer);
    if (!same) {
        stageIndex(index);
    }
    // The answer moves the cues the grid was measured under: measured
    // again, off this thread, and the row asks again with what it finds.
    const auto &proposal = m_model.proposals()[static_cast<std::size_t>(index)];
    if (proposal.analysis.offered() && proposal.cuesOffered) {
        m_measureAgain[{proposal.storedId, proposal.stickTrack.filePath}] = {m_model.stagedChanges(index), analysisTicked};
        measureGridAgain(index);
    }
    refreshScope();
    emit analysisChanged();
}

std::shared_ptr<PendingChange> MetadataRestoreController::stagedChangeForTesting(const QString &id) const
{
    if (!m_session) {
        return nullptr;
    }
    for (const auto &change : m_session->pendingChanges()) {
        if (change->id() == id) {
            return change;
        }
    }
    return nullptr;
}

void MetadataRestoreController::measureGridAgain(int index)
{
    if (!m_gridMeasurer && !m_analysisTracks) {
        return;
    }
    // Every row still waiting, so a request that supersedes another leaves
    // none of them unmeasured.
    std::vector<MetadataRestoreProposal> rows;
    for (int i = 0; i < m_model.totalCount(); ++i) {
        const auto &proposal = m_model.proposals()[static_cast<std::size_t>(i)];
        if (i == index || m_measureAgain.count({proposal.storedId, proposal.stickTrack.filePath}) > 0) {
            rows.push_back(proposal);
        }
    }
    MetadataRestoreGridMeasurer measure = m_gridMeasurer;
    if (!measure) {
        measure = [libraryPath = m_libraryPath, tracks = m_analysisTracks, from = m_analysisFrom](
                      std::vector<MetadataRestoreProposal> proposals, application::CancellationToken cancel) {
            return measureGridsAgain(libraryPath, tracks, from, std::move(proposals), cancel);
        };
    }
    const std::uint64_t offers = m_offers;
    // A key of its own each time: the rows' answers are what is new.
    static std::uint64_t requests = 0;
    m_gridMeasure.restart(
        QStringLiteral("grids-again-%1").arg(++requests), stickRootOf(m_libraryPath),
        [measure, rows = std::move(rows), offers](application::CancellationToken cancel) {
            auto result = measure(rows, cancel);
            result.offers = offers;
            return result;
        },
        {
            [this](MetadataRestoreGridMeasure &&result) { applyGridMeasure(std::move(result)); },
            // Not measured: the row keeps what the comparison found, and
            // the save measures again in any case.
            [](const QString &) {},
            []() {},
        });
}

void MetadataRestoreController::applyGridMeasure(MetadataRestoreGridMeasure &&result)
{
    if (result.offers != m_offers) {
        return;
    }
    AnalysisBatch batch(*this);
    for (const auto &row : result.rows) {
        int index = -1;
        for (int i = 0; i < m_model.totalCount() && index < 0; ++i) {
            const auto &proposal = m_model.proposals()[static_cast<std::size_t>(i)];
            if (proposal.storedId == row.storedId && proposal.stickTrack.filePath == row.filePath) {
                index = i;
            }
        }
        if (index < 0) {
            continue;
        }
        const auto waiting = m_measureAgain.find({row.storedId, row.filePath});
        // Answered otherwise since: that answer's own measure is coming.
        if (m_model.proposals()[static_cast<std::size_t>(index)].answer != row.answer) {
            continue;
        }
        m_model.setGridOverCuesWithCues(index, row.withCues, row.cuesOffBeatWithCues);
        if (waiting != m_measureAgain.end()) {
            const MeasureAgain again = waiting->second;
            m_measureAgain.erase(waiting);
            // Nothing changed the row since the answer staged it: staged
            // again as the answer would have with this finding.
            if (!writing() && m_model.stagedChanges(index) == again.stagedByAnswer) {
                stageAs({{index, false, again.analysisTicked}}, 1);
                if (row.answer != MetadataRestoreProposal::PadAnswer::Open) {
                    stageIndex(index);
                }
            }
        }
        askGridAgain(index);
    }
    refreshScope();
    noteAnalysisChanged();
}

void MetadataRestoreController::askGridAgain(int index)
{
    if (writing()) {
        return;
    }
    const auto &proposal = m_model.proposals()[static_cast<std::size_t>(index)];
    const bool metadata = m_model.isMetadataStaged(index);
    const bool cuesToo = metadata && proposal.cuesOffered;
    if (proposal.analysis.gridOverCuesAnswered && !proposal.analysis.answerHolds(cuesToo)) {
        m_model.setGridOverCuesAnswered(index, false);
    }
    if (m_model.isAnalysisStaged(index) && proposal.analysis.leftOverCues(cuesToo)) {
        stageAs({{index, metadata, false}}, 1);
    }
}

void MetadataRestoreController::restoreGridAnyway(int row, bool anyway)
{
    const int index = m_model.sourceIndexOfRow(row);
    if (index < 0 || writing()) {
        return;
    }
    const auto &proposal = m_model.proposals()[static_cast<std::size_t>(index)];
    const auto &offer = proposal.analysis;
    if (!offer.offered()
        || offer.overCues(m_model.isMetadataStaged(index) && proposal.cuesOffered)
               == domain::RestoreAnalysisOffer::OverCues::GoesIn) {
        return;
    }
    // Off first: what is staged was made with the answer before.
    stageAs({{index, m_model.isMetadataStaged(index), false}}, 1);
    m_model.setGridOverCuesAnswered(index, anyway);
    if (anyway) {
        stageAs({{index, m_model.isMetadataStaged(index), true}}, 1);
    }
    refreshScope();
    emit analysisChanged();
}

void MetadataRestoreController::stageAnalysis(int row)
{
    const int index = m_model.sourceIndexOfRow(row);
    if (index >= 0) {
        stageAs({{index, m_model.isMetadataStaged(index), true}}, 1);
    }
}

void MetadataRestoreController::unstageAnalysis(int row)
{
    const int index = m_model.sourceIndexOfRow(row);
    if (index >= 0) {
        stageAs({{index, m_model.isMetadataStaged(index), false}}, 1);
    }
}


std::vector<std::unique_ptr<PendingChange>> MetadataRestoreController::changesFor(const Wanted &wanted,
                                                                                  int itemCountHint) const
{
    std::vector<std::unique_ptr<PendingChange>> changes;
    const auto &proposals = m_model.proposals();
    // Only what the stick and playlist pickers include. Every caller
    // passes an in-scope index today; this is what keeps the next one
    // from staging a track the page says it is not restoring.
    if (wanted.index < 0 || static_cast<std::size_t>(wanted.index) >= proposals.size() || !m_model.inScope(wanted.index)) {
        return changes;
    }
    const MetadataRestoreProposal &proposal = proposals[static_cast<std::size_t>(wanted.index)];
    // A grid that would go over cue points set on today's grid goes only
    // where the person answered "Restore the grid anyway" on its row
    // (#453): nothing else stages it, Select All included.
    // Measured against the cue points the save leaves: the backup's where
    // its cues are wanted too, else the stick's.
    const bool cuesToo = wanted.metadata && proposal.cuesOffered;
    const bool withAnalysis = wanted.analysis && proposal.analysis.offered() && !proposal.analysis.leftOverCues(cuesToo);
    const bool metadata = wanted.metadata && proposal.metadataGoes(withAnalysis);

    // Before the cues: analysis files that are gone are there again when
    // the cues are written into them.
    bool engine = false;
    if (withAnalysis) {
        bool pioneer = false;
        std::vector<RestoreBackedUpAnalysisChange::Analysis> analyses;
        for (const auto &part : proposal.analysis.parts) {
            RestoreBackedUpAnalysisChange::Analysis analysis;
            analysis.analysis.library = part.library;
            analysis.analyzePath = part.analyzePath;
            // The record compared with the stick, whatever a backup keeps
            // in the meantime.
            analysis.load = [id = part.recordId, contentSha = part.contentSha](
                                std::string *error) -> std::optional<infrastructure::local::BackedUpAnalysis> {
                MetadataStore store;
                auto lookup = store.analysisRecord(id, contentSha);
                if (lookup.status != MetadataStore::AnalysisLookup::Status::Found) {
                    *error = lookup.error.empty() ? "the backup does not hold it any more" : lookup.error;
                    return std::nullopt;
                }
                return std::move(lookup.analysis);
            };
            (part.library == infrastructure::local::AnalysisLibraryEngine ? engine : pioneer) = true;
            analyses.push_back(std::move(analysis));
        }
        const auto &rows = proposal.stickTrack.catalogRows;
        const bool rekordboxCues = metadata && std::any_of(rows.begin(), rows.end(), [&](const auto &row) {
                                       return row.format != "engine" && proposal.cuesGoTo(row, true);
                                   });
        const std::string &file = proposal.stickTrack.filePath;
        auto change = std::make_unique<RestoreBackedUpAnalysisChange>(
            file, proposal.analysis.stickPath, pathToQString(pathFromQString(m_libraryPath).parent_path()),
            pioneer ? catalogQtPathForFormat(m_libraryPath, "rekordbox") : QString(),
            engine ? catalogQtPathForFormat(m_libraryPath, "engine") : QString(), std::move(analyses),
            proposal.analysis.engineRows, QString::fromStdString(proposal.stickTrack.title), itemCountHint,
            rekordboxCues);
        change->setBackedUpCueOrigins(proposal.cueOrigins);
        // As far as the person said: an answer to another question than
        // the row asks now counts for nothing, and more cue points off the
        // beat at the save than were answered leave the track all the same.
        const auto anyway = proposal.analysis.anywayForSave(cuesToo);
        change->setGridOverCuesAnswered(anyway.answered, anyway.upTo);
        if (metadata) {
            change->setCuesAfterRestore(cuesAfterRestore(proposal));
        }
        changes.push_back(std::move(change));
    }
    if (!metadata) {
        return changes;
    }

    // One change per catalog that lists this file. OneLibrary is skipped
    // when rekordbox is present, because the rekordbox change already
    // mirrors into it -- staging both would write the same cues twice
    // and report the track as two restores. A row the cues cannot go to
    // gets the rating and the comment. Engine's first: it is the one that
    // can refuse the cues (#433, a damaged row), and a unit is left alone
    // whole only while nothing of it has landed. After the analysis only
    // where that gives Engine its sample rate.
    auto rows = proposal.stickTrack.catalogRows;
    std::stable_partition(rows.begin(), rows.end(), [](const auto &row) { return row.format == "engine"; });
    for (const auto &row : rows) {
        MetadataRestoreProposal forRow = proposal.forRow(row, withAnalysis);
        if (!proposal.writesRow(row) || !forRow.offersAnything()) {
            continue;
        }
        changes.insert(row.format == "engine" && !engine ? changes.begin() : changes.end(),
                       std::make_unique<RestoreMetadataChange>(
                           QString::fromStdString(row.format), catalogQtPathForFormat(m_libraryPath, row.format),
                           QString::fromStdString(row.sourceId), std::move(forRow), itemCountHint));
    }
    return changes;
}

bool MetadataRestoreController::ensureSession()
{
    if (!m_session) {
        attachSession();
        if (!m_session) {
            setErrorMessage(QStringLiteral("This stick's library could not be identified; nothing was changed."));
            return false;
        }
    }
    return true;
}

// itemCountHint is what the save is expected to write in total, which
// decides whether the catalog is worth copying to local scratch first.
//
// In one call, as Library Health's Fix Cover Art does and for the same
// reason. One stage() per change was quadratic twice over -- a
// duplicate-id scan per change, and a pendingChanged() per change that
// has QML rebuild the Save button's whole pending list -- and Select All
// on a real restore froze the window: 2,796 changes took 306 s in
// tst_MetadataRestorePage's real-scale case on Windows, about 110 ms each
// on the UI thread. And a track's restore is one unit, staged whole or
// not at all, never in rekordbox and not in Engine. Refused (another
// page's edits, the lock, a browsed backup), the session reports why and
// the page shows it.
void MetadataRestoreController::stageAs(const std::vector<Wanted> &wanted, int itemCountHint)
{
    if (writing()) {
        return;
    }
    QStringList off;
    std::vector<std::shared_ptr<PendingChange>> changes;
    std::vector<std::pair<int, QStringList>> stagedByIndex;
    for (const Wanted &one : wanted) {
        // "Restore the grid anyway" answered the question the row asked
        // then (#453): with the cues ticked or not now, or the pads
        // answered, it may ask another, which the answer does not cover.
        // Then it is gone, and the grid with it unless it goes in.
        const auto &offer = m_model.proposals()[static_cast<std::size_t>(one.index)].analysis;
        if (offer.gridOverCuesAnswered
            && !offer.answerHolds(one.metadata && m_model.proposals()[static_cast<std::size_t>(one.index)].cuesOffered)) {
            m_model.setGridOverCuesAnswered(one.index, false);
        }
        if (m_model.isMetadataStaged(one.index) == one.metadata && m_model.isAnalysisStaged(one.index) == one.analysis) {
            continue;
        }
        // Taken off and staged anew, so the analysis stays ahead of the
        // cues, and knows whether they go back too.
        off << m_model.stagedChanges(one.index);
        QStringList ids;
        for (auto &change : changesFor(one, itemCountHint)) {
            ids << change->id();
            changes.push_back(std::move(change));
        }
        stagedByIndex.emplace_back(one.index, ids);
    }
    if (stagedByIndex.empty() || (!changes.empty() && !ensureSession())) {
        return;
    }
    // The new ones first: refused, what was ticked before stays so, and in
    // between the session never runs empty and lets its lock go.
    if (!changes.empty() && !m_session->stageAll(changes)) {
        return;
    }
    if (m_session && !off.isEmpty()) {
        // One staged before has kept its place in the session: cues that
        // an analysis joined now are staged again, to go behind it.
        const QSet<QString> before(off.begin(), off.end());
        const bool joined = std::any_of(changes.begin(), changes.end(),
                                        [&](const auto &change) { return !before.contains(change->id()); });
        QSet<QString> takeOff = before;
        std::vector<std::shared_ptr<PendingChange>> again;
        for (const auto &change : changes) {
            if (joined && before.contains(change->id()) && !RestoreProposalListModel::isAnalysisChange(change->id())) {
                again.push_back(change);
            } else {
                takeOff.remove(change->id());
            }
        }
        m_session->unstageAll(QStringList(takeOff.begin(), takeOff.end()));
        if (!again.empty()) {
            m_session->stageAll(std::move(again));
        }
    }
    AnalysisBatch batch(*this);
    for (const auto &[index, ids] : stagedByIndex) {
        if (!ids.isEmpty()) {
            m_model.forgetChangedSinceChosen(index);
        }
        m_model.setStagedChanges(index, ids);
    }
    noteAnalysisChanged();
}

QString MetadataRestoreController::mergeRuleHelp() const
{
    return QString::fromStdString(domain::mergeRuleExplanation());
}

void MetadataRestoreController::stageAll()
{
    if (writing()) {
        emit actionFeedback(m_session->writeRefusalText(), true);
        return;
    }
    // In scope only: the stick and playlist pickers say what this restore
    // is for, and Select All must not reach past them. A beat grid the
    // stick has another of is never ticked by it: that is decided track by
    // track. Nor are cues that go over a rekordbox or OneLibrary list that
    // could not be read (#446): a player may still read that list, and it
    // may be newer than the backup. Nor a track where something the stick has
    // now would go (#463), but for a pad the DJ chose a side for. Nor any
    // while a library could not be read, which may have something newer (#661).
    std::vector<Wanted> all;
    int unreadLeft = 0;
    int replacingLeft = 0;
    int notComparedLeft = 0;
    std::set<std::string> librariesUnread;
    int padTracks = 0;
    int gridTracks = 0;
    for (int index = 0; index < m_model.totalCount(); ++index) {
        if (!m_model.inScope(index)) {
            continue;
        }
        // Nor one that changed on the stick since it was chosen (#425).
        if (m_model.changedSinceChosen(index)) {
            continue;
        }
        const MetadataRestoreProposal &proposal = m_model.proposals()[static_cast<std::size_t>(index)];
        const bool analysis = m_model.isAnalysisStaged(index)
                              || proposal.analysis.kind == domain::RestoreAnalysisOffer::Kind::FillsAGap;
        const Wanted one{index, proposal.metadataGoes(analysis), analysis};
        padTracks += proposal.padsOpen() ? 1 : 0;
        gridTracks += !analysis && proposal.analysis.kind == domain::RestoreAnalysisOffer::Kind::Replaces ? 1 : 0;
        if (one.metadata && !m_model.isMetadataStaged(index)) {
            // Counted once, for the reason that weighs more.
            if (proposal.replacesUnreadCues(analysis)) {
                ++unreadLeft;
                continue;
            }
            if (proposal.cannotCompare()) {
                ++notComparedLeft;
                librariesUnread.insert(proposal.librariesUnread.begin(), proposal.librariesUnread.end());
                continue;
            }
            if (proposal.replaced(analysis).conflict) {
                ++replacingLeft;
                continue;
            }
        }
        if (one.metadata != m_model.isMetadataStaged(index) || one.analysis != m_model.isAnalysisStaged(index)) {
            all.push_back(one);
        }
    }
    // The real number about to be staged, which is what decides whether
    // the save copies a catalog to local scratch first.
    //
    // No confirmation afterwards: the toolbar already says how many are
    // staged, and a popup for what the button's own name promised is one
    // more thing to dismiss. Only what it left out is said, first, so a
    // refusal of the stage itself is what stays on screen.
    // In one message: a second would take the place of the first.
    QStringList left;
    if (replacingLeft + unreadLeft > 0) {
        left << leftOutText(replacingLeft, unreadLeft, padTracks, gridTracks);
    }
    if (notComparedLeft > 0) {
        left << unreadLibraryLeftText(notComparedLeft, librariesUnread);
    }
    if (const int changed = m_model.changedSinceChosenInScope(); changed > 0) {
        left << (changed == 1 ? QStringLiteral("1 track changed on the stick since you chose it. Look at it, then tick "
                                               "it on its own.")
                              : QStringLiteral("%1 tracks changed on the stick since you chose them. Look at them, then "
                                               "tick each on its own.")
                                    .arg(changed));
    }
    if (!left.isEmpty()) {
        emit actionFeedback(left.join(QLatin1Char(' ')), false);
    }
    stageAs(all, static_cast<int>(all.size()));
}

void MetadataRestoreController::unstageAll()
{
    // By proposal, through the same path a narrowing takes.
    std::vector<int> staged;
    for (int index = 0; index < proposalCount(); ++index) {
        if (m_model.isStaged(index)) {
            staged.push_back(index);
        }
    }
    unstageIndices(staged);
}

void MetadataRestoreController::unstageIndices(const std::vector<int> &indices)
{
    std::vector<Wanted> none;
    for (const int index : indices) {
        none.push_back({index, false, false});
    }
    stageAs(none, static_cast<int>(none.size()));
}

std::shared_ptr<QtProgressReporter> MetadataRestoreController::makeReporter(std::function<bool()> speaks)
{
    auto reporter = makeMainThreadShared<QtProgressReporter>();
    // Only the scan outstanding moves the bar: a superseded or cancelled
    // one reports until its worker notices.
    const auto current = [speaks = std::move(speaks)]() { return speaks(); };
    // One announcement per scan (#58): the task folds its reads onto one
    // bar (application::PhasedProgress), names each stretch as a phase,
    // and the count only ever goes up.
    connect(reporter.get(), &QtProgressReporter::started, this, [this, current](const QString &label, int total) {
        if (current()) {
            setCurrentPhase(label);
            setProgress(0, total);
        }
    });
    connect(reporter.get(), &QtProgressReporter::phaseChanged, this, [this, current](const QString &label) {
        if (current()) {
            setCurrentPhase(label);
        }
    });
    connect(reporter.get(), &QtProgressReporter::progressed, this, [this, current](int done) {
        if (current()) {
            setProgress(done, m_progressTotal);
        }
    });
    return reporter;
}

void MetadataRestoreController::setProgress(int current, int total)
{
    if (m_progressCurrent == current && m_progressTotal == total) {
        return;
    }
    m_progressCurrent = current;
    m_progressTotal = total;
    emit progressChanged();
}

void MetadataRestoreController::setCurrentPhase(const QString &phase)
{
    if (m_currentPhase == phase) {
        return;
    }
    m_currentPhase = phase;
    emit currentPhaseChanged();
}

void MetadataRestoreController::setErrorMessage(const QString &message)
{
    if (m_errorMessage == message) {
        return;
    }
    m_errorMessage = message;
    emit errorMessageChanged();
}

}  // namespace seabass::gui
