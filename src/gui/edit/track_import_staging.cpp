// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/track_import_staging.hpp"

#include <QSet>

#include <algorithm>
#include <filesystem>
#include <stdexcept>

#include "domain/import_field_checks.hpp"
#include "domain/imported_track.hpp"
#include "domain/sync_planning.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "application/path_key.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/audio/embedded_artwork.hpp"
#ifdef SEABASS_HAVE_TAGLIB
#include "infrastructure/audio/taglib_metadata_probe.hpp"
#endif
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

std::string howToAddFromStick(const domain::ImportPlanEntry &entry)
{
    if (application::normalizedPathKey(entry.offered.file.filePath) == application::normalizedPathKey(entry.existingPath)) {
        return "It was not added, as it is in a hidden folder, a bin, a folder that Seabass or rekordbox keeps for "
               "itself, or one that could not be read. Copy it to another folder of the stick, then drag it from there";
    }
    return "To add it, drag that file from the stick onto Seabass: it is not copied then";
}

StagedImport stageTrackImport(const domain::ImportPlan &plan, const ImportTarget &target,
                              application::TrackTagReader &tags, application::TrackMetadataProbe &probe,
                              const std::string &date, const std::optional<ImportPlaylist> &playlist,
                              const OnStickLookup &onStick, const std::vector<ImportPlaylist> &found)
{
    (void)found;
    if (target.libraries.isEmpty() || target.stickRoot.isEmpty()) {
        throw std::invalid_argument("stageTrackImport: a stick with at least one library is required");
    }
    if (!domain::isCalendarDate(date)) {
        throw std::invalid_argument("stageTrackImport: \"" + date + "\" is not a date as YYYY-MM-DD");
    }
    if (playlist && playlist->atIndex && *playlist->atIndex < 0) {
        // Each file would be clamped to the top in turn, and the batch
        // come out backwards.
        throw std::invalid_argument("stageTrackImport: a place in a playlist is counted from 0");
    }
    int toImport = 0;
    for (const auto &entry : plan.entries) {
        toImport += entry.verdict == domain::ImportVerdict::Import ? 1 : 0;
    }

    StagedImport staged;
    // Which playlist it is, for the save to check again (#324); nothing
    // for one the save makes, or finds by its titles.
    OnlyPlaylist only;
    if (playlist) {
        const QString name = QString::fromStdString(playlist->path);
        // With its titles, the playlist is found by them (#347): a title
        // may hold a "/", and another node may read as the same path.
        const bool byTitles = importTitlesSpell(playlist->titles, playlist->path);
        const PlaylistTitlesWhereabouts titled =
            byTitles ? playlistWhereaboutsByTitles(target.pioneerRoot, target.enginePath, playlist->titles)
                     : PlaylistTitlesWhereabouts{};
        const PlaylistWhereabouts where =
            byTitles ? static_cast<const PlaylistWhereabouts &>(titled)
                     : playlistWhereabouts(target.pioneerRoot, target.enginePath, playlist->path);
        const auto asSet = [](const QStringList &list) { return QSet<QString>(list.begin(), list.end()); };
        // "rekordbox, OneLibrary, Engine": the libraries as the UI names them.
        const auto names = [](const QStringList &libraries) {
            std::string out;
            for (const QString &library : libraries) {
                out += (out.empty() ? "" : ", ") + domain::catalogDisplayName(library.toStdString());
            }
            return out;
        };
        if (!where.unreadable.isEmpty()) {
            staged.refusal = "The playlists of " + names(where.unreadable)
                             + " on the stick could not be read, so the tracks cannot be put into \"" + playlist->path
                             + "\" in every library. Check the stick, then try again.";
            return staged;
        }
        if (asSet(where.onStick) != asSet(target.libraries)) {
            staged.refusal = "The libraries on the stick (" + names(where.onStick)
                             + ") are not the ones this import was planned for ("
                             + names(target.libraries) + ").";
            return staged;
        }
        if (!where.several.isEmpty()) {
            staged.refusal = "More than one playlist is called \"" + playlist->path + "\" in "
                             + names(where.several) + ", so the tracks cannot be put into one of them by name.";
            return staged;
        }
        QStringList lacking;
        for (const QString &library : where.onStick) {
            if (!where.having.contains(library)) {
                lacking << library;
            }
        }
        const bool makes = playlist->create || (playlist->createWhereMissing && !lacking.isEmpty());
        if (makes && !byTitles && playlist->path.find('/') != std::string::npos) {  // path-ok: a name with a slash is refused, never cut
            staged.refusal = "A new playlist is made at the top level, and its name cannot hold a \"/\": \"" + playlist->path + "\".";
            return staged;
        }
        if (makes) {
            staged.createdIn = playlist->create ? target.libraries : lacking;
        }
        if (!playlist->create && !playlist->createWhereMissing && asSet(where.having) != asSet(where.onStick)) {
            staged.refusal = "The playlist \"" + playlist->path + "\" is not in every library on the stick (not in "
                             + names(lacking) + "), so the tracks would be listed in some libraries and not in others.";
            return staged;
        }
        if (!makes && !byTitles) {
            // Every library has the path; it may be another playlist in
            // one of them, and the tracks are for one playlist only.
            const PlaylistReach reach = trackEditReach(where, playlist->wanted);
            if (!reach.undecided.isEmpty()) {
                staged.refusal = "\"" + playlist->path + "\" names different playlists in " + names(reach.undecided)
                                 + ", and Seabass cannot tell which one the tracks are for. Rename one of them and Save, "
                                   "then import again.";
                return staged;
            }
            if (!reach.others.isEmpty()) {
                staged.refusal = "The playlist \"" + playlist->path + "\" is not in every library on the stick: in "
                                 + names(reach.others) + " it is another playlist that reads the same. Rename one of "
                                   "them and Save, then import again.";
                return staged;
            }
            only.path = reach.path;
        }
        if (byTitles && !where.folders.isEmpty()) {
            staged.refusal = "\"" + playlist->path + "\" is a folder in " + names(where.folders)
                             + ", not a playlist, so it takes no tracks.";
            return staged;
        }
        // A folder at that path counts as "having" it and takes no
        // tracks: the libraries that hold it must hold it as a playlist.
        for (const QString &library : byTitles ? QStringList() : where.having) {
            const std::string catalog = library.toStdString();
            const PlaylistPathsRead playlists = playlistPathsIn(
                catalog, (catalog == "engine" ? target.enginePath : target.pioneerRoot).toStdString());
            if (!playlists.error.empty()) {
                staged.refusal = "The playlists of " + domain::catalogDisplayName(catalog)
                                 + " on the stick could not be read (" + playlists.error
                                 + "), so it is not known whether \"" + playlist->path
                                 + "\" is a playlist there or a folder. Check the stick, then try again.";
                return staged;
            }
            if (std::find(playlists.paths.begin(), playlists.paths.end(), playlist->path) == playlists.paths.end()) {
                staged.refusal = "\"" + playlist->path + "\" is a folder in " + domain::catalogDisplayName(catalog)
                                 + ", not a playlist, so it takes no tracks.";
                return staged;
            }
        }
    }
    // The batch rehearsed against export.pdb as it is, row after row,
    // each with its playlist entry.
    ImportRehearsal rehearsal(target.libraries.contains(QStringLiteral("rekordbox")) ? target.pioneerRoot : QString());
    if (playlist) {
        if (const std::string why = rehearsal.usePlaylist(playlist->path, playlist->create || playlist->createWhereMissing,
                                                              playlist->titles);
            !why.empty()) {
            staged.refusal = "The playlist \"" + playlist->path + "\" cannot take the tracks: " + why + ".";
            return staged;
        }
    }
    // What goes into the playlist, in the order offered: a new track
    // with its import, a track of the stick's without one.
    struct Entered
    {
        std::shared_ptr<ImportTrackChange> import;
        std::string file;
        QString title;
    };
    std::vector<Entered> entered;
    infrastructure::NameListings namesListed;
    const auto allLibraries = [&](const QStringList &some) {
        return std::all_of(target.libraries.begin(), target.libraries.end(),
                           [&](const QString &library) { return some.contains(library); });
    };
    for (const auto &entry : plan.entries) {
        const std::string &source = entry.offered.file.filePath;
        const auto leave = [&](std::string why) { staged.leftOut.push_back({source, std::move(why)}); };
        if (entry.verdict == domain::ImportVerdict::AlreadyOnStick && playlist && onStick && !entry.existingPath.empty()) {
            const OnStickTrack known = onStick(entry.existingPath, playlist->path);
            if (!allLibraries(known.listedIn)) {
                leave(known.listedIn.isEmpty()
                          ? "it is on the stick already, but in no library. " + howToAddFromStick(entry)
                          : "it is on the stick already, but not in every library, so it is not added to the playlist");
                continue;
            }
            if (!known.severalRowsIn.isEmpty()) {
                leave("it is on the stick already, with more than one row in "
                      + known.severalRowsIn.join(QStringLiteral(", ")).toStdString()
                      + ", so it cannot be put into the playlist by its file");
                continue;
            }
            if (allLibraries(known.inPlaylist)) {
                staged.leftOut.push_back({source, "it is in \"" + playlist->path + "\" already", true});
                continue;
            }
            if (!known.inPlaylist.isEmpty()) {
                // Added to all, it would be in those twice.
                leave("it is in \"" + playlist->path + "\" already in " + known.inPlaylist.join(QStringLiteral(", ")).toStdString()
                      + " and not in the others, so it is not added again");
                continue;
            }
            if (std::any_of(entered.begin(), entered.end(),
                            [&](const Entered &one) { return one.file == entry.existingPath; })) {
                leave("it is the file another one offered is on the stick as");
                continue;
            }
            if (const std::string why = rehearsal.enter(target.pioneerRoot, entry.existingPath); !why.empty()) {
                leave("it is on the stick already and the playlist cannot take it: " + why);
                continue;
            }
            entered.push_back({nullptr, entry.existingPath,
                               known.title.isEmpty() ? QString::fromStdString(entry.offered.file.filename) : known.title});
            staged.addedToPlaylist.push_back(source);
            continue;
        }
        if (entry.verdict != domain::ImportVerdict::Import) {
            continue;
        }
        const std::optional<domain::TrackTags> fileTags = tags.read(source);
        const auto metadata = probe.read(source);
        if (!fileTags || !metadata) {
            leave("it could not be read as audio");
            continue;
        }
        domain::AudioFormat audio;
        audio.durationSeconds = metadata->durationSeconds;
        audio.bitrate = metadata->bitrate;
        audio.sampleRateHz = metadata->sampleRate;
        audio.fileSizeBytes = entry.offered.file.fileSizeBytes;
#ifdef SEABASS_HAVE_TAGLIB
        audio.bitsPerSample = infrastructure::audio::bitsPerSampleOf(source);
#endif
        domain::ImportedTrack track;
        try {
            track = domain::describeImportedTrack(*fileTags, audio, "/" + entry.destination, date);
        } catch (const std::invalid_argument &e) {
            leave(e.what());
            continue;
        }
        if (target.libraries.contains(QStringLiteral("engine")) && track.sampleRateHz <= 0) {
            leave("its sample rate could not be read, which an Engine row needs");
            continue;
        }
        {
            // Its place has to be free now, whatever the plan saw; or, for
            // a file taken where it is, hold that file.
            std::error_code ec;
            const auto root = pathFromUtf8(target.stickRoot.toStdString());
            const auto place = root / pathFromUtf8(entry.destination);
            if (entry.inPlace) {
                if (!infrastructure::lookAt(place).isFile()) {
                    leave("/" + entry.destination + " is no longer on the stick");
                    continue;
                }
                // Of two names a Mac opens as one, what was read may be the
                // other file, and the row would name this one.
                if (const std::error_code doubt = infrastructure::doubtAboutName(place, &namesListed)) {
                    leave(doubt.message());
                    continue;
                }
            } else if (std::filesystem::symlink_status(infrastructure::longPathSafe(place), ec).type() != std::filesystem::file_type::not_found) {
                leave("/" + entry.destination + " is on the stick already");
                continue;
            } else if (const std::error_code trouble =
                           infrastructure::nameTroubleAt(pathToUtf8(place), &namesListed)) {
                // There, and this Mac cannot open it: the copy would be a
                // second file of its name (#477).
                leave((trouble == infrastructure::nameTroubleCode(infrastructure::NameTrouble::Unread)
                           ? "whether /" + entry.destination + " is on the stick already is not known: "
                           : "/" + entry.destination + " is on the stick already: ")
                      + trouble.message());
                continue;
            }
            // And every folder on the way has to be one, or be free: a
            // file where a folder goes reads as "nothing there" for what
            // lies below it, and the copy fails on it.
            bool blocked = false;
            for (auto folder = place.parent_path(); !entry.inPlace && folder != root && folder.has_relative_path() && !blocked;
                 folder = folder.parent_path()) {
                const auto kind = std::filesystem::symlink_status(infrastructure::longPathSafe(folder), ec).type();
                blocked = kind != std::filesystem::file_type::not_found && kind != std::filesystem::file_type::directory;
            }
            if (blocked) {
                leave("a file is where the folder for /" + entry.destination + " has to be");
                continue;
            }
        }
        // A track of another stick: that stick's fields over the tags,
        // and its analysis file instead of an analysis made here.
        const std::optional<StickTrackSource> fromStick = target.stickSource ? target.stickSource(source) : std::nullopt;
        const domain::ImportedTrack asTagged = track;
        if (fromStick) {
            track = fromStick->fieldsOver(std::move(track));
        }
        const bool withAnalysisFile = fromStick ? !fromStick->analysisFile.empty() : target.analysisPlanned;
        std::string refusal = ImportTrackChange::rowRefusal(track, target.libraries, audio.fileSizeBytes, withAnalysisFile);
        if (!refusal.empty() && track.comment.size() > 250) {
            track = withShorterComment(std::move(track));
            refusal = ImportTrackChange::rowRefusal(track, target.libraries, audio.fileSizeBytes, withAnalysisFile);
        }
        if (!refusal.empty()) {
            leave(refusal);
            continue;
        }
        std::shared_ptr<ImportTrackChange> change;
        try {
            change = std::make_shared<ImportTrackChange>(source, target.stickRoot, target.pioneerRoot,
                                                         target.enginePath, track, target.libraries, toImport);
        } catch (const std::invalid_argument &e) {
            leave(e.what());
            continue;
        }
        if (entry.inPlace) {
            change->takeInPlace();
        }
        bool covered = false;
        if (fromStick) {
            change->setStickSource(*fromStick, asTagged);
            // The other stick's picture for it, when it has one.
            if (!fromStick->artworkFile.empty() && target.pictureReader) {
                change->setCover([reader = target.pictureReader, picture = fromStick->artworkFile](const std::string &) {
                    return reader(picture);
                });
                covered = true;
            }
        }
#ifdef SEABASS_HAVE_TAGLIB
        // Else the file's own, as any import takes it. Asked now, so that
        // the rehearsal counts the artwork row; read and scaled at the
        // save.
        if (!covered && target.coverReader && infrastructure::audio::hasEmbeddedArtwork(source)) {
            change->setCover(target.coverReader);
        }
#endif
        // Last, so that only a track that is staged takes room in it.
        if (const std::string full = rehearsal.add(track, audio.fileSizeBytes, change->withCover(), withAnalysisFile); !full.empty()) {
            leave(full);
            continue;
        }
        entered.push_back({change, change->destinationFile(), change->subject()});
        staged.staged.push_back(source);
    }

    if (entered.empty()) {
        staged.createdIn.clear();
        return staged;
    }
    // An export's summary counts its tracks alone.
    const bool countsTracks = target.stickSource
        && std::any_of(entered.begin(), entered.end(), [](const Entered &one) { return one.import != nullptr; });
    if (playlist && !staged.createdIn.isEmpty()) {
        // The batch's size, so the save's scratch-copy decision is made
        // for the batch; and one unit with the first import, so a cancel
        // does not leave the playlist behind empty.
        auto made = std::make_shared<CreatePlaylistChange>(target.pioneerRoot, target.enginePath, playlist->path,
                                                           staged.createdIn, toImport);
        made->stageForImport();
        if (countsTracks) {
            made->notAUnit();
        }
        if (importTitlesSpell(playlist->titles, playlist->path)) {
            made->makeFoldersFrom(playlist->titles);
        }
        for (const Entered &first : entered) {
            if (first.import) {
                made->tieTo(first.import->unitKeys().last());
                break;
            }
        }
        staged.changes.push_back(made);
    }
    std::vector<std::string> placed;
    for (const Entered &one : entered) {
        if (one.import) {
            staged.changes.push_back(one.import);
        }
        if (playlist) {
            // At the end, each: the run is put at its place once, below.
            auto entry = std::make_shared<AddToPlaylistChange>(target.pioneerRoot, target.enginePath, playlist->path,
                                                               one.file, one.title, target.libraries);
            entry->stageForImport();
            if (countsTracks) {
                entry->notAUnit();
            }
            if (importTitlesSpell(playlist->titles, playlist->path)) {
                entry->findByTitles(playlist->titles);
            }
            entry->onlyOf(only);
            if (one.import) {
                // "/Contents/..." is what the import's own unit key is made of.
                entry->tieTo(one.import->unitKeys().last());
            }
            staged.changes.push_back(entry);
            placed.push_back(one.file);
        }
    }
    if (playlist && playlist->atIndex) {
        // One move of the whole run, rehearsed like the rows. A playlist
        // that cannot take the move keeps the tracks at its end, said in
        // `note`, rather than costing the import.
        if (const std::string why = rehearsal.place(*playlist->atIndex); why.empty()) {
            auto place = std::make_shared<PlaceInPlaylistChange>(target.pioneerRoot, target.enginePath, playlist->path,
                                                                 placed, *playlist->atIndex, target.libraries);
            place->onlyOf(only);
            staged.changes.push_back(std::move(place));
        } else {
            staged.note = "The tracks go to the end of \"" + playlist->path + "\", not to the place asked for: " + why
                          + ".";
        }
    }
    return staged;
}

}  // namespace seabass::gui
