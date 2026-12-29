// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "application/ports/progress_reporter.hpp"

namespace seabass::application
{

struct AnonymizationOptions
{
    // Strips the export down to what a test suite needs: the three
    // catalogs and the cues, and none of the binary bulk.
    //
    //   - analysis files no track points at are removed rather than
    //     scrubbed and shipped (20.7 MB across 5976 files on a real
    //     stick, against 2 MB for all three catalogs)
    //   - Engine's overviewWaveFormData column is emptied, and its
    //     OverviewData directory of .rgb previews removed
    //   - m.db is vacuumed, so the pages freed by the two above are
    //     actually given back rather than left as slack
    //
    // What it never touches is the cue data. Engine keeps its cues in
    // PerformanceData.quickCues and .loops, right beside the waveform
    // column, and rekordbox keeps its in the analysis files rather than
    // in export.pdb -- so an export slimmed any harder than this could
    // not exercise a cue write at all, which is most of what the suite
    // is for.
    //
    // Off by default: a library someone submits is more useful whole,
    // and the unreferenced analysis files are a real on-stick condition
    // the cleanup features exist to find.
    bool slimForTesting = false;

    // Keeps every waveform the two analyses hold: all of rekordbox's
    // waveform sections in the ANLZ .DAT/.EXT/.2EX files (PWAV, PWV2 to
    // PWV7 and the rest), and Engine's overview blob, beat data and
    // OverviewData .rgb files. Nothing else changes: titles, artists,
    // paths, cue comments and every other identifying field are replaced
    // exactly as without it, and the export is read back the same way.
    //
    // For publishing real analysis data as a test fixture for the
    // analysis code, which needs the waveforms the default export drops
    // and has no use for them stripped. Waveforms are numbers derived
    // from the audio and carry no text. Wins over slimForTesting where
    // the two disagree: with both, the waveforms stay and only the
    // unreferenced analysis files go.
    bool keepWaveforms = false;

    // Free text captured verbatim into MANIFEST.txt (and shown back to
    // the caller before anything is sent anywhere) -- what hardware the
    // submitter uses, and anything they'd like tested. Not validated or
    // interpreted; the caller is responsible for warning that this text
    // may be published alongside the rest of the export.
    std::string hardware;
    std::string notes;

    // Set once a person agreed that the zip already at the output goes.
    // Otherwise an export never writes over one.
    bool replaceExistingZip = false;
};

struct AnonymizationSummary
{
    // Audio files listed in files.tsv. The files themselves are never
    // copied: they are gigabytes, and they are not the submitter's to
    // distribute. The listing is what lets the unreferenced-file and
    // orphan-cleanup paths run against shared data at all.
    int audioFilesListed = 0;
    bool rekordboxAttempted = false;
    int rekordboxTracksAnonymized = 0;
    int rekordboxArtistsRenamed = 0;
    int rekordboxPlaylistsRenamed = 0;
    // My Tag and tag category names rewritten in exportExt.pdb. Carried
    // so the manifest can put a number behind its claim that every one
    // of them is replaced; zero is correct for a library with no My Tags
    // and for one whose exportExt.pdb was dropped instead of scrubbed.
    int rekordboxTagsRenamed = 0;
    // Fields whose placeholder was cut short to fit the pdb's
    // fixed-length spans. Not a fault (see the anonymizer's own field of
    // the same name); reported so the manifest can say it happened,
    // because a reader comparing two rows that both end mid-word should
    // know that is the format, not the scrub going wrong.
    int rekordboxPlaceholdersTruncated = 0;
    // Sections of a kind nobody knows, left out of the analysis files.
    int rekordboxUnknownSectionsRemoved = 0;
    std::string rekordboxError;  // empty on success

    bool engineAttempted = false;
    int engineTracksAnonymized = 0;
    int enginePlaylistsRenamed = 0;
    // Tracks the Engine anonymizer could not touch: their real metadata is
    // still in the export, so it must not be shared. Surfaced in
    // MANIFEST.txt and by the CLI.
    int engineTracksRefused = 0;
    std::string engineFirstRefusalReason;
    std::string engineError;  // empty on success

    // Files neither anonymizer knows how to scrub, from both catalogs:
    // dropped rather than shipped. Named in MANIFEST.txt, because an
    // export that is deliberately missing files should say which ones
    // to whoever receives it -- hm.db, the Engine play history, is the
    // one that matters most. Both anonymizers kept these lists from the
    // day they were written and nothing read them until now.
    std::vector<std::string> unanonymizableFilesDropped;
    // The ones that could not be dropped, each with why. Nonempty means
    // the export holds real data and must not be shared, so it is said
    // in MANIFEST.txt as loudly as a refused track is.
    std::vector<std::string> unanonymizableFilesLeftBehind;
    // Rows whose placeholder could not be written, so the real text is
    // still there. A nonempty list fails the export, the same as a file
    // that could not be removed: both mean real library data is in it.
    std::vector<std::string> rowsNotAnonymized;

    // Only valid while execute() is still running -- the staging
    // directory this pointed to is removed once the zip below is
    // written. Callers should use outputZipPath/manifestText instead;
    // kept only for code inside this use case that needs it mid-run.
    std::string manifestPath;
    std::uintmax_t outputSizeBytes = 0;  // raw, uncompressed, before zipping
    int filesWritten = 0;                // files in the export, before zipping
    // A ratio-based estimate (real compression measurements against
    // actual rekordbox/Engine files, see estimateZippedBytes() in the
    // .cpp) baked into MANIFEST.txt's own text -- written *before* the
    // real zip exists (the manifest is itself one of the zipped files,
    // so it can't know its own archive's final exact size). Prefer
    // finalZipBytes below for anything reported after execute() returns.

    // The single .zip file this run actually produced -- everything
    // execute() wrote ends up in here; no loose directory is left
    // behind. Empty if execute() never got far enough to zip anything.
    std::string outputZipPath;
    std::uintmax_t finalZipBytes = 0;  // real fs::file_size(outputZipPath), not an estimate

    // Full contents of MANIFEST.txt, captured before the staging
    // directory (and the standalone copy of this file in it) is
    // removed -- callers needing to show or print this shouldn't read
    // it back off disk themselves; it's already inside outputZipPath by
    // the time execute() returns.
    std::string manifestText;

    // True if at least one catalog was attempted and none of the
    // attempted ones failed.
    // Set when the finished export failed its own verification (see
    // infrastructure/anonymization_verifier.hpp). No zip was written and
    // the staging directory was removed: there is nothing to share, which
    // is the point. If it could not be removed, outputError says so.
    bool verificationFailed = false;
    std::string verificationReport;
    // Set when the output location was refused before anything was
    // written: it already existed with content, or it lies inside a
    // library being read. Nothing was created or removed. Also set when
    // an export was refused and its folder, which may hold unscrubbed
    // copies, could not be removed.
    std::string outputError;

    bool succeeded() const;

    // Why an export with nothing else wrong was refused: rows or Engine
    // tracks that kept real text, files that could not be removed. What happened,
    // the first few of them, and what to do next, for the page and the
    // command line. Empty when neither is the case.
    std::string refusalReason() const;
};

// Produces a de-identified, structurally-real copy of one or both real
// libraries, zipped into a single outputZipPath (see
// AnonymizationSummary above) -- see
// infrastructure::rekordbox::anonymizeRekordboxLibrary and
// infrastructure::engine::anonymizeEngineLibrary for what each edit
// actually does to its catalog. Shared by both the maintainer fixture-
// regeneration workflow and the user-facing "export anonymized library"
// CLI command -- see seabass-cli's own `anonymize` subcommand.
//
// outputDir is used as a staging directory during the run (removed
// once the zip is written) -- the actual deliverable is
// outputDir + ".zip" alongside it, not outputDir itself.
class AnonymizeLibrary
{
public:
    // The zip an export into `outputDir` writes.
    static std::filesystem::path zipPathFor(const std::filesystem::path &outputDir);
    // Whether something is there already.
    static bool zipIsThere(const std::filesystem::path &outputDir);

    AnonymizationSummary execute(const std::optional<std::string> &rekordboxRoot,
                                  const std::optional<std::string> &engineRoot, const std::string &outputDir,
                                  const AnonymizationOptions &options,
                                  ProgressReporter &reporter = NullProgressReporter::instance());

    // For tests: asked before a failed library's staging folder or a
    // refused export's output folder is removed. True leaves the folder
    // as it is, as when another program holds a file in it.
    static std::function<bool(const std::filesystem::path &)> &folderStaysForTesting();
};

}  // namespace seabass::application
