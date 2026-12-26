// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"

#include <algorithm>
#include <cmath>
#include <optional>
#include <stdexcept>

#include <djinterop/djinterop.hpp>

#include "application/ports/cancellation_token.hpp"
#include "infrastructure/audio/mp3_lead_in_reader.hpp"
#include "infrastructure/engine/engine_cue_label.hpp"
#include "infrastructure/engine/engine_cue_timeline.hpp"
#include "infrastructure/engine/rekordbox_key_parser.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/work_counters.hpp"

namespace seabass::infrastructure::engine
{

namespace
{

constexpr int HotCueSlotCount = 8;

// Engine's own colour for a pad, for a cue or loop that brings none.
// Measured on WHALESHARK2 (2026-10-02) from the cues Engine OS itself
// labelled "Cue N" / "Loop N": pad 1 yellow, 2 orange, 3 purple, 4 red.
// No sample for pads 5 to 8 on that stick, so those repeat the four:
// visible is what matters here, not which shade.
djinterop::pad_color defaultPadColor(int slot)
{
    static const djinterop::pad_color palette[4] = {
        {0xF4, 0xD3, 0x38, 0xFF},
        {0xEF, 0x81, 0x30, 0xFF},
        {0xAA, 0x55, 0xC4, 0xFF},
        {0xCE, 0x32, 0x39, 0xFF},
    };
    return palette[((slot - 1) % 4 + 4) % 4];
}

// A pad's colour, never without one. The Prime 4 does not show a saved
// loop whose colour has alpha 0, and a hot cue is the same kind of
// record: on WHALESHARK2 (2026-10-02) two hot loops synced from rekordbox
// without a colour sat in the blob, byte for byte like the player's own
// but for the colour, and the Saved Loops bank stayed empty; the same
// loops with the pad's default colour showed. So a cue with no colour,
// or rekordbox's black (its "no colour"), takes Engine's default for the
// pad. The reader maps alpha 0 back to no colour, so nothing here is
// compared against anything (colour never is).
djinterop::pad_color padColor(const std::string &color, int slot)
{
    if (color.size() == 7 && color[0] == '#' && color != "#000000") {
        auto hexByte = [&](size_t pos) {
            return static_cast<std::uint8_t>(std::stoi(color.substr(pos, 2), nullptr, 16));
        };
        return djinterop::pad_color{hexByte(1), hexByte(3), hexByte(5), 0xFF};
    }
    return defaultPadColor(slot);
}

}  // namespace

LibdjinteropEngineCueWriter::LibdjinteropEngineCueWriter(std::string engineLibraryPath)
    : m_engineLibraryPath(std::move(engineLibraryPath))
    , m_leadInSource([](const std::string &file) { return audio::readMp3LeadIn(file); })
{
}

djinterop::database &LibdjinteropEngineCueWriter::database()
{
    if (!m_database) {
        WorkCounters::instance().noteEngineDatabaseOpen();
        m_database = djinterop::engine::load_database(m_engineLibraryPath);
    }
    return *m_database;
}

void LibdjinteropEngineCueWriter::writeAnnotation(const std::string &trackSourceId,
                                                    const std::optional<int> &stars,
                                                    const std::optional<std::string> &comment)
{
    if (!stars && !comment) {
        return;
    }

    auto &db = database();
    auto track = db.track_by_id(std::stoll(trackSourceId));
    if (!track) {
        throw std::runtime_error("no Engine track with id=" + trackSourceId);
    }

    if (stars && *stars > 0) {
        // Engine stores 0 to 100; domain::Track carries 0 to 5, which is
        // what every reader normalises to. Twenty per star, so three
        // stars is 60 and the value round-trips through the reader's own
        // division unchanged.
        track->set_rating(*stars * 20);
    }
    // A zero is deliberately not written. Engine has one value for
    // "unrated" and for "rated zero stars", and the reader maps anything
    // <= 0 back to no rating at all -- so writing a 0 would not store a
    // zero-star rating, it would clear the field and then be offered
    // again by the next scan, for ever. Same distinction export.pdb
    // cannot make; see docs/metadata-backup-plan.md. No reader stores a
    // 0 today (they all guard on > 0), so this is a guard against a
    // future one rather than a live case.
    if (comment) {
        track->set_comment(*comment);
    }
}

void LibdjinteropEngineCueWriter::writeHotCues(const std::string &trackSourceId,
                                                const std::vector<domain::CuePoint> &cues)
{
    writeCues(trackSourceId, cues, std::nullopt);
}

void LibdjinteropEngineCueWriter::writeHotCuesAtSampleRate(const std::string &trackSourceId,
                                                            const std::vector<domain::CuePoint> &cues,
                                                            double sampleRateHz)
{
    if (!(sampleRateHz > 0.0)) {
        throw std::invalid_argument("writeHotCuesAtSampleRate: no sample rate for track id=" + trackSourceId);
    }
    writeCues(trackSourceId, cues, sampleRateHz);
}

std::string LibdjinteropEngineCueWriter::audioFileOf(djinterop::track &track) const
{
    std::string relative;
    try {
        relative = track.relative_path();
    } catch (const std::exception &) {
        // No path names no file.
    }
    if (relative.empty()) {
        return {};
    }
    const std::string &audioRoot = m_audioRoot.empty() ? m_engineLibraryPath : m_audioRoot;
    return pathToUtf8((pathFromUtf8(audioRoot) / pathFromUtf8(relative)).lexically_normal());
}

double LibdjinteropEngineCueWriter::rateForUnratedRow(djinterop::track &track) const
{
    // As the reader does, with the same guess in the end: a cue that was
    // read from this row goes back to the sample it came from.
    if (const std::string file = audioFileOf(track); m_sampleRateSource && !file.empty()) {
        try {
            const std::optional<double> rate = m_sampleRateSource(file);
            if (rate && std::isfinite(*rate) && *rate > 0.0) {
                return *rate;
            }
        } catch (const application::OperationCancelled &) {
            throw;
        } catch (const std::exception &) {
            // It cannot say.
        }
    }
    return 44100.0;
}

double LibdjinteropEngineCueWriter::shiftMsOf(djinterop::track &track)
{
    const std::string filePath = audioFileOf(track);
    if (filePath.empty() || !m_leadInSource) {
        return 0.0;
    }
    return shiftsCueTimeline(filePath, {}) ? engineCueShiftMs(m_leadInSource(filePath)) : 0.0;
}

double LibdjinteropEngineCueWriter::cueTimelineShiftMs(const std::string &trackSourceId)
{
    auto track = database().track_by_id(std::stoll(trackSourceId));
    if (!track) {
        throw std::runtime_error("no Engine track with id=" + trackSourceId);
    }
    return shiftMsOf(*track);
}

void LibdjinteropEngineCueWriter::writeCues(const std::string &trackSourceId,
                                             const std::vector<domain::CuePoint> &cues,
                                             std::optional<double> knownSampleRate)
{
    auto &db = database();

    auto track = db.track_by_id(std::stoll(trackSourceId));
    if (!track) {
        throw std::runtime_error("no Engine track with id=" + trackSourceId);
    }

    // The caller's rate when it read one from the file. Otherwise the
    // row's: some tracks' sample_rate() throws even though set_hot_cues()
    // below works fine (same libdjinterop decoder quirk documented in the
    // Engine reader: it lives in a different blob than the one hot cues
    // use), and a stored 0 is no rate. Then the file's.
    std::optional<double> rowRate = knownSampleRate;
    if (!rowRate) {
        try {
            rowRate = track->sample_rate();
        } catch (const std::exception &) {
            // Unreadable is no rate.
        }
    }
    const double sampleRate =
        rowRate && std::isfinite(*rowRate) && *rowRate > 0.0 ? *rowRate : rateForUnratedRow(*track);

    // The cues arrive on rekordbox's timeline; an MP3's are moved back
    // onto Engine's (#50, engine_cue_timeline.hpp), by the shift the
    // reader adds for the same file. What the shift puts before Engine's
    // 0:
    //   - a hot cue is clamped to 0;
    //   - a loop's start is clamped to 0 and its end stays at the same
    //     audio instant, so the loop keeps its musical end and is that
    //     much shorter;
    //   - a loop that ends there too would be [0, 0], no loop at all (the
    //     waveform draws a loop only when its end is after its start),
    //     so it is left out and counted (loopsDroppedByLeadInShift());
    //   - a memory cue is left out and counted (see below), because
    //     Engine reads a main cue at 0 as no cue at all.
    // Create Engine Library applies the same rule (applyCuesToSnapshot).
    const double shiftMs = shiftMsOf(*track);
    const auto toSamples = [&](double rekordboxMs) { return std::max(0.0, (rekordboxMs - shiftMs) / 1000.0 * sampleRate); };

    std::vector<std::optional<djinterop::hot_cue>> slots(HotCueSlotCount);
    // Engine's hot loops are a separate 8-slot array (loop_at()/loops()),
    // indexed the same 1-8 way as hot_cues() but never the same array --
    // see libdjinterop_engine_reader.cpp's read-side comment on why a
    // slot can't hold both at once by Seabass's own design, enforced
    // here by construction: each cue below writes into exactly one of
    // these two arrays, and both are written in full (via set_hot_cues/
    // set_loops below), so a slot that used to be a hot cue and is now a
    // loop (or vice versa) is correctly cleared on its old side too.
    std::vector<std::optional<djinterop::loop>> loopSlots(HotCueSlotCount);
    // Engine has exactly one memory-style cue point ("Cue"), a plain
    // sample offset with no color/comment/multiplicity -- unlike
    // rekordbox's unlimited, independently colored/commented memory
    // cues. When more than one memory cue is being written, only the
    // earliest (by position) can be represented at all; the rest are
    // unavoidably lost in this direction, a real format limitation, not
    // a bug -- see libdjinterop_engine_reader.cpp's read-side comment.
    // Engine has no memory-loop concept at all (unlike rekordbox's ANLZ),
    // so a Kind::Memory cue with isLoop set can't be represented here
    // either -- treated the same as any other memory cue, its loop-out
    // is simply dropped, matching this format's genuine limitations.
    //
    // The earliest Engine can hold, not the earliest given: a memory cue
    // at 0:00 would be stored as offset 0, which Engine reads as no cue
    // (domain::engineCanHoldMemoryCue), so taking it would throw away a
    // later cue that could have been kept. The sync planner leaves such
    // cues out before they get here; this is the same rule, kept for
    // every other caller.
    std::optional<double> earliestMemoryCueMs;
    for (const auto &cue : cues) {
        if (cue.kind == domain::CuePoint::Kind::Memory) {
            // And one the lead-in shift puts at or before Engine's 0 is
            // as unrepresentable as one at 0:00. Not clamped like a hot
            // cue: clamped, it would be the "no cue" offset 0. Counted
            // instead (memoryCuesDroppedByLeadInShift()), since unlike a
            // cue at 0:00 it is a real cue the user set.
            if (!domain::engineCanHoldMemoryCue(cue)) {
                continue;
            }
            if (cue.positionMs - shiftMs <= 0.0) {
                ++m_memoryCuesDroppedByLeadInShift;
                if (m_drops) {
                    ++m_drops->memoryCues;
                }
                continue;
            }
            if (!earliestMemoryCueMs || cue.positionMs < *earliestMemoryCueMs) {
                earliestMemoryCueMs = cue.positionMs;
            }
            continue;
        }
        int slot = cue.hotCueNumber - 1;
        if (slot < 0 || slot >= HotCueSlotCount) {
            continue;
        }
        double startOffset = toSamples(cue.positionMs);
        if (cue.isLoop) {
            double endOffset = toSamples(cue.loopEndMs);
            // Only a loop the shift emptied: one handed in empty is
            // written as given, as before.
            if (endOffset <= startOffset && cue.loopEndMs > cue.positionMs) {
                ++m_loopsDroppedByLeadInShift;
                if (m_drops) {
                    ++m_drops->loops;
                }
                continue;
            }
            loopSlots[slot] = djinterop::loop{engineCueLabel(cue.comment), startOffset, endOffset, padColor(cue.color, slot + 1)};
        } else {
            slots[slot] = djinterop::hot_cue{engineCueLabel(cue.comment), startOffset, padColor(cue.color, slot + 1)};
        }
    }

    // set_loops() writes the whole 8-slot array without reading the old
    // one. The reader falls back to "no loops" when a track's loop blob
    // does not decode, so a cue list built from that read would erase
    // every hot loop on the track here. Refuse instead: a write that
    // cannot see what it is replacing must not replace it.
    try {
        (void)track->loops();
    } catch (const std::exception &e) {
        throw std::runtime_error("the hot loops on track id=" + trackSourceId
                                 + " could not be read (" + e.what()
                                 + "); refusing to write cues, which would erase them");
    }
    track->set_hot_cues(slots);
    track->set_loops(loopSlots);
    // `cues` is the complete replacement set, the same contract every
    // CueWriter has, so no memory cue in it means the track has no main
    // cue any more -- not "leave whatever was there". Skipping the call
    // when the set was empty left the old main cue in place, which read
    // back as a memory cue the caller had just removed. Engine stores
    // "no main cue" as sample offset 0 (see the reader: main_cue() maps 0
    // back to nothing), which is what set_main_cue(nullopt) writes.
    track->set_main_cue(earliestMemoryCueMs
                            ? std::optional<double>(toSamples(*earliestMemoryCueMs))
                            : std::nullopt);
}

void LibdjinteropEngineCueWriter::setLastPlayedAt(const std::string &trackSourceId,
                                                  std::chrono::system_clock::time_point when)
{
    auto &db = database();
    auto track = db.track_by_id(std::stoll(trackSourceId));
    if (!track) {
        throw std::runtime_error("no Engine track with id=" + trackSourceId);
    }
    track->set_last_played_at(when);
}

void LibdjinteropEngineCueWriter::propagateMissingFields(const std::string &trackSourceId,
                                                           std::optional<double> bpm, std::optional<std::string> key)
{
    if (!bpm && !key) {
        return;
    }
    auto &db = database();
    auto track = db.track_by_id(std::stoll(trackSourceId));
    if (!track) {
        throw std::runtime_error("no Engine track with id=" + trackSourceId);
    }
    if (bpm) {
        track->set_bpm(*bpm);
    }
    if (key) {
        // Reuses the exact same string->musical_key parser
        // EngineLibraryCreator already relies on, so a key propagated
        // from a rekordbox-sourced donor round-trips through the same
        // pitch-class/mode matching a fresh rekordbox->Engine sync
        // would've used -- not a second, divergent parsing path.
        if (auto parsed = parseRekordboxKey(*key)) {
            track->set_key(*parsed);
        }
    }
}

}  // namespace seabass::infrastructure::engine
