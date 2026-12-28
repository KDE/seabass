// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <cassert>
#include <cctype>
#include <iostream>
#include <optional>

#include "domain/track_matching.hpp"

using namespace seabass::domain;

int main()
{
    // normalizeFilename: case-insensitive, whitespace-insensitive.
    {
        assert(normalizeFilename("Song.mp3") == normalizeFilename("song.mp3"));
        assert(normalizeFilename("My Song.mp3") == normalizeFilename("MySong.mp3"));
        assert(normalizeFilename("a.mp3") != normalizeFilename("b.mp3"));
        std::cout << "case 1 (normalizeFilename case/whitespace insensitive) OK\n";
    }

    // cueSetsEqual: identical sets, in a different order, are still equal.
    {
        std::vector<CuePoint> a = {
            CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", "drop"},
            CuePoint{CuePoint::Kind::Hot, 2, 5000.0, "#00FF00", "break"},
        };
        std::vector<CuePoint> b = {
            CuePoint{CuePoint::Kind::Hot, 2, 5000.0, "#00FF00", "break"},
            CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", "drop"},
        };
        assert(cueSetsEqual(a, b));
        std::cout << "case 2 (cueSetsEqual ignores order) OK\n";
    }

    // cueSetsEqual: different sizes are never equal.
    {
        std::vector<CuePoint> a = {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", ""}};
        std::vector<CuePoint> b = {};
        assert(!cueSetsEqual(a, b));
        std::cout << "case 3 (cueSetsEqual size mismatch -> false) OK\n";
    }

    // cueSetsEqual: the default tolerance is the 60 ms fallback of
    // domain/cue_tolerance.hpp, exclusive: the measured 52 ms decoder delay
    // is the same cue, 60 ms apart is two. A caller with a tempo passes
    // half a beat.
    {
        std::vector<CuePoint> a = {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", ""}};
        std::vector<CuePoint> withinTolerance = {CuePoint{CuePoint::Kind::Hot, 1, 1052.0, "#FF0000", ""}};
        std::vector<CuePoint> pastTolerance = {CuePoint{CuePoint::Kind::Hot, 1, 1060.0, "#FF0000", ""}};
        assert(cueSetsEqual(a, withinTolerance));
        assert(!cueSetsEqual(a, pastTolerance));
        assert(cueSetsEqual(a, pastTolerance, halfBeatMs(128.0)) && "60 ms is within half a beat at 128 BPM");
        std::cout << "case 4 (cueSetsEqual position tolerance boundary) OK\n";
    }

    // cueSetsEqual: kind/hotCueNumber mismatches always count, regardless of
    // position. Neither comment nor color is compared. comment because
    // RekordboxCueWriter cannot write one at all (anlz_cue_codec.cpp
    // always encodes an empty comment), so a comment difference made
    // Engine cues with a label reappear as "needs sync" forever, with no
    // writer able to settle it. color because it is extra information
    // about a cue rather than what the cue is: a cue in the same slot at
    // the same position in another shade is the same cue, and calling
    // that a disagreement put a permanent conflict on a pair nobody
    // needed to resolve. Colour is carried instead -- see
    // keepExistingColours below.
    {
        CuePoint base{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", "drop"};
        assert(!cueSetsEqual({base}, {CuePoint{CuePoint::Kind::Memory, 1, 1000.0, "#FF0000", "drop"}}));
        assert(!cueSetsEqual({base}, {CuePoint{CuePoint::Kind::Hot, 2, 1000.0, "#FF0000", "drop"}}));
        assert(cueSetsEqual({base}, {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#00FF00", "drop"}}));
        // No colour at all is no different: colour is decoration, kept by
        // each player its own way, and a hot cue coloured on one side and
        // bare on the other is the same cue. (It once counted, and listed
        // every hot cue a OneLibrary export left bare as a conflict.)
        assert(cueSetsEqual({base}, {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "", "drop"}}));
        assert(cueSetsEqual({CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "", "drop"}}, {base}) && "either way round");
        assert(cueSetsEqual({base}, {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", "break"}}));

        CuePoint memoryBase{CuePoint::Kind::Memory, 0, 7000.0, "#FF0000", ""};
        assert(cueSetsEqual({memoryBase}, {CuePoint{CuePoint::Kind::Memory, 0, 7000.0, "", ""}}));
        std::cout << "case 5 (cueSetsEqual: slot, kind and position decide; comment and colour do not) OK\n";
    }

    // Colour is not compared, so it has to be carried: a cue arriving
    // with none takes the colour the target already had for it, and one
    // arriving with a colour keeps its own. Silence is not an
    // instruction to erase.
    {
        const std::vector<CuePoint> existing = {
            CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", ""},
            CuePoint{CuePoint::Kind::Hot, 2, 5000.0, "#00FF00", ""},
            CuePoint{CuePoint::Kind::Memory, 0, 7000.0, "#0000FF", ""},
        };
        const std::vector<CuePoint> incoming = {
            CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "", ""},          // silent: inherits red
            CuePoint{CuePoint::Kind::Hot, 2, 5000.0, "#FFFF00", ""},   // brings its own
            CuePoint{CuePoint::Kind::Memory, 0, 7052.0, "", ""},       // same cue, 52 ms off
            CuePoint{CuePoint::Kind::Hot, 3, 9000.0, "", ""},          // nothing to inherit
        };
        const auto kept = keepExistingColours(incoming, existing);
        assert(kept.size() == 4);
        assert(kept[0].color == "#FF0000" && "an empty colour takes what was there");
        assert(kept[1].color == "#FFFF00" && "a real colour is never overwritten");
        assert(kept[2].color == "#0000FF" && "memory cues match by position, within the same tolerance");
        assert(kept[3].color.empty() && "and a cue the target never had stays as it is");
        std::cout << "case 5b (colour is carried across rather than fought over) OK\n";
    }

    // titleArtistKey: case/whitespace-insensitive, symmetric in what it
    // normalizes, and nullopt when either field is missing (too weak a
    // signal to match on).
    {
        Track a;
        a.title = "Song Title";
        a.artist = "The Artist";
        Track b;
        b.title = "song title";
        b.artist = "the artist";
        assert(titleArtistKey(a) == titleArtistKey(b));

        Track noTitle;
        noTitle.artist = "The Artist";
        assert(!titleArtistKey(noTitle).has_value());

        Track noArtist;
        noArtist.title = "Song Title";
        assert(!titleArtistKey(noArtist).has_value());

        Track differentArtist;
        differentArtist.title = "Song Title";
        differentArtist.artist = "Someone Else";
        assert(titleArtistKey(a) != titleArtistKey(differentArtist));
        std::cout << "case 6 (titleArtistKey normalization and missing-field handling) OK\n";
    }

    // A "|" in a title or artist must not make two tracks share a key
    // (#329): title "A|B" by "C" and title "A" by "B|C" are different
    // tracks, so their keys differ and matchTracks pairs neither.
    {
        Track pipeInTitle;
        pipeInTitle.filename = "one.mp3";
        pipeInTitle.title = "A|B";
        pipeInTitle.artist = "C";
        pipeInTitle.durationSeconds = 200.0;

        Track pipeInArtist;
        pipeInArtist.filename = "two.mp3";
        pipeInArtist.title = "A";
        pipeInArtist.artist = "B|C";
        pipeInArtist.durationSeconds = 200.0;

        assert(titleArtistKey(pipeInTitle) != titleArtistKey(pipeInArtist)
               && "a '|' in either field is not a key separator");

        Track samePipeInTitle;
        samePipeInTitle.filename = "other-name.mp3";
        samePipeInTitle.title = "A|B";
        samePipeInTitle.artist = "C";
        samePipeInTitle.durationSeconds = 200.0;
        assert(titleArtistKey(pipeInTitle) == titleArtistKey(samePipeInTitle)
               && "the same title and artist still match, separator included");

        const auto matches = matchTracks({pipeInTitle}, {pipeInArtist});
        assert(matches.empty() && "the two do not pair by title+artist");
        const auto selfMatches = matchTracks({pipeInTitle}, {samePipeInTitle});
        assert(selfMatches.size() == 1 && "a track still matches itself across spellings");
        std::cout << "case 6b (a '|' in a title or artist does not collide keys, #329) OK\n";
    }

    // A tag can carry the new separator itself: it is taken out of both
    // fields, so it cannot collide two tracks the way "|" did.
    {
        Track unitInTitle;
        unitInTitle.filename = "one.mp3";
        unitInTitle.title = std::string("A") + '\x1f' + "B";
        unitInTitle.artist = "C";
        Track unitInArtist;
        unitInArtist.filename = "two.mp3";
        unitInArtist.title = "A";
        unitInArtist.artist = std::string("B") + '\x1f' + "C";
        assert(titleArtistKey(unitInTitle) && titleArtistKey(unitInArtist));
        assert(titleArtistKey(unitInTitle) != titleArtistKey(unitInArtist)
               && "a separator inside a field is not a key separator");
        Track onlySeparator;
        onlySeparator.title = std::string(1, '\x1f');
        onlySeparator.artist = "C";
        assert(!titleArtistKey(onlySeparator) && "a field that is only the separator counts as empty");
        std::cout << "case 6c (the key separator inside a title or artist is taken out, #329) OK\n";
    }

    // matchTracks: title+artist is primary (filenames may legitimately
    // differ), filename is only a fallback when metadata is missing.
    {
        Track a1;
        a1.sourceId = "a1";
        a1.filename = "01 - song.mp3";
        a1.title = "Song";
        a1.artist = "Artist";
        a1.durationSeconds = 200.0;

        Track b1;
        b1.sourceId = "b1";
        b1.filename = "song (export).mp3";
        b1.title = "Song";
        b1.artist = "Artist";
        b1.durationSeconds = 200.5;

        std::vector<Track> as = {a1};
        std::vector<Track> bs = {b1};
        auto matches = matchTracks(as, bs);
        assert(matches.size() == 1);
        assert(matches[0].first->sourceId == "a1");
        assert(matches[0].second->sourceId == "b1");
        std::cout << "case 7 (matchTracks: title+artist match despite differing filenames) OK\n";
    }
    {
        Track a2;
        a2.sourceId = "a2";
        a2.filename = "same.mp3";
        a2.durationSeconds = 100.0;

        Track b2;
        b2.sourceId = "b2";
        b2.filename = "same.mp3";
        b2.durationSeconds = 100.0;

        std::vector<Track> as = {a2};
        std::vector<Track> bs = {b2};
        auto matches = matchTracks(as, bs);
        assert(matches.size() == 1);
        assert(matches[0].first->sourceId == "a2");
        assert(matches[0].second->sourceId == "b2");
        std::cout << "case 8 (matchTracks: filename fallback when metadata missing) OK\n";
    }

    // matchTracks: exact file path is decisive on its own, even when
    // title/artist/duration all differ wildly -- the two rows describe
    // the same physical file on the same stick, which is stronger
    // evidence than any metadata heuristic. Confirmed on real data: 100%
    // of rekordbox tracks matched their Engine counterpart by path,
    // vs. ~94% by title+artist+duration even after fixing that
    // heuristic's own duration-0 bug (see case 9 below).
    {
        Track a;
        a.sourceId = "a";
        a.filePath = "/stick/Contents/Artist/Song.mp3";
        a.title = "Totally Different Title";
        a.artist = "Totally Different Artist";
        a.durationSeconds = 200.0;

        Track b;
        b.sourceId = "b";
        b.filePath = "/stick/Contents/Artist/Song.mp3";
        b.title = "Not Even Close";
        b.artist = "Someone Else";
        b.durationSeconds = 45.0;

        std::vector<Track> as = {a};
        std::vector<Track> bs = {b};
        auto matches = matchTracks(as, bs);
        assert(matches.size() == 1);
        assert(matches[0].first->sourceId == "a");
        assert(matches[0].second->sourceId == "b");
        std::cout << "case 8b (matchTracks: exact file path match wins regardless of metadata) OK\n";
    }

    // matchTracks: a duration of 0 means "unreadable" (same fallback
    // convention as the rest of Track's fields), not a real zero-length
    // track. It cannot be compared, so it stands aside only when there is
    // nothing to tell apart: here the key names exactly one track on each
    // side, so the match holds. Found on real data as the dominant cause of
    // sync match failures (1207 of 1566 Engine tracks), and the committed
    // fixture -- catalogs without audio to fill lengths from -- still
    // depends on it (1161 matches, 188 if unknown lengths never matched).
    {
        Track engineTrack;
        engineTrack.sourceId = "engine1";
        engineTrack.title = "In My Head";
        engineTrack.artist = "Domek";
        engineTrack.durationSeconds = 0.0;  // unreadable, not "really 0 seconds"

        Track rekordboxTrack;
        rekordboxTrack.sourceId = "rb1";
        rekordboxTrack.title = "In My Head";
        rekordboxTrack.artist = "Domek";
        rekordboxTrack.durationSeconds = 462.0;

        std::vector<Track> engineTracks = {engineTrack};
        std::vector<Track> rekordboxTracks = {rekordboxTrack};
        auto matches = matchTracks(engineTracks, rekordboxTracks);
        assert(matches.size() == 1);
        std::cout << "case 9 (matchTracks: an unreadable duration under an unambiguous title+artist still matches) OK\n";
    }

    // ...but the same file is still the same file. Two rows naming one path
    // on one stick match with no comparison at all, so an unreadable
    // length on either side does not stand in the way.
    {
        Track engineTrack;
        engineTrack.sourceId = "engine1";
        engineTrack.title = "In My Head";
        engineTrack.artist = "Domek";
        engineTrack.filePath = "/media/RV2/Contents/Domek/In My Head.mp3";
        engineTrack.durationSeconds = 0.0;

        Track rekordboxTrack;
        rekordboxTrack.sourceId = "rb1";
        rekordboxTrack.title = "In My Head";
        rekordboxTrack.artist = "Domek";
        rekordboxTrack.filePath = "/media/RV2/Contents/Domek/In My Head.mp3";
        rekordboxTrack.durationSeconds = 462.0;

        std::vector<Track> engineTracks = {engineTrack};
        std::vector<Track> rekordboxTracks = {rekordboxTrack};
        auto matches = matchTracks(engineTracks, rekordboxTracks);
        assert(matches.size() == 1);
        assert(matches[0].first->sourceId == "engine1");
        assert(matches[0].second->sourceId == "rb1");
        std::cout << "case 9b (matchTracks: the same file path matches whatever either length reads) OK\n";
    }

    // ...and an unknown length does not match under a title+artist that
    // names two tracks. The radio edit and the extended mix share artist
    // and title; with one side's length unreadable there is nothing to say
    // which is which, and matching the first would hand it the other's
    // cues. Checked from both sides: the pair can be on either.
    {
        Track unknown;
        unknown.sourceId = "engine1";
        unknown.title = "In My Head";
        unknown.artist = "Domek";
        unknown.durationSeconds = 0.0;

        Track radioEdit;
        radioEdit.sourceId = "rb-radio";
        radioEdit.title = "In My Head";
        radioEdit.artist = "Domek";
        radioEdit.durationSeconds = 212.0;
        Track extendedMix = radioEdit;
        extendedMix.sourceId = "rb-extended";
        extendedMix.durationSeconds = 462.0;

        std::vector<Track> one = {unknown};
        std::vector<Track> two = {radioEdit, extendedMix};
        assert(matchTracks(one, two).empty());
        assert(matchTracks(two, one).empty());
        std::cout << "case 9c (matchTracks: an unreadable duration under a title+artist naming two tracks matches none) OK\n";
    }

    // Two real lengths still have to agree, however unambiguous the key.
    {
        Track engineTrack;
        engineTrack.sourceId = "engine1";
        engineTrack.title = "In My Head";
        engineTrack.artist = "Domek";
        engineTrack.durationSeconds = 212.0;
        Track rekordboxTrack = engineTrack;
        rekordboxTrack.sourceId = "rb1";
        rekordboxTrack.durationSeconds = 462.0;

        std::vector<Track> engineTracks = {engineTrack};
        std::vector<Track> rekordboxTracks = {rekordboxTrack};
        assert(matchTracks(engineTracks, rekordboxTracks).empty());
        std::cout << "case 9d (matchTracks: a unique key does not excuse two real lengths that disagree) OK\n";
    }

    // matchTracks: a genuine duration mismatch (both sides have a real
    // reading) still correctly rejects the match -- the fix above must
    // not turn into "always match on title+artist regardless of
    // duration."
    {
        Track a;
        a.sourceId = "a";
        a.title = "Song";
        a.artist = "Artist";
        a.durationSeconds = 200.0;

        Track b;
        b.sourceId = "b";
        b.title = "Song";
        b.artist = "Artist";
        b.durationSeconds = 45.0;  // a genuinely different-length track, e.g. an intro edit

        std::vector<Track> as = {a};
        std::vector<Track> bs = {b};
        auto matches = matchTracks(as, bs);
        assert(matches.empty());
        std::cout << "case 10 (matchTracks: a real duration mismatch still rejects the match) OK\n";
    }

    // matchTracks: no filename on either side is not a shared filename
    // (#63). A track whose artist and title the other side does not have
    // was paired with any row there that had no filename either and a
    // length within the window: Metadata Backup took three new tracks for
    // copies of one stored row of another recording.
    {
        Track stick;
        stick.sourceId = "stick";
        stick.title = "New Song";
        stick.artist = "New Artist";
        stick.durationSeconds = 300.0;

        Track stored;
        stored.sourceId = "stored";
        stored.title = "Other Song";
        stored.artist = "Other Artist";
        stored.durationSeconds = 301.0;

        std::vector<Track> as = {stick};
        std::vector<Track> bs = {stored};
        assert(matchTracks(as, bs).empty() && "an empty filename names no track");

        // Neither side with a title, and still no filename: nothing to match by.
        Track bareA = stick;
        bareA.title.clear();
        Track bareB = stored;
        bareB.title.clear();
        std::vector<Track> bareAs = {bareA};
        std::vector<Track> bareBs = {bareB};
        assert(matchTracks(bareAs, bareBs).empty() && "no key at all matches nothing");

        // The filename fallback itself still works when there is one.
        stick.filename = "Track.mp3";
        stored.filename = "track.mp3";
        std::vector<Track> named = {stick};
        std::vector<Track> namedStored = {stored};
        assert(matchTracks(named, namedStored).size() == 1 && "a shared filename still matches");
        std::cout << "case 10b (matchTracks: an empty filename is no key) OK\n";
    }

    // matchTracks, MatchScope::OneStick (#307): a stick holding one song
    // twice has two Engine rows for it, and a rekordbox track for one of
    // the two files pairs with the row of its own file -- another spelling
    // of the same path is that file -- not with whichever twin the
    // metadata fallback reaches first. Only when no row has that path may
    // a matched twin be used.
    {
        StickFiles files;
        files.pathKey = [](const std::string &p) {
            std::string key;
            key.reserve(p.size());
            for (unsigned char c : p) {
                key.push_back(static_cast<char>(std::tolower(c)));
            }
            return key;
        };
        // The filesystem cannot tell (a catalog read without its audio).
        files.sameFile = [](const std::string &, const std::string &) { return std::optional<bool>{}; };

        const auto song = [](const std::string &id, const std::string &relative, const std::string &filePath) {
            Track t;
            t.sourceId = id;
            t.filename = relative.substr(relative.rfind('/') + 1);
            t.filePath = filePath;
            t.title = "Song";
            t.artist = "Artist";
            t.durationSeconds = 200.0;
            return t;
        };
        // Two Engine rows for the two identical files; the twin first, so
        // the metadata fallback's first pick is the twin.
        std::vector<Track> engine = {
            song("e-twin", "Contents/02_X.mp3", "/stick/Contents/02_X.mp3"),
            song("e-own", "Contents/02_X-1.mp3", "/stick/Contents/02_X-1.mp3"),
        };
        // The rekordbox track for the second file, its path spelled in
        // another case.
        std::vector<Track> rekordbox = {
            song("r1", "contents/02_x-1.mp3", "/stick/contents/02_x-1.mp3"),
        };

        auto matches = matchTracks(rekordbox, engine, MatchScope::OneStick, &files);
        assert(matches.size() == 1);
        assert(matches[0].second->sourceId == "e-own" && "the row of the track's own file, not the twin's");

        // The files' sizes known (the same bytes on every row): the
        // OneStick name-skip must not stand in the way either.
        for (auto &t : engine) {
            t.fileSizeBytes = 19451704;
        }
        rekordbox[0].fileSizeBytes = 19451704;
        matches = matchTracks(rekordbox, engine, MatchScope::OneStick, &files);
        assert(matches.size() == 1);
        assert(matches[0].second->sourceId == "e-own" && "with sizes known, still the own file's row");

        // No row has the track's path: a matched twin may still be used.
        std::vector<Track> elsewhere = {
            song("r9", "contents/02_y-1.mp3", "/stick/contents/02_y-1.mp3"),
        };
        matches = matchTracks(elsewhere, engine, MatchScope::OneStick, &files);
        assert(matches.size() == 1 && "a track with no row of its own file still matches a twin");

        // Across libraries the own-path preference does not apply: paths
        // name files on different sticks there.
        matches = matchTracks(rekordbox, engine, MatchScope::AcrossLibraries, &files);
        assert(matches.size() == 1 && matches[0].second->sourceId == "e-twin"
               && "across libraries the metadata fallback still picks as before");

        // The filesystem's "two files" stands: a case-sensitive
        // filesystem can hold both spellings of one path as two files,
        // and those must not be paired by the key alone.
        files.sameFile = [](const std::string &, const std::string &) { return std::optional<bool>{false}; };
        matches = matchTracks(rekordbox, engine, MatchScope::OneStick, &files);
        assert(matches.empty() && "two files the filesystem says apart are not paired by their shared key");
        std::cout << "case 11 (OneStick: the own file's row wins over a twin) OK\n";

        // Compare Playlists' way (PlaylistDiffController::resolveIdentities,
        // #337): every path already replaced by its key before the call,
        // so the own file meets its row by path alone, with no StickFiles,
        // before the metadata fallback could reach the twin.
        for (auto &t : engine) {
            t.fileSizeBytes = 0;
            t.filePath = files.pathKey(t.filePath);
        }
        rekordbox[0].fileSizeBytes = 0;
        rekordbox[0].filePath = files.pathKey(rekordbox[0].filePath);
        matches = matchTracks(rekordbox, engine, MatchScope::OneStick);
        assert(matches.size() == 1 && matches[0].second->sourceId == "e-own"
               && "paths given as keys: the own file's row without StickFiles");
        std::cout << "case 11b (paths as keys: the own file's row without StickFiles) OK\n";
    }

    std::cout << "all cases passed\n";
    // A loop is only ever the same as a loop, with the same in AND out
    // point, the way Sync compares (domain::sameCuePlace). cueSetsEqual
    // took a loop on pad 2 and a cue at its start for one cue, and a loop
    // whose out point moved for the same loop, so a backup, a restore or a
    // merge kept one and dropped the other.
    {
        const CuePoint cue{CuePoint::Kind::Hot, 2, 23000.0, "", ""};
        const CuePoint loop{CuePoint::Kind::Hot, 2, 23000.0, "", "", true, 27000.0};
        const CuePoint longerLoop{CuePoint::Kind::Hot, 2, 23000.0, "", "", true, 31000.0};
        const CuePoint sameLoopRounded{CuePoint::Kind::Hot, 2, 23001.0, "", "", true, 27052.0};
        assert(!cueSetsEqual({cue}, {loop}) && "a loop is not the cue at its start");
        assert(!cueSetsEqual({loop}, {cue}) && "either way round");
        assert(!cueSetsEqual({loop}, {longerLoop}) && "a loop whose out point moved is another loop");
        assert(cueSetsEqual({loop}, {sameLoopRounded}) && "the measured roundings still hold, at both ends");

        const CuePoint memoryCue{CuePoint::Kind::Memory, 0, 52583.0, "", ""};
        const CuePoint memoryLoop{CuePoint::Kind::Memory, 0, 52583.0, "", "", true, 60000.0};
        assert(!cueSetsEqual({memoryCue}, {memoryLoop}) && "a memory loop is not a memory cue either");
        // Two cues and a loop on each side, sorted so a loop pairs with
        // a loop whatever the order.
        assert(cueSetsEqual({memoryLoop, memoryCue}, {memoryCue, memoryLoop}));
        std::cout << "case 5c (cueSetsEqual: a loop equals only a loop with the same in and out) OK\n";
    }

    // Half a beat when both tracks agree on a tempo, the fallback when not
    // (cueToleranceMsFor), the way Sync chooses.
    {
        assert(cueToleranceMsFor(128.0, 128.4) == halfBeatMs(128.2));
        assert(cueToleranceMsFor(128.0, 0.0) == CueFallbackToleranceMs && "one side without a tempo");
        assert(cueToleranceMsFor(128.0, 140.0) == CueFallbackToleranceMs && "two tempos");
        const CuePoint a{CuePoint::Kind::Hot, 1, 1000.0, "", ""};
        const CuePoint b{CuePoint::Kind::Hot, 1, 1100.0, "", ""};
        assert(cueSetsEqual({a}, {b}, cueToleranceMsFor(128.0, 128.0)) && "100 ms is within half a beat at 128");
        assert(!cueSetsEqual({a}, {b}, cueToleranceMsFor(0.0, 0.0)) && "and beyond the 60 ms fallback");
        std::cout << "case 5d (tempo-aware tolerance for the comparisons outside Sync) OK\n";
    }

    // keepExistingColours: a memory loop whose out point moved is another
    // loop, and takes no colour from this one.
    {
        const std::vector<CuePoint> existing = {
            CuePoint{CuePoint::Kind::Memory, 0, 7000.0, "#0000FF", "", true, 9000.0},
        };
        const std::vector<CuePoint> incoming = {
            CuePoint{CuePoint::Kind::Memory, 0, 7000.0, "", "", true, 12000.0},
            CuePoint{CuePoint::Kind::Memory, 0, 7000.0, "", "", true, 9001.0},
        };
        const auto kept = keepExistingColours(incoming, existing);
        assert(kept[0].color.empty() && "another loop: no colour carried");
        assert(kept[1].color == "#0000FF" && "the same loop: its colour carried");
        std::cout << "case 5e (keepExistingColours: a loop is its in and out point) OK\n";
    }

    // The two forms of an accent, and which name of a path has which (#474).
    {
        const std::string composed = "\xC3\xA9";     // é
        const std::string decomposed = "e\xCC\x81";  // e and the accent
        const std::string capital = "\xC3\x89";      // É
        assert(accentsWrittenOtherwise("Caf" + composed + ".mp3", "Caf" + decomposed + ".mp3"));
        assert(!accentsWrittenOtherwise("Caf" + composed + ".mp3", "CAF" + capital + ".mp3") && "only capitals");
        assert(!accentsWrittenOtherwise("Caf" + decomposed + ".mp3", "CAFE\xCC\x81.mp3") && "only capitals");
        assert(accentsWrittenOtherwise("Beyonc" + composed + "/Caf" + decomposed + ".mp3",
                                       "Beyonc" + decomposed + "/Caf" + composed + ".mp3")
               && "the folder's in one form and the file's in the other, and the reverse");
        std::cout << "case 7 (accentsWrittenOtherwise) OK\n";
    }

    // The name a kept cue has after a sync wrote another over it (#549).
    {
        struct
        {
            const char *had;
            const char *written;
            const char *undecided;  // no question asked, or the target's side picked
            const char *decided;    // the written cue's side picked
        } const rows[] = {
            {"Drop", "Break", "Drop", "Break"},
            {"Drop", "", "Drop", "Drop"},
            {"Drop", "Cue 3", "Drop", "Drop"},
            {"Drop", "1.1Bars", "Drop", "Drop"},
            {"", "Break", "Break", "Break"},
            {"Cue 3", "Break", "Break", "Break"},
            {"1.1Bars", "Break", "Break", "Break"},
            {"", "1.1Bars", "1.1Bars", "1.1Bars"},
            {"Cue 3", "12.4Bars", "12.4Bars", "12.4Bars"},
            {"1.1Bars", "5.2Bars", "1.1Bars", "1.1Bars"},
            {"Cue 3", "", "Cue 3", "Cue 3"},
            {"", "Cue 3", "", ""},
            {"Cue 4", "Break", "Cue 4", "Break"},  // not what Engine calls pad 3
            {"1.Bars", "Break", "1.Bars", "Break"},
            {"1.1Bars!", "Break", "1.1Bars!", "Break"},
            {"x.1Bars", "Break", "x.1Bars", "Break"},
        };
        for (const auto &row : rows) {
            for (const bool decided : {false, true}) {
                const CuePoint had{CuePoint::Kind::Hot, 3, 1000.0, "", row.had};
                CuePoint written{CuePoint::Kind::Hot, 3, 1000.0, "", row.written};
                written.nameDecided = decided;
                const std::string name = keptCueName(had, written);
                if (name != (decided ? row.decided : row.undecided)) {
                    std::cerr << "\"" << row.written << "\" over \"" << row.had << "\"" << (decided ? ", decided" : "")
                              << ": \"" << name << "\"\n";
                    return 1;
                }
            }
        }
        // Engine's loop 2, which a sync put on pad 3.
        CuePoint loop{CuePoint::Kind::Hot, 3, 1000.0, "", "Loop 2", true, 2000.0};
        if (isTypedCueName(loop) || !isTypedCueName(CuePoint{CuePoint::Kind::Hot, 3, 1000.0, "", "Loop 2"})) {
            std::cerr << "Loop 2 on pad 3\n";
            return 1;
        }
        std::cout << "case 8 (the name a kept cue has) OK\n";
    }

    // The colour a kept cue has: the picked side's when somebody chose one
    // there. None, black and Engine's own colour for the pad are no choice.
    {
        const std::string engines = "#AA55C4";
        const struct { const char *had; std::string written; bool brought; const char *kept; bool engine = true; } rows[] = {
            {"#00FF00", "#0000FF", true, "#0000FF"}, {"#00FF00", "#0000FF", false, "#00FF00"},
            {"#00FF00", "", true, "#00FF00"},        {"#00FF00", "#000000", true, "#00FF00"},
            {"#00FF00", engines, true, "#00FF00"},   {"#000000", "", true, ""},
            {"", "#0000FF", false, "#0000FF"},       {"#00FF00", engines, true, engines.c_str(), false},
        };
        for (const auto &row : rows) {
            const std::vector<CuePoint> had = {{CuePoint::Kind::Hot, 3, 1000.0, row.had, ""}};
            const auto kept = keepNamesAndColours({{CuePoint::Kind::Hot, 3, 1000.0, row.written, ""}}, had, 5.0, false, row.engine,
                                                  [&](const CuePoint &) { return LabelsBrought{true, row.brought}; });
            if (kept.size() != 1 || kept[0].color != row.kept) {
                std::cerr << "\"" << row.written << "\" over \"" << row.had << "\"" << (row.brought ? ", picked" : "")
                          << ": \"" << kept[0].color << "\"\n";
                return 1;
            }
        }
        std::cout << "case 9 (the colour a kept cue has) OK\n";
    }

    return 0;
}
