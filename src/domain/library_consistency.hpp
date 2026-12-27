// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "domain/track.hpp"

namespace seabass::domain
{

// One row in a single catalog (rekordbox, Engine, or OneLibrary) whose
// backing audio file no longer exists on disk, classified by whether a
// healthy same-catalog duplicate can absorb it. Never crosses catalogs,
// see LibraryConsistencyChecker::check()'s own comment.
struct LibraryConsistencyIssue
{
    enum class Kind {
        // A healthy sibling exists, and any cues the broken row(s) carry
        // either already match the survivor's or can be added to it
        // unambiguously, safe to auto-repair: write survivorCues onto
        // the survivor (if non-empty) and remove every track in
        // brokenGroup.
        Repairable,
        // A healthy sibling exists, but it and a broken row have
        // genuinely different cues, same "never guess" stance as
        // DuplicateCueConsolidator's own Conflict case. Needs a human.
        Conflict,
        // No healthy sibling found anywhere in this catalog. The
        // track is gone from this catalog entirely (covers both a lone
        // broken row with no match, and a group where every copy is
        // broken).
        Missing,
        // Repairable by the cues, but the scan found the repair cannot be
        // done safely in another catalog the same file is in, and why is in
        // heldBack: OneLibrary's entry of the copy to keep is missing,
        // belongs to another file or cannot be read (#444). Never staged by
        // Repair All. Set by the page's scan (#444), or by check() where the
        // copy to keep is one of its unsure tracks (#477).
        Held,
        // Several healthy files could replace the missing one and none is
        // the only one with its name and size (#449). No survivor until
        // the person chooses: chooseCopy().
        ChooseCopy,
    };

    Kind kind = Kind::Missing;
    std::vector<Track> brokenGroup;      // every broken-file row folded into this issue
    std::optional<Track> survivor;       // set for Repairable/Conflict
    std::vector<CuePoint> survivorCues;  // set only when the survivor needs a cue write
    std::string survivorCuesFrom;        // sourceId of the row survivorCues were read from
    // Conflict only: not because the cues differ, but because a broken
    // row's cues would have to cross to the survivor's file, and a file
    // that is gone cannot be lined up with another.
    bool cuesCannotBeLinedUp = false;
    // Held only: why, in the words the page shows.
    std::string heldBack;
    // The healthy files that could replace the missing one, each with all
    // its rows. Set whenever there is a healthy sibling.
    std::vector<std::vector<Track>> copies;
    // Beside copies: why keeping that one would be held back (#444), empty
    // where it would not. Filled by the page's scan, never by check().
    std::vector<std::string> copiesHeldBack;
    // Beside copies, from check(): why the file of that one is not known to be
    // there (#477), empty where it is. Keeping it is held back, whatever the
    // cues say.
    std::vector<std::string> copiesUnsure;
};

// A row whose file could not be looked at, or whose name a Mac cannot tell or
// open, with why, in the words the page shows (#477).
struct UnsureTrack
{
    Track track;
    std::string why;
};

// Pure classification: no filesystem or database access. Callers split a
// single catalog's own track list into healthyTracks (backing file
// confirmed present) and brokenTracks (confirmed missing) themselves.
// Domain code in this project never touches the filesystem directly, see
// gui/library_consistency_controller.cpp for that split. Call this once
// per catalog (rekordbox tracks against rekordbox tracks, etc.). Never
// pass tracks from two different catalogs together, since a healthy
// rekordbox copy says nothing about whether a broken Engine row is safe
// to repair.
class LibraryConsistencyChecker
{
public:
    // pathKey says which spellings of a path are one file
    // (application::normalizedPathKey); unset, only equal ones are.
    // unsureTracks are in no issue themselves, and each is still a copy: a
    // missing row beside one is Held, never Missing, which offers to delete.
    static std::vector<LibraryConsistencyIssue>
    check(const std::vector<Track> &healthyTracks, const std::vector<Track> &brokenTracks,
          const std::function<std::string(const std::string &)> &pathKey = {},
          const std::vector<UnsureTrack> &unsureTracks = {});

    // Makes issue.copies[copy] the survivor, and says what that leaves to
    // do: Repairable or Conflict, or Held where copiesHeldBack or
    // copiesUnsure says so.
    static void chooseCopy(LibraryConsistencyIssue &issue, std::size_t copy);

    // For each of `issues`, the other rows that are about a file it is about
    // too: rekordbox and OneLibrary list one missing file once each, and a
    // repair of either takes the row out of both (#449). One pass over all.
    static std::vector<std::vector<std::size_t>>
    otherLibraryRows(const std::vector<LibraryConsistencyIssue> &issues,
                     const std::function<std::string(const std::string &)> &pathKey = {});
};

}  // namespace seabass::domain
