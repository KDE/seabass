// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/playlist_names.hpp"
#include "domain/metadata_restore.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <map>
#include <set>
#include <tuple>

#include "domain/cue_tolerance.hpp"
#include "domain/junk_cue.hpp"

#include "domain/metadata_merge.hpp"
#include "domain/track_matching.hpp"

namespace seabass::domain
{

namespace
{

bool rekordboxHasReadableCues(const Track &track)
{
    return std::any_of(track.catalogRows.begin(), track.catalogRows.end(), [](const CatalogRowRef &row) {
        return row.format != "engine" && !row.cuesDamaged && !row.cues.empty();
    });
}

bool isOnPad(const CuePoint &cue, int pad)
{
    return cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == pad;
}

bool engineAlone(const Track &track)
{
    return !track.catalogRows.empty()
        && std::all_of(track.catalogRows.begin(), track.catalogRows.end(), [](const CatalogRowRef &row) { return row.format == "engine"; });
}

// Rounding and the known MP3 offset: further apart, a cue was moved, also
// where half a beat still says it is the same one.
double closeMs(double toleranceMs)
{
    return std::min(toleranceMs, CueFallbackToleranceMs);
}

bool loopTakesItsPlace(const CuePoint &cue, const std::vector<CuePoint> &in, double toleranceMs)
{
    return !cue.isLoop && std::any_of(in.begin(), in.end(), [&](const CuePoint &other) {
        return loopAndItsStart(cue, other, closeMs(toleranceMs));
    });
}

// The backup's hot cue stays out of Engine: rekordbox keeps another cue on
// its pad, Engine has none of that kind there, no pad is still in question
// (`askedEngineCues` are Engine's cues on the pads that are) and rekordbox
// does not hold the backup's cue itself. The one rule for cuesFor("engine")
// and for the note that says so.
bool staysOutOfEngine(const CuePoint &cue, const std::vector<CuePoint> &rekordboxNow, const std::vector<CuePoint> &enginesNow,
                      const std::vector<CuePoint> &askedEngineCues, double toleranceMs)
{
    const auto onPad = [&](const CuePoint &other) { return cue.kind == CuePoint::Kind::Hot && isOnPad(other, cue.hotCueNumber); };
    return std::any_of(rekordboxNow.begin(), rekordboxNow.end(), onPad)
        && std::none_of(enginesNow.begin(), enginesNow.end(),
                        [&](const CuePoint &other) { return onPad(other) && other.isLoop == cue.isLoop; })
        && std::none_of(askedEngineCues.begin(), askedEngineCues.end(), onPad)
        && std::none_of(rekordboxNow.begin(), rekordboxNow.end(), [&](const CuePoint &other) {
               return everyCueIn({cue}, {other}, toleranceMs) || loopAndItsStart(cue, other, closeMs(toleranceMs));
           });
}

// `cues` with those of `now` they have no entry for: on a pad, or for a
// memory cue at that place. A cue both have stays where the library has it,
// a loop as long as it is there. Of a loop and a cue at its start the loop
// stays. `settled`: a library that had its say before.
std::vector<CuePoint> withCuesKept(std::vector<CuePoint> cues, std::vector<CuePoint> now, const std::vector<CuePoint> &settled,
                                   bool engine, double toleranceMs)
{
    const auto earlier = [](const CuePoint &a, const CuePoint &b) { return a.positionMs < b.positionMs; };
    std::stable_sort(now.begin(), now.end(), earlier);
    std::stable_sort(cues.begin(), cues.end(), earlier);
    const std::size_t stored = cues.size();
    std::vector<bool> used(stored, false);
    std::vector<CuePoint> left;
    for (const CuePoint &cue : now) {
        std::size_t i = stored;
        for (std::size_t j = 0; j < stored; ++j) {
            if (!used[j] && everyCueIn({cue}, {cues[j]}, toleranceMs)
                && (i == stored || std::abs(cues[j].positionMs - cue.positionMs) < std::abs(cues[i].positionMs - cue.positionMs))) {
                i = j;  // the nearest one
            }
        }
        if (i == stored) {
            left.push_back(cue);
            continue;
        }
        used[i] = true;
        if (!everyCueIn({cues[i]}, settled, 0.5)) {
            cues[i].takePlaceOf(cue);
        }
    }
    for (const CuePoint &cue : left) {
        bool keep = true;
        for (std::size_t i = 0; i < stored && keep && cue.kind == CuePoint::Kind::Hot; ++i) {
            if (!isOnPad(cues[i], cue.hotCueNumber)) {
                continue;
            }
            if (!used[i] && loopAndItsStart(cue, cues[i], closeMs(toleranceMs))) {
                cues[i] = cue.isLoop ? cue : cues[i];
                keep = false;
            } else {
                keep = engine && cue.isLoop != cues[i].isLoop;
            }
        }
        if (keep) {
            cues.push_back(cue);
        }
    }
    return cues;
}

// What an Engine row can have of `cues`: pads 1 to 8 and one main cue.
std::vector<CuePoint> cuesEngineHolds(std::vector<CuePoint> cues, double shiftMs)
{
    std::optional<CuePoint> main;
    std::erase_if(cues, [&](const CuePoint &cue) {
        if (cue.kind == CuePoint::Kind::Hot) {
            return cue.hotCueNumber < 1 || cue.hotCueNumber > 8;
        }
        if (engineCanHoldMemoryCue(cue, shiftMs) && (!main || cue.positionMs < main->positionMs)) {
            main = cue;
        }
        return true;
    });
    if (main) {
        main->isLoop = false;
        main->loopEndMs = 0.0;
        cues.push_back(*main);
    }
    return cues;
}

// Those of `now` that have no place in `gets`, the list written over them.
std::vector<CuePoint> cuesTaken(std::vector<CuePoint> now, const std::vector<CuePoint> &gets, double toleranceMs)
{
    std::erase_if(now, [&](const CuePoint &cue) {
        // Where a loop takes its place, a cue close by is another one.
        return everyCueIn({cue}, gets, loopTakesItsPlace(cue, gets, toleranceMs) ? 1.0 : closeMs(toleranceMs));
    });
    return now;
}

std::vector<CuePoint> withoutPads(std::vector<CuePoint> cues, const std::vector<MetadataRestoreProposal::PadDifference> &pads)
{
    std::erase_if(cues, [&](const CuePoint &cue) {
        return std::any_of(pads.begin(), pads.end(), [&](const auto &pad) { return isOnPad(cue, pad.engine.hotCueNumber); });
    });
    return cues;
}

}  // namespace

std::vector<CuePoint> withNamesAndColoursNow(std::vector<CuePoint> cues, const std::vector<CuePoint> &now, double toleranceMs)
{
    // The nearest pairs first: two memory cues can be within the tolerance.
    std::vector<std::tuple<double, std::size_t, std::size_t>> pairs;
    for (std::size_t i = 0; i < cues.size(); ++i) {
        for (std::size_t j = 0; j < now.size(); ++j) {
            if (now[j].kind == cues[i].kind
                && (cues[i].kind != CuePoint::Kind::Hot || now[j].hotCueNumber == cues[i].hotCueNumber)
                && sameCuePlace(now[j], cues[i], toleranceMs)) {
                pairs.emplace_back(std::abs(now[j].positionMs - cues[i].positionMs), i, j);
            }
        }
    }
    std::sort(pairs.begin(), pairs.end());
    std::vector<bool> done(cues.size(), false);
    std::vector<bool> used(now.size(), false);
    for (const auto &[apart, i, j] : pairs) {
        if (done[i] || used[j]) {
            continue;
        }
        done[i] = used[j] = true;
        // A name the user removed can come back here: nothing on the stick
        // tells removed from lost, and the user asked for the restore.
        const bool lost = now[j].bareSeabassEntry;
        if (!lost || !withoutTrailingNuls(now[j].comment).empty()) {
            cues[i].comment = now[j].comment;
        }
        if (!lost || !now[j].color.empty()) {
            cues[i].color = now[j].color;
        }
    }
    return cues;
}

bool RestoreAnalysisOffer::bringsCueFile(const std::string &analyzePath) const
{
    return offered() && std::any_of(parts.begin(), parts.end(), [&](const Part &part) {
               return part.cueFile && part.analyzePath == analyzePath;
           });
}

bool MetadataRestoreProposal::writesRow(const CatalogRowRef &row) const
{
    return row.format != "onelibrary"
           || std::none_of(stickTrack.catalogRows.begin(), stickTrack.catalogRows.end(),
                           [](const CatalogRowRef &other) { return other.format == "rekordbox"; });
}

bool MetadataRestoreProposal::takesCues(const CatalogRowRef &row) const
{
    if (!cuesOnlyTo.empty()) {
        return cuesOnlyTo.count(rowKey(row)) != 0;
    }
    // A write goes to both of rekordbox's libraries.
    return row.format == "engine" ? !cueSetsEqual(cuesFor(row.format, row.sourceId), cuesNow(row), closeMs(cuesToleranceMs))
                                  : rekordboxTakesCues();
}

bool MetadataRestoreProposal::cuesGoTo(const CatalogRowRef &row, bool withAnalysis) const
{
    if (!cuesOffered || !writesRow(row) || padsOpen() || !takesCues(row) || cuesFor(row.format, row.sourceId).empty()) {
        return false;
    }
    // An analysis is not restored over files whose cues could not be read.
    return !cueFileGone.count(rowKey(row))
        || (withAnalysis && !row.cuesDamaged && analysis.bringsCueFile(row.analysisFile));
}

std::vector<CuePoint> MetadataRestoreProposal::cuesNow(const CatalogRowRef &row) const
{
    std::vector<CuePoint> now = withoutJunkCues(row.cues);
    // As scanned, they are on rekordbox's timeline: Engine's plus its shift.
    const auto &rows = stickTrack.catalogRows;
    const auto engine = std::find_if(rows.begin(), rows.end(), [](const CatalogRowRef &other) { return other.format == "engine"; });
    if (cuesEngineShiftMs && (row.format == "engine" || engine != rows.end())) {
        const double shiftMs = *cuesEngineShiftMs - (row.format == "engine" ? row : *engine).cueTimelineShiftMs;
        for (CuePoint &cue : now) {
            cue.positionMs += shiftMs;
            cue.loopEndMs += cue.isLoop ? shiftMs : 0.0;
        }
    }
    return now;
}

bool MetadataRestoreProposal::rekordboxHas(const CuePoint &cue) const
{
    return std::any_of(stickTrack.catalogRows.begin(), stickTrack.catalogRows.end(), [&](const CatalogRowRef &row) {
        return row.format != "engine" && everyCueIn({cue}, cuesNow(row), closeMs(cuesToleranceMs));
    });
}

std::vector<CuePoint> MetadataRestoreProposal::cuesFor(const std::string &format, const std::string &sourceId) const
{
    const bool engine = format == "engine";
    std::vector<CuePoint> out = cues;
    std::vector<CuePoint> engines = engineCues;
    // One list goes to both of rekordbox's libraries.
    std::vector<const CatalogRowRef *> rows;
    for (const CatalogRowRef &row : stickTrack.catalogRows) {
        if ((row.format == "engine") == engine && (!engine || (rows.empty() && (sourceId.empty() || row.sourceId == sourceId)))) {
            rows.push_back(&row);
        }
    }
    std::vector<CuePoint> enginesNow = engine && !rows.empty() ? cuesNow(*rows.front()) : std::vector<CuePoint>{};
    const double close = closeMs(cuesToleranceMs);
    const std::vector<PadDifference> answered = answer == PadAnswer::Open ? std::vector<PadDifference>{} : padsThatDiffer();
    for (const PadDifference &pad : answered) {
        const auto onPad = [&](const CuePoint &cue) { return isOnPad(cue, pad.engine.hotCueNumber); };
        std::erase_if(out, onPad);
        if (answer == PadAnswer::Rekordbox) {
            out.push_back(pad.rekordbox);
            std::erase_if(engines, onPad);
            // Only the one the question named.
            std::erase_if(enginesNow, [&](const CuePoint &cue) { return everyCueIn({cue}, {pad.engine}, close); });
        } else if (!engine || std::none_of(enginesNow.begin(), enginesNow.end(), onPad)) {
            out.push_back(pad.engine);
        }
    }
    // Also where a loop takes the place of the cue at its start.
    std::erase_if(engines, [&](const CuePoint &cue) {
        return cue.kind == CuePoint::Kind::Hot && std::any_of(out.begin(), out.end(), [&](const CuePoint &other) {
            return isOnPad(other, cue.hotCueNumber) && other.isLoop == cue.isLoop;
        });
    });
    const bool rekordboxChanges = engine && rekordboxTakesCues();
    // A cue goes from Engine only along with rekordbox's same one, or by the
    // answer above.
    if (engine && !enginesNow.empty()) {
        const std::vector<CuePoint> rekordboxGets = cuesFor("rekordbox");
        // The backup's loops that are new here, for which a cue at their
        // start makes room.
        std::vector<CuePoint> newLoops = out;
        std::erase_if(newLoops, [&](const CuePoint &loop) {
            return !loop.isLoop || std::any_of(enginesNow.begin(), enginesNow.end(), [&](const CuePoint &cue) {
                return cue.isLoop && isOnPad(cue, loop.hotCueNumber);
            });
        });
        for (const CuePoint &cue : enginesNow) {
            if (loopTakesItsPlace(cue, newLoops, cuesToleranceMs)
                || (rekordboxChanges && rekordboxHas(cue) && !everyCueIn({cue}, rekordboxGets, close))) {
                continue;
            }
            std::erase_if(out, [&](const CuePoint &other) {
                return cue.kind == CuePoint::Kind::Hot && isOnPad(other, cue.hotCueNumber) && other.isLoop == cue.isLoop
                    && !everyCueIn({cue}, {other}, cuesToleranceMs);
            });
        }
    }
    // What Engine lacks on a pad stays out where rekordbox keeps another cue
    // on it: the backup's would make the two differ.
    if (engine && !rekordboxChanges) {
        std::vector<CuePoint> rekordboxNow;
        for (const CatalogRowRef &row : stickTrack.catalogRows) {
            const std::vector<CuePoint> now = row.format == "engine" ? std::vector<CuePoint>{} : cuesNow(row);
            rekordboxNow.insert(rekordboxNow.end(), now.begin(), now.end());
        }
        std::vector<CuePoint> askedEngine;
        for (const PadDifference &pad : answered) {
            askedEngine.push_back(pad.engine);
        }
        std::erase_if(out, [&](const CuePoint &cue) {
            return staysOutOfEngine(cue, rekordboxNow, enginesNow, askedEngine, cuesToleranceMs);
        });
    }
    // What the libraries have now and the backup has no cue for stays.
    std::vector<CuePoint> settled;
    for (const CatalogRowRef *row : rows) {
        std::vector<CuePoint> now = engine ? enginesNow : cuesNow(*row);
        if (engine) {
            const auto isMain = [&](const CuePoint &cue) { return cue.kind == CuePoint::Kind::Memory; };
            if (std::any_of(now.begin(), now.end(), isMain)) {
                std::erase_if(out, isMain);
                std::erase_if(engines, isMain);
            }
        } else {
            std::erase_if(now, [&](const CuePoint &cue) {
                return std::any_of(answered.begin(), answered.end(),
                                   [&](const PadDifference &pad) { return isOnPad(cue, pad.engine.hotCueNumber); });
            });
        }
        out = withCuesKept(std::move(out), now, settled, engine, cuesToleranceMs);
        settled.insert(settled.end(), now.begin(), now.end());
    }
    return engine ? cuesEngineHolds(withEngineCues(std::move(out), engines),
                                    cuesEngineShiftMs.value_or(rows.empty() ? 0.0 : rows.front()->cueTimelineShiftMs))
                  : out;
}

std::vector<MetadataRestoreProposal::PadDifference> MetadataRestoreProposal::padsThatDiffer() const
{
    std::vector<std::vector<CuePoint>> engines;
    std::vector<std::vector<CuePoint>> rekordboxes;
    for (const CatalogRowRef &row : stickTrack.catalogRows) {
        auto &lists = row.format == "engine" ? engines : rekordboxes;
        lists.insert(row.format == "rekordbox" ? lists.begin() : lists.end(), cuesNow(row));
    }
    // Within half a beat Engine keeps its own place: nothing to ask.
    const auto inCues = [&](const CuePoint &cue) {
        return everyCueIn({cue}, cues, cuesToleranceMs) || std::any_of(cues.begin(), cues.end(), [&](const CuePoint &other) {
                   return loopAndItsStart(cue, other, closeMs(cuesToleranceMs));
               });
    };
    std::vector<PadDifference> differ;
    for (int pad = 1; pad <= 8 && !engines.empty(); ++pad) {
        const auto onPad = [&](const CuePoint &cue) { return isOnPad(cue, pad); };
        const auto hasPad = [&](const std::vector<CuePoint> &list) { return std::any_of(list.begin(), list.end(), onPad); };
        const auto stored = std::find_if(cues.begin(), cues.end(), onPad);
        if (stored == cues.end()) {
            continue;
        }
        // What rekordbox has there now, else the backup's.
        const auto now = std::find_if(rekordboxes.begin(), rekordboxes.end(), hasPad);
        const CuePoint rekordbox = now == rekordboxes.end() ? *stored : *std::find_if(now->begin(), now->end(), onPad);
        const bool fromRekordbox = now != rekordboxes.end() || hasPad(engineCues);
        // Both can be in the backup and still not be one cue: it can have a
        // cue and a loop on that pad.
        const auto apart = [&](const CuePoint &cue) {
            const bool bothStay = cue.isLoop == rekordbox.isLoop && everyCueIn({cue}, cues, cuesToleranceMs)
                && everyCueIn({rekordbox}, cues, cuesToleranceMs);
            return !bothStay && !everyCueIn({cue}, {rekordbox}, cuesToleranceMs)
                && !loopAndItsStart(cue, rekordbox, closeMs(cuesToleranceMs));
        };
        const auto differs = [&](const CuePoint &cue) {
            return !inCues(cue) || (now != rekordboxes.end() && (!inCues(rekordbox) || apart(cue)));
        };
        std::vector<std::vector<CuePoint>> lists = engines;
        if (std::none_of(engines.begin(), engines.end(), hasPad)) {
            lists = {engineCues};
        }
        for (std::vector<CuePoint> &theirs : lists) {
            std::erase_if(theirs, [&](const CuePoint &cue) { return !onPad(cue); });
            // Of a cue and a loop on one Engine pad, the one of the other
            // kind stays beside whatever the answer is.
            const bool sameKind = std::any_of(theirs.begin(), theirs.end(), [&](const CuePoint &cue) { return cue.isLoop == rekordbox.isLoop; });
            const auto other = std::find_if(theirs.begin(), theirs.end(), [&](const CuePoint &cue) {
                return (!sameKind || cue.isLoop == rekordbox.isLoop) && differs(cue) && !rekordboxHas(cue);
            });
            if (other != theirs.end()) {
                differ.push_back({rekordbox, *other, fromRekordbox});
                break;
            }
        }
    }
    return differ;
}

std::vector<CuePoint> MetadataRestoreProposal::cuesKeptOutOfEngine() const
{
    if (!cuesOffered || rekordboxTakesCues()) {
        return {};
    }
    const auto &rows = stickTrack.catalogRows;
    const auto engineRow = std::find_if(rows.begin(), rows.end(), [](const CatalogRowRef &row) { return row.format == "engine"; });
    if (engineRow == rows.end()) {
        return {};
    }
    const std::vector<CuePoint> enginesNow = cuesNow(*engineRow);
    std::vector<CuePoint> rekordboxNow;
    for (const CatalogRowRef &row : rows) {
        if (row.format == "engine") {
            continue;
        }
        const std::vector<CuePoint> now = cuesNow(row);
        rekordboxNow.insert(rekordboxNow.end(), now.begin(), now.end());
    }
    // A pad still in question is the DJ's to answer, not one that stays empty.
    std::vector<CuePoint> askedEngine;
    for (const PadDifference &pad : padsThatDiffer()) {
        askedEngine.push_back(pad.engine);
    }
    std::vector<CuePoint> keptOut;
    for (const CuePoint &cue : cues) {
        // Engine holding anything on the pad (a loop beside the backup's
        // cue, say) means the pad is not empty. One note per pad.
        const auto engineOnPad = [&](const CuePoint &other) { return isOnPad(other, cue.hotCueNumber); };
        const bool engineHasSomething = std::any_of(enginesNow.begin(), enginesNow.end(), engineOnPad);
        const bool noted = std::any_of(keptOut.begin(), keptOut.end(), [&](const CuePoint &other) {
            return other.hotCueNumber == cue.hotCueNumber;
        });
        if (cue.kind == CuePoint::Kind::Hot && !engineHasSomething && !noted
            && staysOutOfEngine(cue, rekordboxNow, enginesNow, askedEngine, cuesToleranceMs)) {
            keptOut.push_back(cue);
        }
    }
    return keptOut;
}

bool MetadataRestoreProposal::padsOpen() const
{
    return cuesOffered && answer == PadAnswer::Open && !padsThatDiffer().empty();
}

bool MetadataRestoreProposal::rekordboxTakesCues() const
{
    const std::vector<PadDifference> differ = padsThatDiffer();
    const auto rest = [&](std::vector<CuePoint> list) {
        std::erase_if(list, [&](const CuePoint &cue) {
            return std::any_of(differ.begin(), differ.end(),
                               [&](const PadDifference &pad) { return isOnPad(cue, pad.engine.hotCueNumber); });
        });
        return list;
    };
    const std::vector<CuePoint> gets = cuesFor("rekordbox");
    bool gains = false;
    for (const CatalogRowRef &row : stickTrack.catalogRows) {
        if (row.format == "engine") {
            continue;
        }
        const std::vector<CuePoint> now = cuesNow(row);
        const auto rule = [&](std::int64_t then, std::int64_t today) {
            return takeIncomingCues(rest(cues), rest(now), then, today, cuesToleranceMs);
        };
        // Not known which is newer: agreed to with the tick.
        if (!(cuesUnsure ? weigh(storedAt, stickModifiedAt, rule).takes : rule(storedAt, stickModifiedAt))
            && !cueSetsEqual(rest(cues), rest(now), cuesToleranceMs)) {
            return false;
        }
        // One list goes to both, and they may differ on what the backup has
        // no other cue for: then neither is moved to the other's place.
        for (const CuePoint &cue : rest(now)) {
            const bool replaced = cue.kind == CuePoint::Kind::Hot && !everyCueIn({cue}, cues, cuesToleranceMs)
                && std::any_of(cues.begin(), cues.end(), [&](const CuePoint &other) { return isOnPad(other, cue.hotCueNumber); });
            if (!replaced && !everyCueIn({cue}, gets, closeMs(cuesToleranceMs)) && !loopTakesItsPlace(cue, cues, cuesToleranceMs)) {
                return false;
            }
        }
        gains = gains || !cueSetsEqual(gets, now, closeMs(cuesToleranceMs));
    }
    return gains;
}

bool MetadataRestoreProposal::metadataGoes(bool withAnalysis) const
{
    return genreOffered || metadataGoesBesidesGenre(withAnalysis);
}

MetadataRestoreProposal MetadataRestoreProposal::forRow(const CatalogRowRef &row, bool withAnalysis) const
{
    MetadataRestoreProposal one = *this;
    if (cuesOffered && !cuesGoTo(row, withAnalysis)) {
        one.cuesOffered = false;
        one.cues.clear();
    }
    one.genreOffered = genreOffered && row.format == "engine";
    return one;
}

bool MetadataRestoreProposal::analysisComesAlong(bool ticked) const
{
    return ticked
        || (analysis.kind == RestoreAnalysisOffer::Kind::FillsAGap && !metadataGoesBesidesGenre(false)
            && metadataGoesBesidesGenre(true));
}

bool MetadataRestoreProposal::metadataGoesBesidesGenre(bool withAnalysis) const
{
    if (ratingOffered || commentOffered) {
        return true;
    }
    const auto &rows = stickTrack.catalogRows;
    return cuesOffered && (rows.empty() || std::any_of(rows.begin(), rows.end(), [&](const CatalogRowRef &row) {
               return cuesGoTo(row, withAnalysis);
           }));
}

std::set<std::string> MetadataRestoreProposal::rowsCuesComeBackTo() const
{
    std::set<std::string> keys;
    for (const CatalogRowRef &row : stickTrack.catalogRows) {
        if (writesRow(row) && cueFileGone.count(rowKey(row)) && analysis.bringsCueFile(row.analysisFile)) {
            keys.insert(rowKey(row));
        }
    }
    return keys;
}

void MetadataRestoreProposal::offerCuesWhereLost()
{
    if (cuesOffered || cuesConflict || cues.empty()) {
        return;
    }
    cuesOnlyTo.merge(rowsCuesComeBackTo());
    cuesOffered = cuesOfferedWithAnalysis = !cuesOnlyTo.empty();
}

void MetadataRestoreProposal::keepCuesOnlyWhereLost()
{
    if (!cuesOnlyTo.empty()) {
        const std::size_t named = cuesOnlyTo.size();
        cuesOnlyTo.merge(rowsCuesComeBackTo());
        cuesOfferedWithAnalysis = cuesOfferedWithAnalysis || cuesOnlyTo.size() > named;
        return;
    }
    if (cuesOffered) {
        cuesOnlyTo = rowsCuesComeBackTo();
    }
    cuesOffered = cuesOfferedWithAnalysis = !cuesOnlyTo.empty();
    if (cuesOffered) {
        cuesConflict = false;  // those rows have no cues to differ
    } else {
        cues.clear();
    }
}

namespace
{

// Everything about the cues of `from`, and of its rows what they have of
// cues and the file that has them.
void takeCueSide(MetadataRestoreProposal &to, const MetadataRestoreProposal &from)
{
    std::vector<CatalogRowRef> rows = from.stickTrack.catalogRows;
    for (CatalogRowRef &row : rows) {
        const auto &had = to.stickTrack.catalogRows;
        const auto same = std::find_if(had.begin(), had.end(), [&](const CatalogRowRef &other) {
            return MetadataRestoreProposal::rowKey(other) == MetadataRestoreProposal::rowKey(row);
        });
        if (same == had.end()) {
            continue;
        }
        CatalogRowRef merged = *same;
        merged.cues = row.cues;
        merged.analysisFile = row.analysisFile;
        merged.cueTimelineShiftMs = row.cueTimelineShiftMs;
        merged.cuesDamaged = row.cuesDamaged;
        merged.cueRateUnverified = row.cueRateUnverified;
        row = std::move(merged);
    }
    to.stickTrack.catalogRows = std::move(rows);
    to.stickTrack.cues = from.stickTrack.cues;
    to.stickTrack.cuesDamaged = from.stickTrack.cuesDamaged;
    to.cues = from.cues;
    to.engineCues = from.engineCues;
    to.datCues = from.datCues;
    to.datCuesFile = from.datCuesFile;
    to.answer = from.answer;
    to.storedAt = from.storedAt;
    to.stickModifiedAt = from.stickModifiedAt;
    to.cuesOffered = from.cuesOffered;
    to.cuesEngineShiftMs = from.cuesEngineShiftMs;
    to.cuesConflict = from.cuesConflict;
    to.cuesUnsure = from.cuesUnsure;
    to.cuesToleranceMs = from.cuesToleranceMs;
    to.cuesFillAGap = from.cuesFillAGap;
    to.cueOrigins = from.cueOrigins;
    to.cuesOnlyTo = from.cuesOnlyTo;
    to.cuesOfferedWithAnalysis = from.cuesOfferedWithAnalysis;
}

bool sameQuestion(const std::vector<MetadataRestoreProposal::PadDifference> &a,
                  const std::vector<MetadataRestoreProposal::PadDifference> &b, double toleranceMs)
{
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [&](const auto &one, const auto &other) {
        return everyCueIn({one.rekordbox}, {other.rekordbox}, toleranceMs) && everyCueIn({one.engine}, {other.engine}, toleranceMs);
    });
}

}  // namespace

void MetadataRestoreProposal::joinCuesOf(const MetadataRestoreProposal &later)
{
    dropCuesOfTheAnalysis();
    const auto before = std::make_shared<const MetadataRestoreProposal>(*this);
    takeCueSide(*this, later);
    librariesUnread.insert(later.librariesUnread.begin(), later.librariesUnread.end());
    if (before->cuesOffered) {
        if (before->cuesOnlyTo.empty()) {
            // For every row, and still: what each of them takes is decided
            // by what it has now, so one that lost its cues gets them.
            cuesOnlyTo.clear();
        } else {
            cuesOnlyTo.insert(before->cuesOnlyTo.begin(), before->cuesOnlyTo.end());
        }
        cuesConflict = cuesConflict || (before->cuesConflict && !cuesFillAGap);
        cueOrigins = before->cueOrigins;
        // The DJ's answer stands for the question it was given to.
        if (before->answer != PadAnswer::Open
            && sameQuestion(before->padsThatDiffer(), padsThatDiffer(), closeMs(cuesToleranceMs))) {
            answer = before->answer;
        }
    }
    beforeJoin = before;
}

void MetadataRestoreProposal::dropCuesOfTheAnalysis()
{
    if (beforeJoin) {
        const auto before = std::move(beforeJoin);
        beforeJoin.reset();
        const PadAnswer answered = answer;
        const std::vector<PadDifference> asked = padsThatDiffer();
        takeCueSide(*this, *before);
        librariesUnread = before->librariesUnread;
        // An answer given meanwhile stands too, where it was the same question.
        if (cuesOffered && sameQuestion(asked, padsThatDiffer(), closeMs(cuesToleranceMs))) {
            answer = answered;
        }
    }
    if (cuesOfferedWithAnalysis) {
        cuesOnlyTo.clear();
        cues.clear();
        cuesOffered = cuesOfferedWithAnalysis = false;
    }
}

void MetadataRestoreProposal::keepNewerCuesElsewhere()
{
    if (!cuesOffered || !cuesOnlyTo.empty()
        || everyCueIn(splitCues(stickTrack, cues, engineCues).cues, cues, cuesToleranceMs)) {
        return;
    }
    for (const CatalogRowRef &row : stickTrack.catalogRows) {
        if (writesRow(row) && cueFileGone.count(rowKey(row))) {
            cuesOnlyTo.insert(rowKey(row));
        }
    }
    // Not while rekordbox's other library has cues in a file of its own: a
    // write to the one goes into the other.
    if (!cuesOnlyTo.empty() && rekordboxHasReadableCues(stickTrack)) {
        cuesOnlyTo.clear();
        cues.clear();
        cuesOffered = false;
        cuesConflict = true;
    }
}

bool MetadataRestoreProposal::replacesUnreadCues(bool withAnalysis) const
{
    return std::any_of(stickTrack.catalogRows.begin(), stickTrack.catalogRows.end(), [&](const CatalogRowRef &row) {
        return row.cuesDamaged && row.format != "engine" && cuesGoTo(row, withAnalysis);
    });
}

std::vector<CuePoint> MetadataRestoreProposal::cuesShown() const
{
    const auto &rows = stickTrack.catalogRows;
    std::vector<CuePoint> most = rows.empty() ? cues : std::vector<CuePoint>{};
    for (const CatalogRowRef &row : rows) {
        if (takesCues(row)) {
            std::vector<CuePoint> gets = cuesFor(row.format, row.sourceId);
            if (gets.size() > most.size()) {
                most = std::move(gets);
            }
        }
    }
    return most;
}

std::vector<CuePoint> MetadataRestoreProposal::cuesReplaced() const
{
    std::vector<CuePoint> most;
    const std::vector<PadDifference> open = padsOpen() ? padsThatDiffer() : std::vector<PadDifference>{};
    for (const CatalogRowRef &row : stickTrack.catalogRows) {
        if (!cuesOffered || !takesCues(row)) {
            continue;
        }
        std::vector<CuePoint> replaced = withoutPads(cuesTaken(cuesNow(row), cuesFor(row.format, row.sourceId), cuesToleranceMs), open);
        if (replaced.size() > most.size()) {
            most = std::move(replaced);
        }
    }
    return most;
}

int MetadataRestoreProposal::namesReplacedOn(const CatalogRowRef &row) const
{
    // As they are written: the names a library has stay with its cues. Only
    // OneLibrary beside DeviceLibrary gets that one's list, names and all.
    const auto &rows = stickTrack.catalogRows;
    const CatalogRowRef *names = &row;
    if (!writesRow(row)) {
        names = &*std::find_if(rows.begin(), rows.end(), [](const CatalogRowRef &other) { return other.format == "rekordbox"; });
    }
    const std::vector<CuePoint> written =
        withNamesAndColoursNow(cuesFor(names->format, names->sourceId), cuesNow(*names), cuesToleranceMs);
    const std::vector<PadDifference> open = padsOpen() ? padsThatDiffer() : std::vector<PadDifference>{};
    return static_cast<int>(withoutPads(cuesLosingTheirName(cuesNow(row), written, cuesToleranceMs), open).size());
}

ReplacedValues MetadataRestoreProposal::replaced(bool withAnalysis) const
{
    ReplacedValues gone;
    const auto &rows = stickTrack.catalogRows;
    // Pads still in question hold the cues back, but the others go with them.
    if (padsOpen() || std::any_of(rows.begin(), rows.end(), [&](const CatalogRowRef &row) { return cuesGoTo(row, withAnalysis); })) {
        gone.cues = static_cast<int>(cuesReplaced().size());
        // A pad the DJ chose a side for is decided, in whichever library; what
        // else any of them loses is not, also in one that loses fewer.
        const std::vector<PadDifference> asked = padsThatDiffer();
        for (const CatalogRowRef &row : rows) {
            if (!takesCues(row)) {
                continue;
            }
            const std::vector<CuePoint> lost = cuesTaken(cuesNow(row), cuesFor(row.format, row.sourceId), cuesToleranceMs);
            const int names = namesReplacedOn(row);
            gone.cueNames = std::max(gone.cueNames, names);
            gone.conflict = gone.conflict || names > 0 || !withoutPads(lost, asked).empty();
        }
    }
    // Each library by what it has itself: the track's own values are the
    // first library's that has one, and OneLibrary's are not among them.
    std::set<int> ratings;
    std::vector<std::string> comments;
    for (const CatalogRowRef &row : rows) {
        const TrackAnnotation &now = row.annotation;
        if (ratingOffered && now.rating && now.rating != rating) {
            ratings.insert(*now.rating);
        }
        // DeviceLibrary keeps its comment: it cannot take another.
        if (commentOffered && row.format != "rekordbox" && !now.comment.empty() && now.comment != comment
            && std::find(comments.begin(), comments.end(), now.comment) == comments.end()) {
            comments.push_back(now.comment);
        }
    }
    if (!ratings.empty()) {
        gone.rating = *ratings.begin();
        gone.moreRatings.assign(std::next(ratings.begin()), ratings.end());
    }
    if (!comments.empty()) {
        gone.comment = comments.front();
        gone.moreComments.assign(std::next(comments.begin()), comments.end());
    }
    gone.orderUnknown = orderUnknown() && (gone.cues + gone.cueNames > 0 || gone.rating || !gone.comment.empty());
    gone.libraryUnread = cannotCompare();
    gone.conflict = gone.conflict || gone.rating || !gone.comment.empty() || gone.orderUnknown || gone.libraryUnread;
    return gone;
}

void MetadataRestoreProposal::leaveOutUnread(const std::vector<std::string> &formats)
{
    librariesUnread.insert(formats.begin(), formats.end());
    const auto &rows = stickTrack.catalogRows;
    if (librariesUnread.count("onelibrary") != 0
        && std::any_of(rows.begin(), rows.end(), [](const CatalogRowRef &row) { return row.format == "rekordbox"; })) {
        cuesOffered = cuesUnsure = cuesConflict = cuesFillAGap = false;
        cues.clear();
        cuesOnlyTo.clear();
        ratingOffered = ratingUnsure = false;
        rating.reset();
        commentOffered = commentUnsure = false;
        comment.clear();
    }
}

bool MetadataRestoreProposal::orderUnknown() const
{
    // Libraries that lost their cues have none that could be newer.
    return (cuesOffered && cuesUnsure && cuesOnlyTo.empty()) || (ratingOffered && ratingUnsure)
        || (commentOffered && commentUnsure);
}

int MetadataRestoreProposal::cuesAdded() const
{
    if (!cuesOffered) {
        return 0;
    }
    const int after = static_cast<int>(cues.size());
    if (!cuesOnlyTo.empty()) {
        return cuesWritten();  // those libraries have none now
    }
    // Against the cues that count: a stick whose three cues are all
    // strays gains every cue this writes, and saying "adds 1" because it
    // had three of something the write drops is the wrong number.
    if (withoutJunkCues(stickTrack.cues).empty()) {
        return cuesWritten();
    }
    const int before = static_cast<int>(splitCues(stickTrack, cues, engineCues).cues.size());
    return after > before ? after - before : 0;
}

std::vector<CuePoint> MetadataRestoreProposal::cuesNowOn(const std::string &format, const std::string &sourceId) const
{
    if (stickTrack.catalogRows.empty()) {
        return stickTrack.cues;
    }
    for (const CatalogRowRef &row : stickTrack.catalogRows) {
        if (row.format == format && row.sourceId == sourceId) {
            return row.cues;
        }
    }
    return {};
}

int MetadataRestoreProposal::startCuesReplaced() const
{
    int most = 0;
    if (!cuesOffered) {
        return most;
    }
    for (const CatalogRowRef &row : stickTrack.catalogRows) {
        if (!takesCues(row)) {
            continue;
        }
        int replaced = 0;
        writtenOverStartCues(row.cues, cuesFor(row.format, row.sourceId), row.format == "engine", &replaced);
        most = std::max(most, replaced);
    }
    return most;
}

std::vector<MetadataRestoreProposal> planMetadataRestore(const std::vector<Track> &stickTracks,
                                                          const std::vector<Track> &storedTracks,
                                                          std::int64_t stickModifiedAt, bool everyMatch,
                                                          const GenreSame &sameGenre, const PathKeyOf &pathKey)
{
    std::vector<MetadataRestoreProposal> proposals;

    // An Engine streaming link is no file on this stick and has no
    // catalog row a restore could write (collapseCatalogRows), and the
    // store never takes one in. Left out before matching, so a stored
    // track still finds the local copy of the same recording.
    std::vector<Track> restorable;
    restorable.reserve(stickTracks.size());
    std::copy_if(stickTracks.begin(), stickTracks.end(), std::back_inserter(restorable),
                 [](const Track &track) { return track.streamingSource.empty(); });

    const auto matched = matchTracks(restorable, storedTracks);
    // The stick's tracks that took each backed-up one. Two files of one
    // song side by side ("Café" with é as one character and as e plus an
    // accent, #474) both take the one track a backup kept of them, as it
    // keeps no path: which file its genre was the genre of, nothing says.
    // A song on the stick twice in two folders is no such pair.
    std::map<const Track *, std::vector<const Track *>> takenBy;
    for (const auto &[stick, stored] : matched) {
        takenBy[stored].push_back(stick);
    }
    const auto twinTook = [&](const Track *stick, const Track *stored) {
        const auto &takers = takenBy[stored];
        return std::any_of(takers.begin(), takers.end(), [&](const Track *other) {
            return other != stick && (!pathKey || pathKey(other->filePath) == pathKey(stick->filePath));
        });
    };

    for (const auto &[stick, stored] : matched) {
        MetadataRestoreProposal proposal;
        proposal.stickTrack = *stick;
        proposal.storedId = stored->sourceId;
        proposal.artworkPath = stored->artworkPath;
        for (const auto &member : stored->playlists) {
            if (std::find(proposal.storedPlaylists.begin(), proposal.storedPlaylists.end(), member.name)
                == proposal.storedPlaylists.end()) {
                proposal.storedPlaylists.push_back(member.name);
            }
        }

        // The store is the incoming side here and the stick the existing
        // one, the mirror image of what MetadataStore::store() does with
        // the same three functions. One rule, applied from both ends.
        const StoredDates storedAt = stored->datesOfFields();

        // For the lambdas below: not every compiler lets one capture a name
        // of the loop's pair.
        const Track *const here = stick;
        const Track *const backedUp = stored;
        // Whether another copy of the song has what `has` looks for.
        const auto otherCopy = [&](const auto &has) {
            const auto &takers = takenBy[backedUp];
            return std::any_of(takers.begin(), takers.end(), [&](const Track *other) { return other != here && has(*other); });
        };

        // ---- cues ----
        //
        // Neither side's stray cues take part. A memory cue at 0:00 is a
        // fault (domain/junk_cue.hpp), so the store must not offer one
        // back -- older backups were taken before this was filtered on
        // the way in and still hold them -- and a stick carrying nothing
        // but strays is a stick with no cues, which is a gap to fill
        // rather than a conflict to weigh. What the restore writes is a
        // whole cue list, so a single stray left in it would be written
        // back with the rest.
        std::vector<CuePoint> storedCues = withoutJunkCues(stored->cues);
        // What the backup knows as Engine's alone and rekordbox has here is
        // not Engine's alone.
        for (const CuePoint &cue : stored->engineCues) {
            const double toleranceMs = cueToleranceMsFor(stick->bpm, stored->bpm);
            if (std::any_of(stick->catalogRows.begin(), stick->catalogRows.end(),
                            [&](const CatalogRowRef &row) {
                                return row.format != "engine" && everyCueIn({cue}, row.cues, toleranceMs);
                            })
                && !everyCueIn({cue}, storedCues, toleranceMs)
                && (cue.kind == CuePoint::Kind::Memory
                    || std::none_of(storedCues.begin(), storedCues.end(),
                                    [&](const CuePoint &other) { return isOnPad(other, cue.hotCueNumber); }))) {
                storedCues.push_back(cue);
            }
        }
        std::vector<CuePoint> stickCues = splitCues(*stick, storedCues, stored->engineCues).cues;
        if (engineAlone(*stick)) {
            storedCues = cuesEngineHolds(std::move(storedCues), stored->storedEngineCueShiftMs.value_or(0.0));
            stickCues = cuesEngineHolds(std::move(stickCues), 0.0);
        }
        proposal.engineCues = withoutJunkCues(stored->engineCues);
        proposal.datCues = stored->datCues;
        proposal.datCuesFile = stored->datCuesFile;
        proposal.storedAt = storedAt.cues;
        proposal.stickModifiedAt = stickModifiedAt;
        // Half a beat when both copies know the tempo, else the fallback;
        // a loop only ever equals a loop (domain::sameCuePlace).
        const double toleranceMs = cueToleranceMsFor(stick->bpm, stored->bpm);
        proposal.cuesToleranceMs = toleranceMs;
        proposal.cuesFillAGap = stickCues.empty() && !storedCues.empty();
        proposal.cuesConflict =
            !stickCues.empty() && !storedCues.empty() && !cueSetsEqual(stickCues, storedCues, toleranceMs);
        // With a library whose cues could not be read (#263), what the others
        // have may be newer than the backup however few they are: only that
        // library gets the backup's.
        const bool unread = stick->cuesDamaged
            || std::any_of(stick->catalogRows.begin(), stick->catalogRows.end(),
                           [](const CatalogRowRef &row) { return row.cuesDamaged; });
        const Weighed cues = weigh(storedAt.cues, stickModifiedAt, [&](std::int64_t then, std::int64_t now) {
            return takeIncomingCues(storedCues, stickCues, then, now, toleranceMs);
        });
        const bool cuesOfACopy = cues.unsure && otherCopy([&](const Track &other) {
            return cueSetsEqual(storedCues, splitCues(other, storedCues, backedUp->engineCues).cues, toleranceMs);
        });
        if (!unread && cues.takes && !cuesOfACopy) {
            proposal.cuesOffered = true;
            proposal.cuesUnsure = cues.unsure;
            proposal.cues = storedCues;
            proposal.cuesEngineShiftMs = stored->storedEngineCueShiftMs;
        } else if (everyMatch && !proposal.cuesConflict) {
            proposal.cues = storedCues;
            proposal.cuesEngineShiftMs = stored->storedEngineCueShiftMs;
        }

        // Not Engine: nothing writes to a row with a damaged blob. And not
        // while rekordbox's other library has cues that can be read, in a
        // file of its own: a write to the one goes into the other.
        if (unread && !storedCues.empty() && !rekordboxHasReadableCues(*stick)) {
            for (const CatalogRowRef &row : stick->catalogRows) {
                if (row.cuesDamaged && row.format != "engine" && proposal.writesRow(row)) {
                    proposal.cuesOnlyTo.insert(MetadataRestoreProposal::rowKey(row));
                }
            }
            if (!proposal.cuesOnlyTo.empty()) {
                proposal.cuesOffered = true;
                proposal.cues = storedCues;
                proposal.cuesEngineShiftMs = stored->storedEngineCueShiftMs;
            }
        }

        // Engine lost its cues, and the backup knows the ones it alone had.
        if (!unread && !proposal.cuesOffered && !proposal.cuesConflict && !stored->engineCues.empty()) {
            for (const CatalogRowRef &row : stick->catalogRows) {
                if (row.format == "engine" && withoutJunkCues(row.cues).empty()) {
                    proposal.cuesOnlyTo.insert(MetadataRestoreProposal::rowKey(row));
                }
            }
            if (!proposal.cuesOnlyTo.empty()) {
                proposal.cuesOffered = true;
                proposal.cues = storedCues;
                proposal.cuesEngineShiftMs = stored->storedEngineCueShiftMs;
            }
        }
        const auto &rows = stick->catalogRows;
        // A question cannot show two places for rekordbox: where its own
        // libraries differ on such a pad, the cues stay as they are.
        if (proposal.cuesOnlyTo.empty() && proposal.padsOpen()) {
            const auto pads = proposal.padsThatDiffer();
            if (std::any_of(rows.begin(), rows.end(), [&](const CatalogRowRef &row) {
                    const std::vector<CuePoint> now = row.format == "engine" ? std::vector<CuePoint>{} : proposal.cuesNow(row);
                    return std::any_of(now.begin(), now.end(), [&](const CuePoint &cue) {
                        return std::any_of(pads.begin(), pads.end(), [&](const auto &pad) {
                            return isOnPad(cue, pad.rekordbox.hotCueNumber)
                                && !everyCueIn({cue}, {pad.rekordbox}, closeMs(toleranceMs));
                        });
                    });
                })) {
                proposal.cuesOffered = proposal.cuesFillAGap = false;
                proposal.cuesConflict = true;
                proposal.cues.clear();
            }
        }
        // With what each library keeps, nothing may be left to write.
        if (proposal.cuesOffered && proposal.cuesOnlyTo.empty() && !rows.empty() && !proposal.padsOpen()
            && std::none_of(rows.begin(), rows.end(), [&](const CatalogRowRef &row) { return proposal.takesCues(row); })) {
            proposal.cuesOffered = proposal.cuesFillAGap = false;
            proposal.cues.clear();
        }

        // ---- rating ----
        proposal.ratingConflict = stick->rating && stored->rating && *stick->rating != *stored->rating;
        const Weighed rating = weigh(storedAt.rating, stickModifiedAt, [&](std::int64_t then, std::int64_t now) {
            return takeIncomingRating(backedUp->rating, here->rating, then, now);
        });
        if (rating.takes && !(rating.unsure && otherCopy([&](const Track &other) { return other.rating == backedUp->rating; }))) {
            proposal.ratingOffered = true;
            proposal.ratingUnsure = rating.unsure;
            proposal.rating = stored->rating;
        }

        // ---- comment ----
        proposal.commentConflict =
            !stick->comment.empty() && !stored->comment.empty() && stick->comment != stored->comment;
        const Weighed comment = weigh(storedAt.comment, stickModifiedAt, [&](std::int64_t then, std::int64_t now) {
            return takeIncomingComment(backedUp->comment, here->comment, then, now);
        });
        // DeviceLibrary keeps the comment it has: nothing to ask there.
        const bool noRoom = std::all_of(rows.begin(), rows.end(), [](const CatalogRowRef &row) { return row.format == "rekordbox"; });
        if (comment.takes
            && !(comment.unsure
                 && (noRoom || otherCopy([&](const Track &other) { return other.comment == backedUp->comment; })))) {
            proposal.commentOffered = true;
            proposal.commentUnsure = comment.unsure;
            proposal.comment = stored->comment;
        }

        // ---- genre ----
        // Into Engine alone, and only into a gap (#368): never over a genre
        // Engine has, so neither a conflict nor anything replaced, and never
        // where a genre could not be read. Where rekordbox has another, Sync
        // brings that one.
        // None backed up and none kept alike leave it: genreUnread has "".
        // Not for files nothing tells apart (#474): a track whose rows the
        // stick could not tell from another file's (spellingUnsure), nor
        // one of two under one path key that took the same backed-up
        // track. No genre and no tick.
        if (!stored->genre.empty() && !stick->genreUnread && !stick->spellingUnsure && !twinTook(stick, stored)) {
            const auto same = [&](const std::string &a, const std::string &b) { return sameGenre ? sameGenre(a, b) : a == b; };
            bool engineRow = false;
            bool engineHasOne = false;
            std::vector<const CatalogRowRef *> rekordbox;
            for (const CatalogRowRef &row : rows) {
                if (row.format == "engine") {
                    engineRow = true;
                    engineHasOne = engineHasOne || !row.genre.empty();
                } else if (!row.genre.empty()) {
                    rekordbox.push_back(&row);
                }
            }
            // export.pdb's spelling first, as Sync writes it.
            std::stable_partition(rekordbox.begin(), rekordbox.end(), [](const CatalogRowRef *row) { return row->format == "rekordbox"; });
            if (engineRow && !engineHasOne) {
                if (std::all_of(rekordbox.begin(), rekordbox.end(), [&](const CatalogRowRef *row) { return same(row->genre, stored->genre); })) {
                    proposal.genreOffered = true;
                    proposal.genre = rekordbox.empty() ? stored->genre : rekordbox.front()->genre;
                } else {
                    proposal.genreToSync = true;
                }
            }
        }

        if (everyMatch || proposal.offersAnything()) {
            proposals.push_back(std::move(proposal));
        }
    }
    return proposals;
}

std::string restoreSourceKey(const MetadataRestoreProposal &proposal)
{
    if (!proposal.resolvedLibraryId.empty()) {
        return "id:" + proposal.resolvedLibraryId;
    }
    if (!proposal.storedFromLibraryId.empty()) {
        return "id:" + proposal.storedFromLibraryId;
    }
    if (!proposal.storedFrom.empty()) {
        return "label:" + proposal.storedFrom;
    }
    // Not empty: that is MetadataRestoreScope's "every stick".
    return "unknown";
}

void addIdsOfRenamed(RecordedIdsByLabel &recordedIdsByLabel, const std::set<std::string> &withoutId,
                     const std::function<bool(const std::string &old, const std::string &name)> &mayBe)
{
    const RecordedIdsByLabel recorded = recordedIdsByLabel;
    for (const std::string &old : withoutId) {
        for (const auto &[name, ids] : recorded) {
            if (name != old && mayBe(old, name)) {
                recordedIdsByLabel[old].insert(ids.begin(), ids.end());
            }
        }
    }
}

void resolveRestoreSources(std::vector<MetadataRestoreProposal> &proposals,
                           const RecordedIdsByLabel &recordedIdsByLabel)
{
    for (auto &proposal : proposals) {
        proposal.resolvedLibraryId.clear();
        proposal.sourceIdNotRecorded = false;
        if (!proposal.storedFromLibraryId.empty() || proposal.storedFrom.empty()) {
            continue;
        }
        const auto found = recordedIdsByLabel.find(proposal.storedFrom);
        if (found == recordedIdsByLabel.end() || found->second.empty()) {
            continue;
        }
        if (found->second.size() == 1) {
            proposal.resolvedLibraryId = *found->second.begin();
        } else {
            proposal.sourceIdNotRecorded = true;
        }
    }
}

std::vector<std::string> restorePlaylistsOf(const MetadataRestoreProposal &proposal)
{
    std::vector<std::string> names = proposal.storedPlaylists;
    for (const auto &member : proposal.stickTrack.playlists) {
        if (std::find(names.begin(), names.end(), member.name) == names.end()) {
            names.push_back(member.name);
        }
    }
    return names;
}

bool proposalInRestoreScope(const MetadataRestoreProposal &proposal, const MetadataRestoreScope &scope)
{
    if (!scope.sourceKey.empty() && restoreSourceKey(proposal) != scope.sourceKey) {
        return false;
    }
    if (!scope.playlist.empty()) {
        const PlaylistChoice picked(scope.playlist, {});
        const auto &stored = proposal.storedPlaylists;
        const auto &onStick = proposal.stickTrack.playlists;
        if (std::find(stored.begin(), stored.end(), scope.playlist) == stored.end()
            && std::none_of(onStick.begin(), onStick.end(),
                            [&](const PlaylistMembership &member) { return picked.holds(member); })) {
            return false;
        }
    }
    return true;
}

std::vector<MetadataRestoreSource> restoreSources(const std::vector<MetadataRestoreProposal> &proposals)
{
    std::vector<MetadataRestoreSource> sources;
    std::map<std::string, std::size_t> indexByKey;
    for (const auto &proposal : proposals) {
        const std::string key = restoreSourceKey(proposal);
        auto found = indexByKey.find(key);
        if (found == indexByKey.end()) {
            MetadataRestoreSource source{key, proposal.storedFrom, 0};
            found = indexByKey.emplace(key, sources.size()).first;
            sources.push_back(std::move(source));
        }
        sources[found->second].proposalCount++;
        // As resolveRestoreSources() decided it, never recounted here:
        // after a save the rows left say nothing about the sticks whose
        // rows landed.
        sources[found->second].idNotRecorded =
            sources[found->second].idNotRecorded || proposal.sourceIdNotRecorded;
    }
    std::sort(sources.begin(), sources.end(), [](const MetadataRestoreSource &a, const MetadataRestoreSource &b) {
        return std::tie(a.label, a.key) < std::tie(b.label, b.key);
    });
    return sources;
}

std::map<std::string, int> restorePlaylistCounts(const std::vector<MetadataRestoreProposal> &proposals,
                                                 const std::string &sourceKey)
{
    const MetadataRestoreScope scope{sourceKey, {}};
    PlaylistNames playlists;
    for (const auto &proposal : proposals) {
        if (proposalInRestoreScope(proposal, scope)) {
            playlists.count({proposal.stickTrack});
        }
    }
    std::map<std::string, int> counts;
    for (const auto &proposal : proposals) {
        if (!proposalInRestoreScope(proposal, scope)) {
            continue;
        }
        std::set<std::string> names = playlists.named(proposal.stickTrack.playlists);
        // The backup keeps the path alone: of two on the stick that read so
        // it is not known which, and the track is under neither by it.
        for (const auto &name : proposal.storedPlaylists) {
            if (!playlists.shared(name)) {
                names.insert(name);
            }
        }
        for (const auto &name : names) {
            counts[name]++;
        }
    }
    return counts;
}

}  // namespace seabass::domain
