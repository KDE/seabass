// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/engine_update_stick_facts.hpp"

#include <ios>
#include <iostream>
#include <stdexcept>
#include <utility>

#include "domain/catalog_damage.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/local/deleted_tracks_record.hpp"
#include "infrastructure/local/playlist_tracks_children_file.hpp"
#include "infrastructure/local/rekordbox_baseline_file.hpp"
#include "infrastructure/local/rekordbox_baseline_more_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"

namespace seabass::infrastructure::local
{

application::EngineUpdateStickFacts readEngineUpdateStickFacts(const std::string &pioneerRoot,
                                                               const std::string &engineLibraryPath)
{
    application::EngineUpdateStickFacts facts;
    facts.stickRoot = paths::stickRootForCatalogPath(engineLibraryPath);
    if (paths::stickRootForCatalogPath(pioneerRoot) != facts.stickRoot) {
        throw std::runtime_error("the rekordbox library (" + pioneerRoot + ") and the Engine library ("
                                 + engineLibraryPath + ") are not on one stick");
    }

    const auto importState = engine::readRekordboxImportState(engineLibraryPath, pioneerRoot);
    if (!importState.error.empty()) {
        throw std::runtime_error(importState.error);
    }
    if (!importState.hasRekordboxLibrary) {
        throw std::runtime_error("could not read export.pdb's sequence under " + pioneerRoot);
    }
    facts.currentSequence = importState.librarySequence;

    try {
        facts.rekordboxPlaylists = rekordbox::rekordboxPlaylistTree(pioneerRoot);
    } catch (const std::ios_base::failure &) {
        throw;  // the file, not an entry in it
    } catch (const std::exception &e) {
        // A damaged playlist entry (#508): said as the catalog read says it,
        // with what to do, never in the parser's own words.
        std::cerr << "warning: export.pdb playlists are damaged and were not read: " << e.what() << "\n";
        domain::CatalogDamage damage;
        damage.playlistsUnread = e.what();
        throw domain::CatalogDamaged(std::move(damage));
    }
    facts.enginePlaylists = engine::listEnginePlaylists(engineLibraryPath);
    facts.enginePdbImportKey = engine::readEnginePdbImportKeys(engineLibraryPath);

    std::string error;
    // The record and its hash from one read (#368): the companion is
    // weighed against this hash, never against a later save's record.
    facts.baseline = readRekordboxBaselineAndHash(pathFromUtf8(facts.stickRoot), &facts.baselineHash, &error);
    if (!error.empty()) {
        throw std::runtime_error(error);
    }
    {
        // The genres bound to that record (#368). A companion that is
        // missing, damaged or of a newer version records nothing: every
        // genre is then "not recorded", and Sync asks.
        const BaselineMoreReading more = readRekordboxBaselineMore(
            pathFromUtf8(facts.stickRoot),
            facts.baseline ? std::optional<std::string>(facts.baselineHash) : std::nullopt, std::string());
        const RecordedGenres genres = recordedGenres(more);
        facts.genresRecorded = genres.recorded;
        facts.recordedGenres = genres.byTrack;
        // Free lines: they count whatever the record is.
        facts.deletedTracks = deletedTracks(more);
        if (more.companion == BaselineMoreReading::File::Damaged) {
            facts.deletionNotes =
                more.companionOtherVersion ? domain::DeletionNotes::NewerSeabass : domain::DeletionNotes::Unreadable;
        } else if (!more.countedLines(DeletionsLostKind).empty()) {
            facts.deletionNotes = domain::DeletionNotes::Unreadable;  // replaced since, by a save
        }
    }
    if (facts.baseline && !facts.baseline->authorUnknown) {
        facts.baseline->authorUnknown = savedSinceRecordInStep(pathFromUtf8(facts.stickRoot));
    }
    // #361: which "<name> tracks" playlists are Engine playlists' own
    // tracks. Unread, they would plan as playlists of their own: a twin
    // "<name>/<name> tracks" in Engine.
    const auto pairs = readPlaylistTracksChildren(pathFromUtf8(facts.stickRoot), &error);
    if (!pairs) {
        throw std::runtime_error(
            "Seabass cannot tell which \"... tracks\" playlists in rekordbox hold the tracks of an Engine "
            "playlist: "
            + error
            + ". Sync stops here, so it does not copy them into Engine as playlists of their own. Undo the last "
              "save to put the file back as it was, then sync again.");
    }
    for (const auto &pair : *pairs) {
        if (pair.format == "rekordbox") {
            facts.tracksChildren.push_back(pair);
        }
    }
    // #488: the files OneLibrary lists, for two tracks of almost one name
    // only it may show, read only when asked (settleEngineUpdateTwinRows):
    // almost no stick needs them. Unreadable, it throws, and the rows it
    // could have told apart are not told.
    if (onelibrary::OneLibraryCueWriter::existsFor(pioneerRoot)) {
        facts.readOneLibraryFiles = [pioneerRoot, stickRoot = facts.stickRoot] {
            std::vector<std::string> files;
            for (const auto &[id, stored] : onelibrary::oneLibraryContentPaths(pioneerRoot)) {
                if (!stored.empty()) {
                    files.push_back(rekordbox::trackFilePathOnStick(stickRoot, stored));
                }
            }
            return files;
        };
    }
    facts.fileExists = application::fileExistsUnder(facts.stickRoot);
    return facts;
}

}  // namespace seabass::infrastructure::local
