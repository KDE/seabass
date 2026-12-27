// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/track_import_staging.hpp"

#include <QSet>

#include <algorithm>
#include <filesystem>
#include <map>
#include <set>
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

namespace
{

// Whether `playlist` can take the import's tracks in every library of
// the stick, as stageTrackImport() asks it; empty when it can. Sets the
// libraries the save makes it in, and which playlist it is for the save
// to check again.
// With `capitalsNote` (a found playlist, #461), a new one is asked about
// names that look the same too (#512), and what to say of one that differs
// only in capitals is set there.
// One the tracks are added to that a library has with its accent stored
// another way (#512) is that library's own: with `ownSpellings` its titles
// there are set in it, and the tracks go into it. Without, or with that
// name stored two ways in one library, or as a folder, it is refused: a
// second one that looks the same would be made, or which one the tracks
// are for is not known.
std::string playlistRefusal(const ImportPlaylist &playlist, const ImportTarget &target, QStringList &createdIn,
                            OnlyPlaylist &only, const PlaylistTreesRead *trees = nullptr,
                            std::string *capitalsNote = nullptr,
                            std::map<QString, std::vector<std::string>> *ownSpellings = nullptr)
{
    // With its titles, the playlist is found by them (#347): a title
    // may hold a "/", and another node may read as the same path.
    const bool byTitles = importTitlesSpell(playlist.titles, playlist.path);
    const PlaylistTitlesWhereabouts titled =
        !byTitles ? PlaylistTitlesWhereabouts{}
        : trees   ? playlistWhereaboutsByTitlesIn(*trees, playlist.titles)
                  : playlistWhereaboutsByTitles(target.pioneerRoot, target.enginePath, playlist.titles);
    const PlaylistWhereabouts where =
        byTitles ? static_cast<const PlaylistWhereabouts &>(titled)
                 : playlistWhereabouts(target.pioneerRoot, target.enginePath, playlist.path);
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
        return "The playlists of " + names(where.unreadable)
               + " on the stick could not be read, so the tracks cannot be put into \"" + playlist.path
               + "\" in every library. Check the stick, then try again.";
    }
    if (asSet(where.onStick) != asSet(target.libraries)) {
        return "The libraries on the stick (" + names(where.onStick)
               + ") are not the ones this import was planned for ("
               + names(target.libraries) + ").";
    }
    if (!where.several.isEmpty()) {
        return "More than one playlist is called \"" + playlist.path + "\" in "
               + names(where.several) + ", so the tracks cannot be put into one of them by name.";
    }
    QStringList lacking;
    for (const QString &library : where.onStick) {
        if (!where.having.contains(library)) {
            lacking << library;
        }
    }
    if (!playlist.mustBeNew && !playlist.create) {
        // Its look-alikes by library, an accent stored another way: one
        // is that library's own, more are two that look the same.
        std::map<QString, std::vector<const PlaylistWhereabouts::LookAlike *>> alikeIn;
        for (const PlaylistWhereabouts::LookAlike &alike : where.lookAlikes) {
            if (!alike.capitalsOnly) {
                alikeIn[alike.library].push_back(&alike);
            }
        }
        const std::string stickHas = "The stick has \"" + playlist.path + "\" with its accents stored more than one way in ";
        const std::string whatToDo = " Rename one of them in Browse and Save, then import again.";
        for (const auto &[library, alikes] : alikeIn) {
            const bool folder = std::any_of(alikes.begin(), alikes.end(),
                                            [](const PlaylistWhereabouts::LookAlike *a) { return a->folder; });
            if (where.having.contains(library) || alikes.size() > 1) {
                return stickHas + names({library}) + ", so it is not known which one the tracks are for." + whatToDo;
            }
            if (folder) {
                return "In " + names({library}) + " the stick has a folder \"" + alikes.front()->path
                       + "\", the same name with its accents stored another way, so the tracks cannot go into it "
                         "and a playlist beside it would look the same." + whatToDo;
            }
            if (!ownSpellings) {
                return stickHas + names({library}) + " than here (\"" + alikes.front()->path
                       + "\"), so the tracks would go into a second playlist that looks the same." + whatToDo;
            }
            (*ownSpellings)[library] = alikes.front()->titles;
            lacking.removeAll(library);
        }
    }
    if (playlist.mustBeNew && (!where.having.isEmpty() || !titled.spellingShared.isEmpty())) {
        return "A playlist or folder called \"" + playlist.path
               + "\" is on the stick now, made since the folder was looked at. Drop the folder again to choose what "
                 "happens to it.";
    }
    // A found playlist made new is not made beside the stick's one of the
    // same name stored another way, made since the look (which asks about
    // it): its tracks would go to a second one that looks the same. One
    // differing only in capitals is made, and the import says so.
    if (capitalsNote && playlist.mustBeNew) {
        if (std::string same = sameNameWords(where, "Drop the folder again to choose what happens to it.");
            !same.empty()) {
            return same;
        }
        *capitalsNote = capitalsOnlyWords(where, "\"" + playlist.path
                                                     + "\" is made beside it when you Save. If you meant that one, "
                                                       "discard this import, rename the stick's one in Browse to "
                                                       "match, and drop the folder again.");
    }
    const bool makes = playlist.create || (playlist.createWhereMissing && !lacking.isEmpty());
    if (makes && !byTitles && playlist.path.find('/') != std::string::npos) {  // path-ok: a name with a slash is refused, never cut
        return "A new playlist is made at the top level, and its name cannot hold a \"/\": \"" + playlist.path + "\".";
    }
    if (makes) {
        createdIn = playlist.create ? target.libraries : lacking;
    }
    if (!playlist.create && !playlist.createWhereMissing && !lacking.isEmpty()) {
        return "The playlist \"" + playlist.path + "\" is not in every library on the stick (not in "
               + names(lacking) + "), so the tracks would be listed in some libraries and not in others.";
    }
    if (!makes && !byTitles) {
        // Every library has the path; it may be another playlist in
        // one of them, and the tracks are for one playlist only.
        const PlaylistReach reach = trackEditReach(where, playlist.wanted);
        if (!reach.undecided.isEmpty()) {
            return "\"" + playlist.path + "\" names different playlists in " + names(reach.undecided)
                   + ", and Seabass cannot tell which one the tracks are for. Rename one of them and Save, "
                     "then import again.";
        }
        if (!reach.others.isEmpty()) {
            return "The playlist \"" + playlist.path + "\" is not in every library on the stick: in "
                   + names(reach.others) + " it is another playlist that reads the same. Rename one of "
                     "them and Save, then import again.";
        }
        only.path = reach.path;
    }
    if (byTitles && !where.folders.isEmpty()) {
        return "\"" + playlist.path + "\" is a folder in " + names(where.folders)
               + ", not a playlist, so it takes no tracks.";
    }
    // A folder at that path counts as "having" it and takes no
    // tracks: the libraries that hold it must hold it as a playlist.
    for (const QString &library : byTitles ? QStringList() : where.having) {
        const std::string catalog = library.toStdString();
        const PlaylistPathsRead playlists = playlistPathsIn(
            catalog, (catalog == "engine" ? target.enginePath : target.pioneerRoot).toStdString());
        if (!playlists.error.empty()) {
            return "The playlists of " + domain::catalogDisplayName(catalog)
                   + " on the stick could not be read (" + playlists.error
                   + "), so it is not known whether \"" + playlist.path
                   + "\" is a playlist there or a folder. Check the stick, then try again.";
        }
        if (std::find(playlists.paths.begin(), playlists.paths.end(), playlist.path) == playlists.paths.end()) {
            return "\"" + playlist.path + "\" is a folder in " + domain::catalogDisplayName(catalog)
                   + ", not a playlist, so it takes no tracks.";
        }
    }
    return {};
}

}  // namespace

StagedImport stageTrackImport(const domain::ImportPlan &plan, const ImportTarget &target,
                              application::TrackTagReader &tags, application::TrackMetadataProbe &probe,
                              const std::string &date, const std::optional<ImportPlaylist> &playlist,
                              const OnStickLookup &onStick, const std::vector<ImportPlaylist> &found,
                              const PlaylistTreesRead *foundTrees)
{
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
        if (std::string why = playlistRefusal(*playlist, target, staged.createdIn, only); !why.empty()) {
            staged.refusal = std::move(why);
            return staged;
        }
    }
    // Each found playlist asked the same way, before anything is staged:
    // one that cannot be written refuses the whole import (#461).
    // The stick's playlist trees read once for all of them.
    std::optional<PlaylistTreesRead> treesRead;
    if (!found.empty() && !foundTrees) {
        treesRead = readPlaylistTrees(target.pioneerRoot, target.enginePath);
        foundTrees = &*treesRead;
    }
    std::vector<QStringList> foundCreatedIn(found.size());
    std::vector<std::string> foundNotes(found.size());
    std::vector<std::map<QString, std::vector<std::string>>> foundOwn(found.size());
    for (std::size_t i = 0; i < found.size(); ++i) {
        OnlyPlaylist byPath;
        if (std::string why = playlistRefusal(found[i], target, foundCreatedIn[i], byPath, foundTrees, &foundNotes[i],
                                              &foundOwn[i]);
            !why.empty()) {
            staged.refusal = std::move(why);
            return staged;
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
        // Its row in the rehearsal copy of export.pdb, for an import.
        std::optional<std::uint32_t> row;
    };
    std::vector<Entered> entered;
    // The imports staged, by source file: what the found playlists take.
    std::map<std::string, Entered> importedFrom;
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
        audio.durationIsEstimated = metadata->durationIsEstimated;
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
        entered.push_back({change, change->destinationFile(), change->subject(), rehearsal.lastAdded()});
        importedFrom.emplace(source, entered.back());
        staged.staged.push_back(source);
    }

    // The found playlists (#461), each one new made directly before the
    // first import among its members and tied to it, every entry tied to
    // the playlist and to its track's import: a playlist, its entries and
    // their imports land together or not at all, and a cancel stops at the
    // next playlist. Their entries follow everything of `playlist`, each
    // playlist's in its own order. False: the whole import is refused
    // (`staged` says why, nothing staged).
    std::map<std::string, const domain::ImportPlanEntry *> entryBySource;
    for (const auto &entry : plan.entries) {
        entryBySource.emplace(entry.offered.file.filePath, &entry);
    }
    // The source that carries `source` and its entry: a copy offered twice
    // is carried by the first (OfferedTwice's existingPath); no entry for
    // a source the plan was not asked about.
    const auto carrierOf = [&](const std::string &source) -> std::pair<std::string, const domain::ImportPlanEntry *> {
        std::string at = source;
        for (std::size_t hops = 0; hops <= plan.entries.size(); ++hops) {
            const auto entry = entryBySource.find(at);
            if (entry == entryBySource.end()) {
                return {at, nullptr};
            }
            if (entry->second->verdict != domain::ImportVerdict::OfferedTwice || entry->second->existingPath.empty()) {
                return {at, entry->second};
            }
            at = entry->second->existingPath;
        }
        return {at, nullptr};
    };
    const auto stageFound = [&]() {
        std::vector<std::shared_ptr<PendingChange>> appended;
        for (std::size_t i = 0; i < found.size(); ++i) {
            const ImportPlaylist &list = found[i];
            const bool byTitles = importTitlesSpell(list.titles, list.path);
            // A library spelling it its own way (#512) gets the tracks in
            // its own: its path and titles there.
            const auto spelledIn = [&](const QString &library) {
                const auto own = foundOwn[i].find(library);
                if (own == foundOwn[i].end()) {
                    return std::make_pair(list.path, list.titles);
                }
                std::string path;
                for (const std::string &title : own->second) {
                    path += (path.empty() ? "" : "/") + title;
                }
                return std::make_pair(path, own->second);
            };
            const auto [rekordboxPath, rekordboxTitles] = spelledIn(QStringLiteral("rekordbox"));
            if (const std::string why = rehearsal.usePlaylist(rekordboxPath, !foundCreatedIn[i].isEmpty(), rekordboxTitles);
                !why.empty()) {
                const std::string refusal = "The playlist \"" + list.path + "\" cannot take the tracks: " + why
                                            + ". Untick it, or rename its playlist file, then import the folder again.";
                staged = StagedImport{};
                staged.refusal = refusal;
                return false;
            }
            const auto leaveEntry = [&](const std::string &source, std::string why) {
                staged.entriesLeftOut.push_back({list.path, source, std::move(why)});
            };
            std::vector<std::shared_ptr<AddToPlaylistChange>> adds;
            // Of each entry for a track the stick has, the file offered.
            std::vector<std::string> onStickSources;
            std::shared_ptr<ImportTrackChange> firstImport;
            std::set<std::string> sourcesIn;
            std::set<std::string> filesIn;
            for (const std::string &source : list.sources.value_or(staged.staged)) {
                if (!sourcesIn.insert(source).second) {
                    continue;
                }
                const auto [carrier, entry] = carrierOf(source);
                if (list.takenOut.count(source) > 0 || list.takenOut.count(carrier) > 0) {
                    leaveEntry(source, "you took it out of the import");
                    continue;
                }
                std::string file;
                QString title;
                std::shared_ptr<ImportTrackChange> import;
                QStringList libraries = target.libraries;
                // Two names of one file on the stick: in once, asked of the
                // rehearsal once.
                const auto namedTwice = [&](const std::string &onStickFile) {
                    if (filesIn.insert(application::normalizedPathKey(onStickFile)).second) {
                        return false;
                    }
                    leaveEntry(source, "the playlist names this track twice; it goes in once");
                    return true;
                };
                if (const auto imported = importedFrom.find(carrier); imported != importedFrom.end()) {
                    if (namedTwice(imported->second.file)) {
                        continue;
                    }
                    if (const std::string why = rehearsal.enterRow(imported->second.row); !why.empty()) {
                        leaveEntry(source, "the playlist cannot take it: " + why);
                        continue;
                    }
                    file = imported->second.file;
                    title = imported->second.title;
                    import = imported->second.import;
                } else if (entry && entry->verdict == domain::ImportVerdict::AlreadyOnStick && !entry->existingPath.empty()) {
                    if (!onStick) {
                        leaveEntry(source, "it is on the stick already, and it is not known which libraries list it");
                        continue;
                    }
                    const OnStickTrack known = onStick(entry->existingPath, list.path);
                    if (!allLibraries(known.listedIn)) {
                        leaveEntry(source, known.listedIn.isEmpty()
                                               ? "it is on the stick already, but in no library. " + howToAddFromStick(*entry)
                                               : "it is on the stick already, but not in every library");
                        continue;
                    }
                    if (!known.severalRowsIn.isEmpty()) {
                        leaveEntry(source, "it is on the stick already, with more than one row in "
                                               + known.severalRowsIn.join(QStringLiteral(", ")).toStdString()
                                               + ", so it cannot be put into the playlist by its file");
                        continue;
                    }
                    // Into the libraries whose playlist lacks it: in it
                    // everywhere, nothing is missing.
                    libraries.clear();
                    for (const QString &library : target.libraries) {
                        if (!known.inPlaylist.contains(library)) {
                            libraries << library;
                        }
                    }
                    if (libraries.isEmpty() || namedTwice(entry->existingPath)) {
                        continue;
                    }
                    if (libraries.contains(QStringLiteral("rekordbox"))) {
                        if (const std::string why = rehearsal.enter(target.pioneerRoot, entry->existingPath); !why.empty()) {
                            leaveEntry(source, "the playlist cannot take it: " + why);
                            continue;
                        }
                    }
                    file = entry->existingPath;
                    title = known.title.isEmpty() ? QString::fromStdString(entry->offered.file.filename) : known.title;
                } else {
                    leaveEntry(source, !entry ? "it was not among the files looked at"
                                       : entry->verdict == domain::ImportVerdict::PossibleDuplicate
                                           ? "it may be a track the stick has already, so it was not imported. Import "
                                             "the possible duplicates all the same to put it into the playlist"
                                       : entry->verdict == domain::ImportVerdict::Import
                                           ? "it was not imported, for the reason given with the track"
                                           : "it was not imported");
                    continue;
                }
                // One entry per spelling among the libraries.
                std::vector<std::pair<std::string, QStringList>> bySpelling;
                for (const QString &library : libraries) {
                    const std::string path = spelledIn(library).first;
                    const auto same = std::find_if(bySpelling.begin(), bySpelling.end(),
                                                   [&](const auto &spelling) { return spelling.first == path; });
                    if (same == bySpelling.end()) {
                        bySpelling.push_back({path, {library}});
                    } else {
                        same->second << library;
                    }
                }
                for (const auto &[path, spelledLibraries] : bySpelling) {
                    auto add = std::make_shared<AddToPlaylistChange>(target.pioneerRoot, target.enginePath, path, file,
                                                                     title, spelledLibraries);
                    add->stageForImport();
                    if (byTitles || foundOwn[i].count(spelledLibraries.front()) > 0) {
                        add->findByTitles(spelledIn(spelledLibraries.front()).second);
                    }
                    if (import) {
                        // "/Contents/..." is what the import's own unit key is made of.
                        add->tieTo(import->unitKeys().last());
                    }
                    adds.push_back(std::move(add));
                }
                if (import) {
                    firstImport = firstImport ? firstImport : import;
                } else {
                    onStickSources.push_back(carrier);
                }
            }
            if (adds.empty()) {
                if (!foundCreatedIn[i].isEmpty()) {
                    staged.playlistsNotMade.push_back(
                        {list.path, "None of its tracks could go into it, so it is not made. Each is listed with why."});
                }
                continue;
            }
            if (!foundCreatedIn[i].isEmpty()) {
                auto made = std::make_shared<CreatePlaylistChange>(target.pioneerRoot, target.enginePath, list.path,
                                                                   foundCreatedIn[i], toImport);
                made->stageForImport();
                if (byTitles) {
                    made->makeFoldersFrom(list.titles);
                }
                if (list.mustBeNew) {
                    made->mustBeNew();
                }
                // Every entry one unit with the playlist: none lands into a
                // playlist a cancel kept from being made, and the playlist
                // never lands without them.
                for (const auto &add : adds) {
                    add->alsoTieTo(made->id());
                }
                const auto at = firstImport ? std::find(staged.changes.begin(), staged.changes.end(), firstImport)
                                            : staged.changes.end();
                if (at != staged.changes.end()) {
                    made->tieTo(firstImport->unitKeys().last());
                    staged.changes.insert(at, made);
                } else {
                    appended.push_back(made);
                }
            }
            appended.insert(appended.end(), adds.begin(), adds.end());
            staged.addedToPlaylist.insert(staged.addedToPlaylist.end(), onStickSources.begin(), onStickSources.end());
            staged.playlistsWritten.push_back(list.path);
            if (!foundNotes[i].empty()) {
                staged.note += (staged.note.empty() ? "" : " ") + foundNotes[i];
            }
        }
        staged.changes.insert(staged.changes.end(), appended.begin(), appended.end());
        return true;
    };

    if (entered.empty()) {
        staged.createdIn.clear();
        stageFound();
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
    stageFound();
    return staged;
}

}  // namespace seabass::gui
