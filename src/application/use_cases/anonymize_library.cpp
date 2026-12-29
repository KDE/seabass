// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/anonymize_library.hpp"
#include "domain/product_names.hpp"

#include "application/stick_path_match.hpp"
#include <algorithm>
#include "infrastructure/anonymization_export_layout.hpp"
#include "infrastructure/anonymization_placeholder.hpp"
#include "infrastructure/cleanup/audio_file_walk.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

#include "infrastructure/anonymization_verifier.hpp"
#include "infrastructure/engine/libdjinterop_engine_anonymizer.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/rekordbox_library_anonymizer.hpp"
#include "infrastructure/zip_archive_writer.hpp"

namespace seabass::application
{

namespace fs = std::filesystem;

namespace
{

// No real version plumbing exists in this codebase yet (see
// BRAINSTORM.md's own separate "Add version, show it in --help and on
// About page" item) -- this is a stopgap literal, not a build-system
// integration, and should be replaced with the real thing once that
// item lands.
constexpr const char *SeabassVersionStopgap = "0.6 (beta)";

std::string hostOsName()
{
#if defined(_WIN32)
    return "Windows";
#elif defined(__APPLE__)
    return "macOS";
#elif defined(__linux__)
    return "Linux";
#else
    return "unknown OS";
#endif
}


std::string humanSize(std::uintmax_t bytes)
{
    constexpr double Kib = 1024.0;
    constexpr double Mib = Kib * 1024.0;
    std::ostringstream oss;
    if (bytes >= static_cast<std::uintmax_t>(Mib)) {
        oss.precision(1);
        oss << std::fixed << (static_cast<double>(bytes) / Mib) << " MB";
    } else {
        oss.precision(1);
        oss << std::fixed << (static_cast<double>(bytes) / Kib) << " KB";
    }
    return oss.str();
}

// The stick's audio files, listed rather than shipped.
//
// An export carries three catalogs and no audio, which means the whole
// files-versus-catalog half of Seabass -- unreferenced files, orphan
// detection, the cleanup that decides a file is safe to delete -- has
// nothing to run against on shared data. The files themselves cannot be
// shipped: they are gigabytes and they are not the submitter's to
// distribute.
//
// A listing costs kilobytes and is enough. Names go through the same
// placeholder as the catalog rows, so a manifest entry and the row that
// points at it still match, and the sizes are real, which is what the
// duplicate and orphan heuristics actually compare. A consumer can
// materialise the tree as empty files and exercise every one of those
// paths at no bytes.
//
// Written as TSV rather than prose: this one is read by programs.
void writeFileListing(const fs::path &listingPath, const fs::path &stickRoot, int &filesListed)
{
    std::error_code ec;
    std::ofstream out(listingPath, std::ios::trunc);
    out << "# relative path\tsize in bytes\n";
    if (!fs::is_directory(stickRoot, ec)) {
        return;
    }
    std::vector<std::pair<std::string, std::uintmax_t>> rows;
    for (const auto &entry : fs::recursive_directory_iterator(
             stickRoot, fs::directory_options::skip_permission_denied, ec)) {
        if (ec) {
            break;
        }
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        const std::string name = pathToUtf8(entry.path().filename());
        if (!infrastructure::cleanup::isAudioExtension(name)) {
            continue;
        }
        const fs::path relative = fs::relative(entry.path(), stickRoot, ec);
        if (ec) {
            continue;
        }
        // Directory names are a DJ's own filing -- artist and album --
        // so only the depth survives, never the words.
        std::string anonymized;
        const std::size_t depth = std::distance(relative.begin(), relative.end());
        for (std::size_t i = 0; i + 1 < depth; ++i) {
            anonymized += "d" + std::to_string(i) + "/";
        }
        anonymized += infrastructure::anonymizationFilenamePlaceholder(name);
        const std::uintmax_t size = entry.file_size(ec);
        rows.emplace_back(anonymized, ec ? 0 : size);
    }
    // Sorted so two exports of the same stick produce the same file.
    std::sort(rows.begin(), rows.end());
    for (const auto &[path, size] : rows) {
        out << path << '\t' << size << '\n';
    }
    filesListed = static_cast<int>(rows.size());
}

// What the manifest says of a library that failed. Never the error itself:
// that names files by their full path, which holds the user's and the
// stick's name, and this page goes to whoever gets the export (#298).
constexpr const char *FailedInManifest =
    "FAILED: this library could not be anonymized, so nothing of it is in this\n"
    "export. Seabass showed the reason to the submitter.\n";

void writeManifest(const fs::path &manifestPath, const AnonymizationSummary &summary,
                    const AnonymizationOptions &options)
{
    std::ostringstream m;
    m << "Seabass anonymized library export\n";
    m << "==================================\n\n";
    m << "Seabass version: " << SeabassVersionStopgap << "\n";
    m << "Host OS: " << hostOsName() << "\n";
    m << "Hardware (as entered by the submitter): " << (options.hardware.empty() ? "(none given)" : options.hardware)
      << "\n";
    m << "Notes (as entered by the submitter): " << (options.notes.empty() ? "(none given)" : options.notes) << "\n\n";

    if (summary.rekordboxAttempted) {
        m << "rekordbox:\n";
        if (summary.rekordboxError.empty()) {
            m << "Tracks anonymized: " << summary.rekordboxTracksAnonymized << "\n";
            m << "Distinct artists renamed: " << summary.rekordboxArtistsRenamed << "\n";
            m << "Playlists/folders renamed: " << summary.rekordboxPlaylistsRenamed << "\n";
        } else {
            m << FailedInManifest;
        }
        m << "\n";
    }
    if (summary.engineAttempted) {
        m << std::string(domain::product_names::kEngineDj) + ":\n";
        if (summary.engineError.empty()) {
            m << "Tracks anonymized: " << summary.engineTracksAnonymized << "\n";
            m << "Playlists/folders renamed: " << summary.enginePlaylistsRenamed << "\n";
            if (summary.engineTracksRefused > 0) {
                m << "\n*** WARNING: " << summary.engineTracksRefused
                  << " track(s) could NOT be anonymized and still hold their real\n"
                     "    title, artist, file path or cue names.\n"
                     "    DO NOT SHARE THIS EXPORT.\n";
            }
        } else {
            m << FailedInManifest;
        }
        m << "\n";
    }

    // What is deliberately missing, said out loud: a receiver comparing
    // this export against a real library would otherwise read a dropped
    // file as a bug in the export or in their own copy.
    if (!summary.unanonymizableFilesDropped.empty()) {
        m << "Dropped, because nothing in Seabass can anonymize them:\n";
        std::size_t unnamed = 0;
        for (const std::string &name : summary.unanonymizableFilesDropped) {
            if (infrastructure::mayNameDroppedFile(name)) {
                m << "  " << name << "\n";
            } else {
                ++unnamed;
            }
        }
        if (unnamed > 0) {
            m << "  " << unnamed << " more, not named here: a name somebody gave can say whose\n"
                 "  library this is.\n";
        }
        m << "They are missing from this export on purpose. " + std::string(domain::product_names::kEngineDj) + "'s play history\n"
             "(hm.db) is one of them: real titles, artists and paths, plus which\n"
             "set each track was played in.\n\n";
    }
    if (summary.rekordboxUnknownSectionsRemoved > 0) {
        m << "Left out of the analysis files: " << summary.rekordboxUnknownSectionsRemoved
          << " section(s) of a kind Seabass does not\n"
             "know. A damaged list of cues can be among them, so a track may have\n"
             "fewer cues here than on the stick.\n\n";
    }
    if (!summary.rowsNotAnonymized.empty()) {
        m << "*** WARNING: " << summary.rowsNotAnonymized.size()
          << " row(s) still hold their real text, because the replacement\n"
             "    could not be written:\n";
        for (const std::string &row : summary.rowsNotAnonymized) {
            m << "      " << row << "\n";
        }
        m << "    DO NOT SHARE THIS EXPORT.\n\n";
    }
    if (!summary.unanonymizableFilesLeftBehind.empty()) {
        m << "*** WARNING: " << summary.unanonymizableFilesLeftBehind.size()
          << " file(s) that cannot be anonymized are STILL in this export,\n"
             "    because they could not be removed:\n";
        for (const std::string &name : summary.unanonymizableFilesLeftBehind) {
            m << "      " << name << "\n";
        }
        m << "    They hold real library data. DO NOT SHARE THIS EXPORT.\n\n";
    }

    m << "What's included vs. stripped, on every track:\n"
         "  KEPT as-is: format, file size, bitrate, duration, BPM, key,\n"
         "    hot/memory cue positions and colors, rating, play count,\n"
         "    last-played date, whether it's a streaming-service track,\n"
         "    playlist membership/position, the low-resolution monochrome\n"
         "    waveform preview actually used by this app, beatgrid.\n"
      + (options.keepWaveforms
             ? "  ALSO KEPT as-is, because this export was asked to keep the\n"
               "    waveforms: every waveform section of rekordbox's analysis\n"
               "    files (the colour and three-band previews and the\n"
               "    scrolling waveforms of the .EXT and .2EX files), " + std::string(domain::product_names::kEngineDj) + "'s\n"
               "    overview waveform, beat data, key and loudness, and the\n"
               "    .rgb overview files in OverviewData. They are numbers\n"
               "    derived from the audio and hold no text.\n"
             : std::string())
      + "  REPLACED with placeholder text (e.g. \"Track 014\"): title,\n"
         "    artist, comment, cue comments, filename/file path,\n"
         "    playlist/folder names.\n"
         "  REPLACED in " + std::string(domain::product_names::kEngineDj) + "'s links too: the service's id for a\n"
         "    streaming track, and the stick's name or a computer's\n"
         "    folders in a link to a cover.\n"
         "  EMPTIED: every other text field of the two databases that\n"
         "    Seabass does not know to be harmless. Composer, remixer,\n"
         "    Smartlists, the names of histories and hot cue banks and\n"
         "    the name of the device are among them.\n"
         "  REPLACED: the id an Engine library has of its own, and the\n"
         "    number each track has in rekordbox's own database, which\n"
         "    would be the same in every export of one library.\n"
         "  REPLACED in rekordbox's export.pdb: the name of a key, a\n"
         "    colour or a history that is not one of the usual ones.\n"
         "  REPLACED inside the analysis files too: the file path each\n"
         "    one embeds, which is where the artist, album and title\n"
         "    would otherwise still be readable.\n"
         "  ALSO INCLUDED: your player preference files (MYSETTING.DAT\n"
         "    and friends). They hold settings like LCD brightness and\n"
         "    jog feel, nothing about you or your music, and this app's\n"
         "    Device Profile feature cannot be tested without them.\n"
         "  ALSO SCRUBBED AND INCLUDED, unless it is listed as dropped\n"
         "    above: your Device Library Plus\n"
         "    database (exportLibrary.db), the mirror rekordbox keeps\n"
         "    beside export.pdb. Its titles, artists, albums, genres,\n"
         "    labels, playlist names, cue comments and file paths are\n"
         "    replaced the same way, and the same real track gets the\n"
         "    same placeholder in all three catalogs.\n"
         "  ALSO SCRUBBED AND INCLUDED: your My Tag vocabulary\n"
         "    (exportExt.pdb), "
      + (summary.rekordboxTagsRenamed > 0 ? std::to_string(summary.rekordboxTagsRenamed) + " name(s) replaced.\n"
                                          : "if this library had one.\n")
      + "    Every tag and category name in it is\n"
         "    replaced, the same way and for the same reason as the\n"
         "    matching names in the Device Library Plus database. The\n"
         "    file used to be left out entirely; it is kept now only\n"
         "    because it is scrubbed, and if that scrub does not land\n"
         "    the file is removed instead of sent.\n"
      + (summary.rekordboxPlaceholdersTruncated > 0
             ? "  CUT SHORT: " + std::to_string(summary.rekordboxPlaceholdersTruncated)
                 + " field(s) had no room for a whole\n"
                   "    placeholder. export.pdb keeps its text in fixed-length\n"
                   "    spans and a row cannot grow without reflowing its page,\n"
                   "    so a replacement that is longer than what it replaces is\n"
                   "    cut to fit. Track titles, filenames and paths put their\n"
                   "    hash first, so what a cut takes from those is the\n"
                   "    readable tail. The numbered ones (artists, albums,\n"
                   "    genres, labels, playlists, cue comments) put the number\n"
                   "    last, so a short field can lose the digits and leave two\n"
                   "    rows reading alike. That is this format, not the scrub\n"
                   "    going wrong, and it is worth knowing before you read two\n"
                   "    identical names as a bug.\n"
             : std::string())
      + (options.keepWaveforms
             ? "  REMOVED entirely: artwork images and original file paths.\n\n"
             : "  REMOVED entirely: artwork images, the detailed color and\n"
               "    scrolling waveform data rekordbox's own UI uses during\n"
               "    playback (not read by this app), and original file paths.\n\n")
      + "Everything above is CHECKED, not just intended: this export was\n"
         "read back through the app's own readers and every analysis file\n"
         "was inspected before the zip was written. Had anything still\n"
         "held real data, no file would have been produced.\n\n";

    // Raw only. This file is written before the zip exists and ends up
    // inside it, so the real compressed size cannot be stated here --
    // and the fixed-ratio guess that used to stand in its place was off
    // by more than double on a slimmed export (2.5 MB predicted, 1.1 MB
    // actual). A number that wrong is worse than no number; the app and
    // the CLI both report the real one once the file exists.
    m << "Output size: " << humanSize(summary.outputSizeBytes) << " before compression ("
      << summary.filesWritten << " files).\n\n";

    m << "Nothing has been sent anywhere; this only wrote a single zip\n"
         "file. Review its contents, then attach that zip to an email to\n"
         "sebas@kde.org if you'd like to help test against your\n"
         "hardware/library. This dataset may be published as part of the\n"
         "project's test suite. If there's anything in the hardware or\n"
         "notes text above you'd rather not have published, leave it out\n"
         "here and mention it directly in your email instead.\n";

    std::ofstream out(manifestPath, std::ios::binary | std::ios::trunc);
    out << m.str();
}

}  // namespace

bool AnonymizationSummary::succeeded() const
{
    bool anyAttempted = rekordboxAttempted || engineAttempted;
    bool anyFailed = (rekordboxAttempted && !rekordboxError.empty()) || (engineAttempted && !engineError.empty());
    // A file this export could not remove is a failed export, not a
    // warning in the manifest.
    //
    // These are the files nothing in Seabass can anonymize, which is why
    // they are removed rather than scrubbed: Engine's hm.db is real
    // titles, artists and paths plus which set each was played in, and a
    // slim-mode orphan analysis file still carries the real path of a
    // track deleted from the library. The removal can be refused (see
    // #35), the manifest already says so in capitals, and until now the
    // export still reported success and got zipped -- resting entirely
    // on the verifier noticing independently. It does notice the two
    // that sit in the layout, and it cannot notice an orphan analysis
    // file, which looks exactly like every other .DAT beside it.
    //
    // Reported in its own right, so the answer does not depend on which
    // of two checks happens to catch it.
    // A failed verification is a failed export: no zip was written.
    return anyAttempted && !anyFailed && !verificationFailed && outputError.empty()
        && refusalReason().empty();
}

std::function<bool(const fs::path &)> &AnonymizeLibrary::folderStaysForTesting()
{
    static std::function<bool(const fs::path &)> hook;
    return hook;
}

std::string AnonymizationSummary::refusalReason() const
{
    const auto listed = [](const std::vector<std::string> &items) {
        constexpr size_t Shown = 10;
        std::string out;
        for (size_t i = 0; i < items.size() && i < Shown; ++i) {
            out += "  " + items[i] + "\n";
        }
        if (items.size() > Shown) {
            out += "  and " + std::to_string(items.size() - Shown) + " more\n";
        }
        return out;
    };
    std::string reason;
    if (!rowsNotAnonymized.empty()) {
        reason += "The export was not written, because some names or texts in the rekordbox library could not be "
                  "replaced:\n"
                  + listed(rowsNotAnonymized) + "Please report this with the lines above.";
    }
    // The verifier reads titles and paths back, but not the names of cues
    // and loops: an Engine track refused at those would pass it.
    if (engineTracksRefused > 0) {
        reason += (reason.empty() ? "" : "\n");
        reason += "The export was not written, because " + std::to_string(engineTracksRefused)
            + " track(s) in the " + std::string(domain::product_names::kEngineDjLibrary) + " could not be anonymized. The first reason:\n  " + engineFirstRefusalReason
            + "\nPlease report this with the lines above.";
    }
    if (!unanonymizableFilesLeftBehind.empty()) {
        reason += (reason.empty() ? "" : "\n");
        reason += "The export was not written, because files that cannot be anonymized could not be removed from it:\n"
                  + listed(unanonymizableFilesLeftBehind)
                  + "Close other programs that may be using the export folder, then export again.";
    }
    return reason;
}

namespace
{

// Removes a folder of the export's own. Returns why something stayed, empty
// when nothing did.
std::string removeTree(const fs::path &folder)
{
    if (const auto &stays = AnonymizeLibrary::folderStaysForTesting(); stays && stays(folder)) {
        return {};
    }
    const auto removal = infrastructure::removeTree(folder);
    if (removal.ok()) {
        return {};
    }
    return pathToUtf8(removal.failedAt) + ": " + removal.error.message();
}

std::string zipThereMessage(const fs::path &outputPath)
{
    return "The export was not written: " + pathToUtf8(AnonymizeLibrary::zipPathFor(outputPath))
        + " is there already, and it would be lost. Choose another name, or move that file away, and export again.";
}

// Removes the whole output folder of an export that is refused. What is in
// it may be unscrubbed, so a folder that stays is said, after whatever else
// went wrong. An empty one that stays holds nothing to warn about.
void removeRefusedOutput(const std::string &outputDir, AnonymizationSummary &summary)
{
    const fs::path outputPath = pathFromUtf8(outputDir);
    const std::string why = removeTree(outputPath);
    const fs::path folder = infrastructure::longPathSafe(outputPath);
    std::error_code ec;
    const bool there = fs::exists(folder, ec);
    if (!ec && (!there || fs::is_empty(folder, ec)) && !ec) {
        return;
    }
    summary.outputError += (summary.outputError.empty() ? "" : "\n");
    summary.outputError += "the folder " + outputDir + " could not be removed and may still hold copies of your "
                           "library that are not anonymized. Delete it yourself, and do not share anything from it"
                           + (why.empty() ? std::string() : " (" + why + ")");
}

// Everything from the first copy on, into the output folder execute() made.
// May throw: execute() removes that folder then.
void writeExport(const std::optional<std::string> &rekordboxRoot, const std::optional<std::string> &engineRoot,
                 const std::string &outputDir, const AnonymizationOptions &options, ProgressReporter &reporter,
                 AnonymizationSummary &summary)
{
    const fs::path outputPath = pathFromUtf8(outputDir);

    // Set when a library whose anonymizer failed left its staging folder
    // behind and that folder could not be removed: no zip may be written
    // then, because the staging holds raw, never-scrubbed copies.
    bool failedStagingLeftBehind = false;
    const auto removeFailedStaging = [&](const fs::path &staging) {
        (void) removeTree(staging);
        // longPathSafe: past MAX_PATH, exists() on the plain path says "not
        // there" without an error, and the raw copies would be zipped.
        std::error_code ec;
        if (fs::exists(infrastructure::longPathSafe(staging), ec) || ec) {
            failedStagingLeftBehind = true;
        }
    };

    if (rekordboxRoot) {
        summary.rekordboxAttempted = true;
        auto result = infrastructure::rekordbox::anonymizeRekordboxLibrary(
            *rekordboxRoot, pathToUtf8(outputPath / "rekordbox"),
            options.slimForTesting, options.keepWaveforms, reporter);
        // The anonymizer copies the real files into its staging folder
        // first and scrubs them later, so after an error some of them
        // still hold the original data. Remove that library's staging
        // folder at once: the verifier below must not be the only thing
        // standing between those copies and the zip (#298).
        if (!result.errorMessage.empty()) {
            removeFailedStaging(outputPath / "rekordbox");
        }
        summary.rekordboxTracksAnonymized = result.tracksAnonymized;
        summary.rekordboxArtistsRenamed = result.artistsRenamed;
        summary.rekordboxPlaylistsRenamed = result.playlistsRenamed;
        summary.rekordboxTagsRenamed = result.tagsRenamed;
        summary.rekordboxPlaceholdersTruncated = result.placeholdersTruncated;
        summary.rekordboxUnknownSectionsRemoved = result.unknownSectionsRemoved;
        summary.rekordboxError = result.errorMessage;
        summary.unanonymizableFilesDropped.insert(summary.unanonymizableFilesDropped.end(),
                                                  result.removedUnanonymizableFiles.begin(),
                                                  result.removedUnanonymizableFiles.end());
        summary.unanonymizableFilesLeftBehind.insert(summary.unanonymizableFilesLeftBehind.end(),
                                                     result.unremovedUnanonymizableFiles.begin(),
                                                     result.unremovedUnanonymizableFiles.end());
        summary.rowsNotAnonymized.insert(summary.rowsNotAnonymized.end(), result.rowsNotAnonymized.begin(),
                                         result.rowsNotAnonymized.end());
    }

    if (engineRoot) {
        summary.engineAttempted = true;
        auto result = infrastructure::engine::anonymizeEngineLibrary(
            *engineRoot, pathToUtf8(outputPath / "engine"), options.slimForTesting,
            options.keepWaveforms, reporter);
        // Same as the rekordbox side above: a failed Engine anonymizer
        // leaves raw copies in its staging folder, and they must not
        // reach the zip (#298).
        if (!result.errorMessage.empty()) {
            removeFailedStaging(outputPath / "engine");
        }
        summary.engineTracksAnonymized = result.tracksAnonymized;
        summary.enginePlaylistsRenamed = result.playlistsRenamed;
        summary.engineTracksRefused = result.tracksRefused;
        summary.engineFirstRefusalReason = result.firstRefusalReason;
        summary.engineError = result.errorMessage;
        summary.unanonymizableFilesDropped.insert(summary.unanonymizableFilesDropped.end(),
                                                  result.removedUnanonymizableFiles.begin(),
                                                  result.removedUnanonymizableFiles.end());
        summary.unanonymizableFilesLeftBehind.insert(summary.unanonymizableFilesLeftBehind.end(),
                                                     result.unremovedUnanonymizableFiles.begin(),
                                                     result.unremovedUnanonymizableFiles.end());
    }

    // Checked before anything else is done: a failed library's staging
    // folder that could not be removed still holds raw, never-scrubbed
    // copies, so no zip may be written at all (#298), and running the
    // verifier would only add the misleading "this export still held real
    // data" message after an ordinary copy error. The copy failure is
    // reported, and so is the output folder if it cannot be removed now
    // either.
    if (failedStagingLeftBehind) {
        removeRefusedOutput(outputDir, summary);
        return;
    }

    std::uintmax_t rekordboxBytes = infrastructure::directoryTreeSizeBytes(outputPath / "rekordbox");
    std::uintmax_t engineBytes = infrastructure::directoryTreeSizeBytes(outputPath / "engine");
    summary.outputSizeBytes = rekordboxBytes + engineBytes;
    std::error_code countEc;
    for (const auto &entry : fs::recursive_directory_iterator(outputPath, countEc)) {
        if (entry.is_regular_file(countEc)) {
            ++summary.filesWritten;
        }
    }

    // The stick root is the parent of whichever catalog directory was
    // given; both live directly under it.
    if (rekordboxRoot || engineRoot) {
        const fs::path anyCatalog = pathFromUtf8(rekordboxRoot ? *rekordboxRoot : *engineRoot);
        writeFileListing(outputPath / "files.tsv", anyCatalog.parent_path(), summary.audioFilesListed);
    }

    const fs::path manifestFile = outputPath / "MANIFEST.txt";
    summary.manifestPath = pathToUtf8(manifestFile);
    writeManifest(manifestFile, summary, options);

    // Captured before the staging directory is removed below -- once
    // execute() returns, MANIFEST.txt only exists inside outputZipPath,
    // not as a standalone file a caller could read back off disk.
    {
        std::ifstream manifestIn(manifestFile, std::ios::binary);
        std::ostringstream manifestContent;
        manifestContent << manifestIn.rdbuf();
        summary.manifestText = manifestContent.str();
    }

    // outputDir was only ever a staging area -- the actual deliverable
    // is one zip file, not a directory tree the user has to remember to
    // zip themselves before emailing it. fs::path's own manipulation
    // (rather than raw string/separator surgery, which would need a
    // separate code path for Windows' wide path::value_type) keeps this
    // portable: a trailing separator makes filename() report empty, so
    // that case falls back to parent_path() first, then += appends
    // ".zip" without inserting a fresh separator.
    // The last thing before the zip exists: check that this export is
    // what the manifest above just promised it is. Everything the
    // anonymizers were supposed to scrub gets sampled back through the
    // app's own readers, and every analysis file's embedded path is read
    // in full, because that is where the leak was -- all 2744 of them
    // still held the real artist, album and title while the manifest
    // said original file paths were removed entirely.
    //
    // A failure refuses to write the zip at all. Producing the file and
    // describing the problem afterwards would leave a leaking export on
    // disk with a manifest inside it saying otherwise, which is exactly
    // the thing to avoid.
    // A file the anonymizer meant to remove and could not is the same
    // situation as a failed verification, and is refused the same way:
    // the tree goes, and no zip is written. The verifier below catches
    // the two that sit in the layout anyway, but not a slim-mode orphan
    // analysis file, which looks exactly like every other .DAT beside
    // it while still carrying the real path of a deleted track. See #35
    // for why that removal can fail at all.
    if (!summary.refusalReason().empty()) {
        removeRefusedOutput(outputDir, summary);
        return;
    }

    auto verification = infrastructure::verifyAnonymizedExport(outputDir);
    if (!verification.ok) {
        summary.verificationFailed = true;
        summary.verificationReport = verification.describe();
        removeRefusedOutput(outputDir, summary);
        return;
    }

    // Last thing before zipping: SQLite's side files, recreated by the
    // verification above when it read the OneLibrary mirror back. Nothing
    // opens the database after this point, so nothing recreates them.
    for (const char *sideFile : {"exportLibrary.db-shm", "exportLibrary.db-wal"}) {
        std::error_code sideEc;
        fs::remove(outputPath / "rekordbox" / "rekordbox" / sideFile, sideEc);
    }

    if (!options.replaceExistingZip && AnonymizeLibrary::zipIsThere(outputPath)) {
        // It came there while this ran.
        summary.outputError = zipThereMessage(outputPath);
        removeRefusedOutput(outputDir, summary);
        return;
    }
    const fs::path zipPath = AnonymizeLibrary::zipPathFor(outputPath);
    infrastructure::writeZipArchive(outputPath, zipPath);
    summary.outputZipPath = pathToUtf8(zipPath);
    std::error_code sizeEc;
    summary.finalZipBytes = fs::file_size(zipPath, sizeEc);

    // Not fs::remove_all: outputDir mirrors a real rekordbox/Engine
    // library, so it can hold a path past MAX_PATH, and remove_all never
    // returns on one -- it spins instead of reporting that it is stuck.
    // See infrastructure/long_paths.hpp.
    infrastructure::removeTreeBestEffort(outputPath);
}

}  // namespace

fs::path AnonymizeLibrary::zipPathFor(const fs::path &outputDir)
{
    fs::path zipPath = outputDir;
    if (zipPath.filename().empty()) {
        zipPath = zipPath.parent_path();
    }
    zipPath += ".zip";
    return zipPath;
}

bool AnonymizeLibrary::zipIsThere(const fs::path &outputDir)
{
    std::error_code ec;
    const fs::file_status status = fs::symlink_status(infrastructure::longPathSafe(zipPathFor(outputDir)), ec);
    // One that cannot be looked at cannot be written either, and that says why.
    return status.type() != fs::file_type::not_found && status.type() != fs::file_type::none;
}

AnonymizationSummary AnonymizeLibrary::execute(const std::optional<std::string> &rekordboxRoot,
                                                const std::optional<std::string> &engineRoot,
                                                const std::string &outputDir, const AnonymizationOptions &options,
                                                ProgressReporter &reporter)
{
    AnonymizationSummary summary;
    const fs::path outputPath = pathFromUtf8(outputDir);

    // The staging directory is created here and removed at the end, so it
    // must be ours from the start. A user who typed an existing folder as
    // the output ("/home/me/Music", with the .zip stripped by the GUI)
    // would otherwise get that folder zipped and deleted. Refuse anything
    // that already holds content, anything inside a library being read,
    // and anything that would swallow one.
    {
        std::error_code ec;
        const auto normalized = [&ec](const fs::path &p) { return pathToUtf8(fs::absolute(p, ec).lexically_normal()); };
        const auto contains = [](const std::string &outer, const std::string &inner) {
            return outer == inner || pathIsUnder(inner, outer);
        };
        const std::string out = normalized(outputPath);
        for (const auto &source : {rekordboxRoot, engineRoot}) {
            if (!source) {
                continue;
            }
            const std::string catalog = normalized(pathFromUtf8(*source));
            if (contains(catalog, out) || contains(out, catalog)) {
                summary.outputError = "the output location " + outputDir + " overlaps the library being read (" + *source
                                      + "); pick a folder of its own";
                return summary;
            }
        }
        // By the long form: on Windows the plain one says "not there" of a
        // folder past MAX_PATH, whatever it holds.
        const fs::path folder = infrastructure::longPathSafe(outputPath);
        // Through a link, the raw copies would be made in the folder it
        // leads to and stay there: removing a link leaves what it points at.
        if (infrastructure::folderKind(outputPath, ec) == infrastructure::FolderKind::Link) {
            summary.outputError = "The export was not written: " + outputDir + " is a link to another folder, where "
                                  "copies of your library that are not anonymized would be left behind. Pick a folder "
                                  "that is not a link, or a new name, and export again.";
            return summary;
        }
        const bool there = !ec && fs::exists(folder, ec);
        if (ec) {
            summary.outputError = "the output location " + outputDir + " could not be looked at (" + ec.message()
                                  + "); pick another one";
            return summary;
        }
        if (there) {
            if (!fs::is_directory(folder, ec)) {
                summary.outputError = "the output location " + outputDir + " exists and is not a directory";
                return summary;
            }
            if (!fs::is_empty(folder, ec) || ec) {
                summary.outputError = "the output directory " + outputDir + " already exists and is not empty; refusing to "
                                      "use it, since it would be removed when the zip is written. If it is the leftover "
                                      "of an earlier run that did not finish, delete it or choose another name";
                return summary;
            }
        }
    }

    if (!options.replaceExistingZip && zipIsThere(outputPath)) {
        summary.outputError = zipThereMessage(outputPath);
        return summary;
    }

    // Outside the try below: a folder that could not be made is not this
    // run's, and is never removed. From here on it is: made now, or empty
    // when it was looked at above.
    std::error_code made;
    fs::create_directories(infrastructure::longPathSafe(outputPath), made);
    if (made) {
        summary.outputError = "The export was not written: the folder " + outputDir + " could not be made ("
                              + made.message() + "). Pick another place and export again.";
        return summary;
    }

    // A stick pulled while it is read, a disk that fills: whatever is thrown,
    // what was staged may be raw and goes.
    try {
        writeExport(rekordboxRoot, engineRoot, outputDir, options, reporter, summary);
    } catch (const std::exception &e) {
        summary.outputError = std::string("The export was not written: ") + e.what()
                              + "\nCheck that the disk has room and the stick is still in, then export again.";
        removeRefusedOutput(outputDir, summary);
    }
    return summary;
}

}  // namespace seabass::application
