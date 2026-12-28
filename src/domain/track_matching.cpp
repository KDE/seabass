// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/track_matching.hpp"

#include "domain/engine_pad_colours.hpp"

#include "domain/matching_policy.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <map>

namespace seabass::domain
{

namespace
{

// Preferences -> "Same duration within N sec is considered
// an exact match". 2 s unless the user says otherwise.
double durationToleranceSeconds()
{
    return MatchingPolicy::exactMatchSeconds();
}

std::vector<CuePoint> sortedCues(std::vector<CuePoint> cues)
{
    std::sort(cues.begin(), cues.end(), [](const CuePoint &a, const CuePoint &b) {
        if (a.kind != b.kind) {
            return a.kind < b.kind;
        }
        if (a.hotCueNumber != b.hotCueNumber) {
            return a.hotCueNumber < b.hotCueNumber;
        }
        // Cues before loops, so a loop is paired with a loop.
        if (a.isLoop != b.isLoop) {
            return b.isLoop;
        }
        return a.positionMs < b.positionMs;
    });
    return cues;
}

}  // namespace

std::string normalizeFilename(const std::string &filename)
{
    std::string result;
    result.reserve(filename.size());
    for (unsigned char c : filename) {
        if (!std::isspace(c)) {
            result.push_back(static_cast<char>(std::tolower(c)));
        }
    }
    return result;
}

bool accentsWrittenOtherwise(const std::string &a, const std::string &b)
{
    // One sign per character, another one for a combining accent (U+0300 to
    // U+036F, "\xCC\x80" to "\xCD\xAF").
    const auto accents = [](const std::string &text) {
        std::string signs;
        for (std::size_t i = 0; i < text.size(); ++i) {
            const auto c = static_cast<unsigned char>(text[i]);
            if ((c & 0xC0) == 0x80) {
                continue;
            }
            const bool combining =
                c == 0xCC || (c == 0xCD && i + 1 < text.size() && static_cast<unsigned char>(text[i + 1]) < 0xB0);
            signs.push_back(combining ? '^' : '.');
        }
        return signs;
    };
    return accents(a) != accents(b);
}

std::optional<std::size_t> spelledAs(const std::vector<std::string> &paths, const std::string &path)
{
    if (const auto exact = std::find(paths.begin(), paths.end(), path); exact != paths.end()) {
        return static_cast<std::size_t>(exact - paths.begin());
    }
    std::optional<std::size_t> found;
    for (std::size_t i = 0; i < paths.size(); ++i) {
        if (!accentsWrittenOtherwise(paths[i], path)) {
            if (found) {
                return std::nullopt;
            }
            found = i;
        }
    }
    return found;
}

std::optional<std::string> titleArtistKey(const Track &track)
{
    // \x1f (unit separator), not "|": a "|" is typeable, so title "A|B"
    // by "C" and title "A" by "B|C" packed to one key and one overwrote
    // the other's cue backup (#329). \x1f cannot be typed, but a tag can
    // still carry one, so it is taken out of both fields first: then the
    // two fields can never trade places across it.
    const auto withoutSeparator = [](std::string field) {
        field.erase(std::remove(field.begin(), field.end(), '\x1f'), field.end());
        return field;
    };
    const std::string title = withoutSeparator(track.title);
    const std::string artist = withoutSeparator(track.artist);
    if (title.empty() || artist.empty()) {
        return std::nullopt;
    }
    return normalizeFilename(title + "\x1f" + artist);
}

std::optional<std::string> pipeJoinedTitleArtistKey(const Track &track)
{
    if (track.title.empty() || track.artist.empty()) {
        return std::nullopt;
    }
    return normalizeFilename(track.title + "|" + track.artist);
}

std::vector<std::pair<const Track *, const Track *>> matchTracks(const std::vector<Track> &a,
                                                                   const std::vector<Track> &b, MatchScope scope,
                                                                   const StickFiles *files)
{
    std::map<std::string, const Track *> bByFilePath;
    std::map<std::string, std::vector<const Track *>> bByTitleArtist;
    std::map<std::string, std::vector<const Track *>> bByFilename;
    // How many tracks on side `a` share each key, so an unknown length can
    // tell a key that names one track from one that names two (see below).
    std::map<std::string, int> aCountByTitleArtist;
    std::map<std::string, int> aCountByFilename;
    for (const auto &track : a) {
        if (auto key = titleArtistKey(track)) {
            aCountByTitleArtist[*key]++;
        }
        aCountByFilename[normalizeFilename(track.filename)]++;
    }
    for (const auto &track : b) {
        if (!track.filePath.empty()) {
            // first-wins if somehow more than one row on this side
            // resolves to the same path -- not expected in practice, and
            // any candidate is as good as another for propagating cues.
            bByFilePath.emplace(track.filePath, &track);
        }
        if (auto key = titleArtistKey(track)) {
            bByTitleArtist[*key].push_back(&track);
        }
        bByFilename[normalizeFilename(track.filename)].push_back(&track);
    }
    // Path keys, counted on both sides: see StickFiles.
    std::map<std::string, std::vector<const Track *>> bByPathKey;
    std::map<std::string, int> aCountByPathKey;
    if (files) {
        for (const auto &track : a) {
            if (!track.filePath.empty()) {
                aCountByPathKey[files->pathKey(track.filePath)]++;
            }
        }
        for (const auto &track : b) {
            if (!track.filePath.empty()) {
                bByPathKey[files->pathKey(track.filePath)].push_back(&track);
            }
        }
    }

    std::vector<std::pair<const Track *, const Track *>> matches;
    for (const auto &trackA : a) {
        // Exact resolved file path is the strongest possible signal --
        // the two rows describe the same physical file on the same
        // stick, regardless of which catalog's database is doing the
        // describing, so no metadata/duration check is needed at all.
        // Confirmed on real data to be dramatically more complete than
        // the metadata heuristic below: 100% of rekordbox tracks matched
        // their Engine counterpart by path, vs. ~94% by title+artist+
        // duration even after fixing that heuristic's own duration-0 bug.
        if (!trackA.filePath.empty()) {
            auto pathIt = bByFilePath.find(trackA.filePath);
            if (pathIt != bByFilePath.end()) {
                matches.emplace_back(&trackA, pathIt->second);
                continue;
            }
        }

        // Another spelling of the same file (#86). Only where the key names
        // one row on each side: a second row there may be another file on
        // a case-sensitive filesystem, or a second row for this one, and
        // picking between them is a guess. An `a` row that shares its key
        // with another `a` row is left too, so no `b` row is paired twice.
        //
        // Across libraries the filesystem has to confirm one file. Within
        // one stick it only must not say two files (#307): a stick can
        // hold one song twice (..._1.mp3 beside ....mp3), and when the
        // filesystem cannot tell (a spelling with no file behind it, a
        // catalog read without its audio) the name fallback below paired
        // the track with whichever twin row it reached first, so a grid
        // or cue set meant for one file landed on the other's row while
        // the player loaded the playlist's own row without it. The row
        // under the track's own path key is that file's row; only when
        // no row has that key may the fallback pick a twin.
        if (files && !trackA.filePath.empty()) {
            const std::string key = files->pathKey(trackA.filePath);
            const auto keyIt = bByPathKey.find(key);
            if (keyIt != bByPathKey.end() && keyIt->second.size() == 1 && aCountByPathKey[key] == 1) {
                const std::optional<bool> same = files->sameFile(trackA.filePath, keyIt->second.front()->filePath);
                if (same == true || (scope == MatchScope::OneStick && !same.has_value())) {
                    matches.emplace_back(&trackA, keyIt->second.front());
                    continue;
                }
            }
        }

        // Within one stick (MatchScope::OneStick), a row whose file is on
        // the stick is that file, and the other catalog does not list it:
        // nothing to match. Matching it by name instead paired an
        // Engine-only third copy of "Too Little Too Late" (10_...) with
        // OneLibrary's row for a different copy (28_...), and the sync
        // wrote the one file's cues onto the other (WHALESHARK2,
        // 2026-10-02). The name fallback below is then only for a row that
        // cannot be found by its file: no path at all, or a path with no
        // file behind it (the committed fixture has catalogs and no audio,
        // which is how it matches at all). Across libraries the fallback
        // is the whole point and stays as it was: applying this rule there
        // halved what Metadata Restore could match from another stick.
        if (scope == MatchScope::OneStick && !trackA.filePath.empty() && trackA.fileSizeBytes > 0) {
            continue;
        }

        const std::vector<const Track *> *candidates = nullptr;
        // The key names exactly one track on each side. Only then may a
        // length that cannot be read stand aside -- see the loop below.
        bool unambiguous = false;

        if (auto key = titleArtistKey(trackA)) {
            auto it = bByTitleArtist.find(*key);
            if (it != bByTitleArtist.end()) {
                candidates = &it->second;
                unambiguous = it->second.size() == 1 && aCountByTitleArtist[*key] == 1;
            }
        }
        // No filename is no key, as no title or artist is (#63): every row
        // without one sat under "", and a track new to the other side was
        // paired with whichever of them had a length within the window.
        // The metadata store, which this preview is meant to agree with,
        // has never matched on an empty filename.
        const std::string name = normalizeFilename(trackA.filename);
        if (!candidates && !name.empty()) {
            auto it = bByFilename.find(name);
            if (it != bByFilename.end()) {
                candidates = &it->second;
                unambiguous = it->second.size() == 1 && aCountByFilename[name] == 1;
            }
        }
        if (!candidates) {
            continue;
        }

        for (const auto *trackB : *candidates) {
            // durationSeconds == 0 means "unreadable": the same convention
            // used throughout Track's own fields, not a real zero-length
            // track.
            //
            // Two real lengths have to agree. That is what tells a radio
            // edit from an extended mix filed under one artist and title.
            //
            // A length that cannot be read cannot be compared, so it only
            // stands aside when there is nothing to tell apart: the key
            // names exactly one track on each side. Under a key that names
            // two -- the radio edit and the extended mix, on either side --
            // an unknown length matches nothing, because matching anyway
            // would hand one of them the other's cues.
            //
            // Not stricter than that, although every read now fills
            // missing lengths from the audio file itself
            // (infrastructure::audio::fillTrackDurations, run by
            // LibraryCatalogCache and the CLI). The fill cannot always
            // run: a build without QtMultimedia probes nothing, and a
            // stick missing its audio has nothing to probe. On the
            // committed fixture, which has catalogs and no audio, refusing
            // every unknown length took matching from 1161 tracks to 188.
            //
            // The exact-path branch above is untouched: two rows naming
            // the same file on the same stick are one track with nothing
            // to compare.
            bool bothDurationsKnown = trackA.durationSeconds > 0.0 && trackB->durationSeconds > 0.0;
            bool agree = bothDurationsKnown
                ? std::abs(trackA.durationSeconds - trackB->durationSeconds) <= durationToleranceSeconds()
                : unambiguous;
            if (agree) {
                matches.emplace_back(&trackA, trackB);
                break;  // one match per `a` track is enough for propagating cues
            }
        }
    }
    return matches;
}

std::vector<CuePoint> keepExistingColours(std::vector<CuePoint> incoming, const std::vector<CuePoint> &existing,
                                          double toleranceMs)
{
    for (CuePoint &cue : incoming) {
        if (!cue.color.empty()) {
            continue;  // it brought its own
        }
        for (const CuePoint &had : existing) {
            if (had.color.empty() || had.kind != cue.kind) {
                continue;
            }
            // Engine reads hot cues and hot loops into the same slot
            // numbers, so the slot alone would let a loop's colour land
            // on the cue that shares its number.
            //
            // A memory cue is its place: a loop whose out point moved is
            // another loop, and takes no colour from this one.
            const bool sameCue = cue.kind == CuePoint::Kind::Hot
                ? had.isLoop == cue.isLoop && had.hotCueNumber == cue.hotCueNumber
                : sameCuePlace(had, cue, toleranceMs);
            if (sameCue) {
                cue.color = had.color;
                break;
            }
        }
    }
    return incoming;
}

std::vector<CuePoint> keepColoursOverEngineOwn(std::vector<CuePoint> incoming, const std::vector<CuePoint> &existing)
{
    for (CuePoint &cue : incoming) {
        if (cue.kind != CuePoint::Kind::Hot || cue.color.empty()) {
            continue;
        }
        const auto onPad = [&](const CuePoint &other, bool loop) {
            return other.kind == CuePoint::Kind::Hot && other.hotCueNumber == cue.hotCueNumber && other.isLoop == loop;
        };
        const CuePoint *had = nullptr;
        for (const CuePoint &other : existing) {
            if (onPad(other, cue.isLoop)) {
                had = &other;
                break;
            }
            // A cue in a loop's place, or a loop in a cue's: only when the
            // one that was there does not stay beside it.
            if (onPad(other, !cue.isLoop)
                && std::none_of(incoming.begin(), incoming.end(),
                                [&](const CuePoint &stays) { return onPad(stays, other.isLoop); })) {
                had = &other;
            }
        }
        if (had != nullptr
            && (isEngineDefaultPadColourHex(cue.hotCueNumber, cue.color)
                || cue.color == engineShadeOfPaletteColour(had->paletteCode))) {
            // rekordbox's black is its "no colour", which is not written.
            cue.color = had->color == "#000000" ? std::string() : had->color;
        }
    }
    return incoming;
}

namespace
{

// A colour a DJ gave the cue: not none, not black, and on Engine's side not
// the pad's default.
bool isChosenColour(const CuePoint &cue, bool onEngine)
{
    return !cue.color.empty() && cue.color != "#000000"
        && !(onEngine && cue.kind == CuePoint::Kind::Hot && isEngineDefaultPadColourHex(cue.hotCueNumber, cue.color));
}

// The one of `cues` that is `cue`: same kind, pad and place. Null: none is.
const CuePoint *sameCueAmong(const std::vector<CuePoint> &cues, const CuePoint &cue, double toleranceMs)
{
    const CuePoint *found = nullptr;
    for (const CuePoint &other : cues) {
        if (other.kind != cue.kind || (cue.kind == CuePoint::Kind::Hot && other.hotCueNumber != cue.hotCueNumber)
            || !sameCuePlace(other, cue, toleranceMs)) {
            continue;
        }
        if (found == nullptr || std::abs(other.positionMs - cue.positionMs) < std::abs(found->positionMs - cue.positionMs)) {
            found = &other;
        }
    }
    return found;
}

}  // namespace

std::vector<CuePoint> bringNamesAndColours(std::vector<CuePoint> written, const std::vector<CuePoint> &fromSource,
                                           double toleranceMs, bool sourceIsEngine)
{
    for (CuePoint &cue : written) {
        const CuePoint *source = sameCueAmong(fromSource, cue, toleranceMs);
        if (source == nullptr) {
            continue;
        }
        if (isTypedCueName(*source)) {
            cue.comment = source->comment;
        }
        if (isChosenColour(*source, sourceIsEngine)) {
            cue.color = source->color;
            cue.paletteCode = source->paletteCode;
        }
    }
    return written;
}

std::vector<CuePoint> keepNamesAndColours(std::vector<CuePoint> written, const std::vector<CuePoint> &onTarget,
                                          double toleranceMs, bool targetIsEngine, bool sourceIsEngine,
                                          const std::function<LabelsBrought(const CuePoint &)> &brought)
{
    for (CuePoint &cue : written) {
        const LabelsBrought brings = brought(cue);
        cue.nameDecided = brings.name && isTypedCueName(cue);
        const CuePoint *had = sameCueAmong(onTarget, cue, toleranceMs);
        if (had == nullptr) {
            continue;
        }
        cue.comment = keptCueName(*had, cue);
        const bool takes = isChosenColour(cue, sourceIsEngine);
        if (isChosenColour(*had, targetIsEngine) ? !(takes && brings.color) : cue.color.empty()) {
            cue.color = had->color == "#000000" ? std::string() : had->color;  // black is none
            cue.paletteCode = had->paletteCode;
        }
    }
    return written;
}

bool cueSetsEqual(const std::vector<CuePoint> &a, const std::vector<CuePoint> &b, double toleranceMs)
{
    if (a.size() != b.size()) {
        return false;
    }
    auto sortedA = sortedCues(a);
    auto sortedB = sortedCues(b);
    for (size_t i = 0; i < sortedA.size(); ++i) {
        const auto &x = sortedA[i];
        const auto &y = sortedB[i];
        // comment is deliberately excluded: it's cosmetic label metadata,
        // not core cue data, and RekordboxCueWriter can't write it at all
        // (anlz_cue_codec.cpp always encodes len_comment=0) -- treating a
        // comment difference as a real mismatch made every Engine cue with
        // a label permanently reappear as "needs sync" after a ToRekordbox
        // apply, since no writer could ever make the comment fields agree.
        //
        // Colour takes no part, in any form. It is decoration, and every
        // player keeps and draws it its own way: a shade, a palette index,
        // or none at all, as on Engine's main cue. What makes two cues the
        // same cue is the slot, the kind and the position.
        //
        // Comparing it made a cue in the right slot at the right place a
        // disagreement: a conflict to resolve, an offer to write, a row
        // that never settled. That included a colour on one side and none
        // on the other, which listed whole libraries (every hot cue a
        // OneLibrary export left bare) on Sync Cue Points as conflicts.
        //
        // Colours are still carried, just never compared: a cue written
        // for any other reason keeps or takes its colour
        // (keepExistingColours, and RekordboxCueWriter encoding a new one).
        //
        // A loop is only ever the same as a loop, and only when it ends
        // where the other does: a loop and a cue on one pad, or two loops
        // whose out points differ, used to pass here as one cue, so a
        // backup, a restore or a merge kept one and dropped the other.
        if (x.kind != y.kind || x.hotCueNumber != y.hotCueNumber) {
            return false;
        }
        if (!sameCuePlace(x, y, toleranceMs)) {
            return false;
        }
    }
    return true;
}

std::optional<std::vector<CuePoint>> cuesMovedToPlacesOf(const std::vector<CuePoint> &existing,
                                                         const std::vector<CuePoint> &incoming, double toleranceMs,
                                                         double offsetMs, double withinMs)
{
    if (!cueSetsEqual(existing, incoming, toleranceMs)) {
        return std::nullopt;
    }
    std::vector<CuePoint> moved = sortedCues(existing);
    const std::vector<CuePoint> places = sortedCues(incoming);
    for (size_t i = 0; i < moved.size(); ++i) {
        const bool apart = std::abs(moved[i].positionMs - offsetMs - places[i].positionMs) <= withinMs
            && (!moved[i].isLoop || std::abs(moved[i].loopEndMs - offsetMs - places[i].loopEndMs) <= withinMs);
        if (!apart) {
            return std::nullopt;
        }
    }
    for (size_t i = 0; i < moved.size(); ++i) {
        moved[i].takePlaceOf(places[i]);
    }
    return moved;
}

std::optional<std::vector<CuePoint>> cuesWithMisreadTimingCorrected(const Track &incoming,
                                                                    const std::vector<CuePoint> &incomingCues,
                                                                    const std::vector<CuePoint> &storedCues,
                                                                    std::optional<double> storedShiftMs,
                                                                    double toleranceMs)
{
    if (incoming.format != "engine" || !incoming.engineCuesOnRekordboxTimeline || !storedShiftMs
        || storedCues.empty() || anyCueAtAGuess(incomingCues)) {
        return std::nullopt;
    }
    return cuesMovedToPlacesOf(storedCues, incomingCues, toleranceMs, *storedShiftMs, MisreadCueWithinMs);
}

}  // namespace seabass::domain
