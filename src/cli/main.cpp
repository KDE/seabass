// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/paths/absence_check.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "application/use_cases/onelibrary_sync_rows.hpp"
#include "application/path_key.hpp"
#include "application/ports/backup_store.hpp"
#include "application/ports/cue_writer.hpp"
#include "application/ports/library_reader.hpp"
#include "application/ports/operation_log.hpp"
#include "application/ports/removable_media_locator.hpp"
#include "application/use_cases/anonymize_library.hpp"
#include "application/use_cases/export_rekordbox_xml.hpp"
#include "application/use_cases/consolidate_duplicate_cues.hpp"
#include "domain/product_names.hpp"
#include "domain/unread_cues.hpp"
#include "application/use_cases/copy_beat_grids.hpp"
#include "application/use_cases/scan_library.hpp"
#include "application/use_cases/sync_libraries.hpp"
#include "application/use_cases/fill_file_sizes.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "cli/console.hpp"
#include "cli/onelibrary_write_report.hpp"
#include "cli/terminal_progress_reporter.hpp"
#include "cli/undoable_write.hpp"
#include "domain/cue_list_count.hpp"
#include "domain/cross_source_sync_conflict.hpp"
#include "domain/engine_tag_planning.hpp"
#include "domain/engine_update_planning.hpp"
#include "domain/fuzzy_matcher.hpp"
#include "domain/track_queries.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/file_clock.hpp"
#include "infrastructure/audio/qt_multimedia_pcm_source.hpp"
#include "musicanalyze/version.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/local/analysis_ledger_status.hpp"
#include "infrastructure/local/beat_grid_ledger_file.hpp"
#include "infrastructure/local/analysis_file_facts.hpp"
#include "infrastructure/local/cached_sample_rates.hpp"
#include "infrastructure/local/cue_origins_record.hpp"
#include "infrastructure/local/kept_engine_analysis_file.hpp"
#include "infrastructure/local/kept_rekordbox_analysis_file.hpp"
#include "infrastructure/local/engine_update_stick_facts.hpp"
#include "infrastructure/local/file_library_edit_lock_store.hpp"
#include "infrastructure/logging/file_operation_log.hpp"
#include "infrastructure/media/media_factory.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/local/rekordbox_analysis_source.hpp"
#include "infrastructure/rekordbox/rekordbox_waveform_reader.hpp"
#include "infrastructure/rekordbox/anlz_path_index.hpp"
#include "infrastructure/engine/rekordbox_key_parser.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/fs_remove.hpp"
#include "domain/onelibrary_cue_table.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "application/catalog_digest.hpp"
#include "cli/damage_filesystem.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "infrastructure/system/stick_hardware_info.hpp"

#include "domain/duplicate_cue_shift.hpp"
#include "infrastructure/audio/alignment_probe_factory.hpp"
#include "infrastructure/audio/duration_fill.hpp"
#include "infrastructure/audio/playback_timeline.hpp"
#ifdef SEABASS_HAVE_TAGLIB
#include "infrastructure/audio/taglib_metadata_probe.hpp"
#endif
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/utc_timestamp.hpp"
#include "seabass_commit_text.hpp"

#ifdef SEABASS_HAVE_QT_AUDIO
#include <QCoreApplication>
#endif

using seabass::application::AnonymizeLibrary;
using seabass::application::AnonymizationOptions;
using seabass::application::ConsolidateDuplicateCues;
using seabass::application::CueWriter;
using seabass::application::DetectedStick;
using seabass::application::LibraryReader;
using seabass::application::OperationLog;
using seabass::application::RemovableMediaLocator;
using seabass::application::ScanLibrary;
using seabass::cli::Color;
using seabass::cli::Console;
using seabass::domain::ConsolidationPlan;
using seabass::domain::FuzzyMatcher;
using seabass::domain::Track;
using seabass::domain::TrackPrioritizer;

namespace fs = std::filesystem;

namespace
{

constexpr size_t DefaultKeepBackups = 10;
constexpr size_t DefaultNeedsCuesLimit = 20;

void printUsage()
{
    Console::heading("Seabass: sync rekordbox and Denon Engine DJ libraries");
    Console::info("");
    Console::info("Seabass reads DJ track libraries off USB sticks prepared by rekordbox or");
    Console::info("Engine DJ (the format Denon's Prime-series gear uses), so cue points can");
    Console::info("eventually be kept in sync between the two. Right now, scanning (read-only");
    Console::info("reporting) and duplicate-track cue consolidation are implemented; syncing");
    Console::info("between the two formats is still in development.");
    Console::info("");
    Console::heading("Usage");
    Console::info("  seabass-cli scan [--rekordbox [PATH]] [--engine [PATH]] [--verbose] [--auto]");
    Console::info("                 [--track NAME] [--needs-cues [N]]");
    Console::info("  seabass-cli sync --rekordbox [PATH] --engine [PATH] [--dry-run] [--auto]");
    Console::info("  seabass-cli sync-after-export [--rekordbox [PATH]] [--engine [PATH]]");
    Console::info("  seabass-cli copy-beatgrids --rekordbox [PATH] --engine [PATH] [--dry-run] [--auto]");
    Console::info("                 [--unanalysed skip|fill|fill-lock] [--overwrite-engine-edits]");
    Console::info("                 [--track NAME] [--playlist NAME] [--waveforms]");
    Console::info("                 [--overwrite-player-waveforms]");
    Console::info("                 [--no-overview-file] [--zero-loudness]");
    Console::info("                 [--restore-engine-analysis | --let-player-analyse]");
    Console::info("  seabass-cli backups [--rekordbox [PATH]] [--engine [PATH]] [--clean] [--keep N]");
    Console::info("  seabass-cli analysis-ledger [--rekordbox [PATH]] [--engine [PATH]] [--reset]");
    Console::info("  seabass-cli kept-analysis [--rekordbox [PATH]] [--engine [PATH]]");
    Console::info("  seabass-cli export-xml [--rekordbox [PATH]] [--engine [PATH]] --out FILE");
    Console::info("                 [--prefer rekordbox|engine] [--exclude-ext EXT] [--map FROM=TO]");
    Console::info("                 [--keep-junk-cues]");
    Console::info("  seabass-cli anonymize [--rekordbox [PATH]] [--engine [PATH]] --out DIR");
    Console::info("                        [--slim] [--keep-waveforms] [--hardware TEXT] [--notes TEXT]");
    Console::info("  seabass-cli --help");
    Console::info("");
    Console::heading("Commands");
    Console::info("  scan     Reports every track and cue point found in a library, then checks");
    Console::info("           for duplicate copies of the same track with inconsistent cues (see");
    Console::info("           \"Duplicate-track cue consolidation\" below). Scanning itself never");
    Console::info("           modifies anything; consolidating duplicates does write, but only");
    Console::info("           after backing up the file(s) it's about to change, and only with");
    Console::info("           your confirmation unless --auto is given.");
    Console::info("  sync     Matches tracks between one rekordbox source and one Engine source by");
    Console::info("           filename and duration, and syncs their cues (see \"Sync\" below).");
    Console::info("           Two phases, always: first it analyzes both libraries and prints the");
    Console::info("           full proposal (what would move where, and what can't be applied");
    Console::info("           yet) without touching anything; only then does it ask you to");
    Console::info("           confirm (unless --auto or --dry-run) before writing anything.");
    Console::info("  sync-after-export  Compares one stick's rekordbox export with its Engine");
    Console::info(("           library and prints what Sync after "
                  + std::string(seabass::domain::product_names::kRekordbox)
                  + " Export would bring").c_str());
    Console::info("           into Engine: playlists, tracks, membership, ratings and comments,");
    Console::info("           cues, what goes back onto rekordbox, the choices only you can make,");
    Console::info("           and what Engine keeps as its own. Each row says why, and [x] marks");
    Console::info("           what the app ticks by default. Read-only, always: it never prompts");
    Console::info("           and never writes. Both catalogs must be on the same stick. Exits 0");
    Console::info("           when there is nothing to do, 1 when there is, 2 on an error.");
    Console::info("  copy-beatgrids  Copies rekordbox's beat grid onto the same track in the");
    Console::info("           stick's Engine library, as the grid the player plays by; Engine's own");
    Console::info("           analysis stays, so the player can go back to it. Tracks the player");
    Console::info("           has not analysed yet, and grids locked or moved on the player, are");
    Console::info("           left alone. A grid Seabass copied before is recognised by the record");
    Console::info("           it keeps on the stick (Seabass/beat-grids.tsv), so a grid corrected in");
    Console::info("           rekordbox can be copied again. Checks every track first and prints");
    Console::info("           how many grids would be written, then asks before writing (unless");
    Console::info("           --auto; --dry-run stops after the check), and backs up Engine first.");
    Console::info("           With --waveforms (an experiment) it copies rekordbox's whole analysis:");
    Console::info("           the waveform goes where the player has drawn none (a waveform the");
    Console::info("           player drew is left alone unless --overwrite-player-waveforms is");
    Console::info("           given), and a track the player has not analysed is completed (grid,");
    Console::info("           waveform, key and tempo) when rekordbox has all of it, so the player");
    Console::info("           need not analyse it.");
    Console::info("           Exits 1 if a track could not be written.");
    Console::info("  backups  Lists the backups seabass-cli has made on a stick (see \"Backups\"");
    Console::info("           below). With --clean, deletes the oldest ones so at most --keep");
    Console::info("           N remain (default " + std::to_string(DefaultKeepBackups) +
                   "), freeing space on the stick.");
    Console::info("           The backups of a save that did not finish are kept as well.");
    Console::info("  analysis-ledger  Prints the record Seabass keeps on a stick of the tracks its own");
    Console::info("           analyser analysed (Seabass/analysis.tsv.gz): for each, the file as it");
    Console::info("           was analysed, the revisions of the analyser, the tempo range, the beat");
    Console::info("           grid each library was left with and the key heard. Says how many were");
    Console::info("           analysed by an older analyser than this Seabass has, and how sure the");
    Console::info("           analyser was of each grid and key (stored only). Read-only, unless");
    Console::info("           --reset. Exits 1 when the record cannot be read.");
    Console::info("  kept-analysis  Counts the analyses rekordbox and the player made that Seabass");
    Console::info("           keeps on a stick so they can be restored (Seabass/rekordbox-analysis and");
    Console::info("           Seabass/engine-analysis): how many tracks, how many bytes, and how many");
    Console::info("           of them are of tracks no longer on the stick. Read-only.");
    Console::info("  export-xml  Writes a rekordbox collection XML (the DJ_PLAYLISTS file");
    Console::info("           rekordbox imports on a computer) covering every catalog given,");
    Console::info("           with their cues merged. This is the one route into rekordbox's own");
    Console::info("           library: it imports no stick format directly, so cues set on Denon");
    Console::info("           gear reach rekordbox this way or not at all. Read-only apart from");
    Console::info("           the file named by --out.");
    Console::info("  anonymize  Writes a de-identified, structurally-real copy of one or both");
    Console::info("           libraries to --out DIR: every real track is kept, and its");
    Console::info("           titles/artists/comments/filenames/playlist");
    Console::info("           names are replaced with placeholders, artwork and detailed color");
    Console::info("           waveform data are dropped, everything else (BPM/key/cues/ratings/");
    Console::info("           play counts/playlist structure) is kept as-is. Never sends anything");
    Console::info("           anywhere, only ever writes DIR.zip, and never over one that is");
    Console::info("           there already. Useful for building a realistic,");
    Console::info("           privacy-safe test dataset, whether for this project's own test suite");
    Console::info("           or to send to its maintainer (see the notice this command prints).");
    Console::info("");
    Console::heading("Options");
    Console::info("  --rekordbox [PATH]  Scan a rekordbox USB export. PATH is the folder that");
    Console::info("                      contains \"rekordbox/\" and \"USBANLZ/\" (i.e. the");
    Console::info("                      \"PIONEER\" folder itself). If PATH is omitted, an");
    Console::info("                      inserted USB stick is auto-detected.");
    Console::info("  --engine [PATH]     Scan an Engine Library. PATH is the folder that");
    Console::info("                      contains \"Database2/\" (i.e. the \"Engine Library\"");
    Console::info("                      folder itself). If PATH is omitted, an inserted USB");
    Console::info("                      stick is auto-detected.");
    Console::info("  --auto              Skip the confirmation prompt (scan: for consolidating an");
    Console::info("                      unambiguous duplicate group; sync: for applying the");
    Console::info("                      analyzed plan). Never changes *what* gets decided:");
    Console::info("                      conflicts are still resolved the same way, and anything");
    Console::info("                      unwritable is still only reported, never guessed at.");
    Console::info("  --dry-run           sync and copy-beatgrids: run the analysis and print the");
    Console::info("                      full proposal, then stop: never prompts, never writes.");
    Console::info("  --reset             analysis-ledger only: move a record that cannot be used");
    Console::info("                      aside, to analysis.tsv.gz.unreadable-<UTC time> in the");
    Console::info("                      same folder (nothing is deleted), so the next save starts");
    Console::info("                      a new one. A record that can be read is never moved.");
    Console::info("  --force             Write even while a Seabass window on this machine is");
    Console::info("                      editing the same library (its unsaved changes may then");
    Console::info("                      overwrite yours, or yours theirs), or after a save that");
    Console::info("                      did not finish. Off by default.");
    Console::info("  --track NAME        Show only tracks whose title, artist, or filename");
    Console::info("                      fuzzy-matches NAME (typo-tolerant, case-insensitive).");
    Console::info("                      Shows every match, including ones with no cues yet,");
    Console::info("                      unlike the default report, which only samples tracks");
    Console::info("                      that already have cues. copy-beatgrids: copy only to");
    Console::info("                      the tracks whose title, or \"artist - title\", contains");
    Console::info("                      NAME (case-insensitive, not fuzzy).");
    Console::info("  --needs-cues [N]    List cue-less tracks worth setting cues on, most");
    Console::info("                      \"worth it\" first: highest rekordbox play count, or");
    Console::info("                      most recently played on Engine (Engine has no play");
    Console::info("                      count, only a last-played timestamp). Defaults to the");
    Console::info("                      top " + std::to_string(DefaultNeedsCuesLimit) +
                   "; pass N to change that, or 0 for no limit.");
    Console::info("  --out DIR|FILE      anonymize: the directory to write to; export-xml: the");
    Console::info("                      XML file to write");
    Console::info("  --prefer WHICH      export-xml only: rekordbox or engine (default rekordbox).");
    Console::info("                      A hot cue slot holds one cue, so where two catalogs");
    Console::info("                      disagree about it the preferred one wins and the other");
    Console::info("                      position is reported as a conflict. Cue on Denon gear?");
    Console::info("                      Pass --prefer engine.");
    Console::info("  --exclude-ext EXT   export-xml only: leave every file with this extension out");
    Console::info("                      of the collection (repeatable). \"--exclude-ext flac\" is");
    Console::info("                      how a library for a FLAC-less player like the XDJ-RX2");
    Console::info("                      gets built without moving any files.");
    Console::info("  --map FROM=TO       export-xml only: rewrite path prefix FROM to TO, longest");
    Console::info("                      match wins (repeatable). For when the files no longer");
    Console::info("                      live where the catalog recorded them.");
    Console::info("  --keep-junk-cues    export-xml only: keep the memory cues at 0:00 that are");
    Console::info("                      otherwise dropped");
    Console::info("                      and MANIFEST.txt. Required.");
    Console::info("  --slim              anonymize only: the three catalogs and the cues, without");
    Console::info("                      the binary bulk: unreferenced analysis files, Engine's");
    Console::info("                      waveform blobs and .rgb previews all go. For building a");
    Console::info("                      test fixture; leave off for a library you are submitting.");
    Console::info("  --keep-waveforms    anonymize only: keep every waveform of both analyses:");
    Console::info("                      rekordbox's colour, three-band and scrolling waveform");
    Console::info("                      sections, Engine's overview and the .rgb previews. All");
    Console::info("                      identifying text is still replaced. Wins over --slim for");
    Console::info("                      the waveforms. For a fixture that tests the analysis code.");
    Console::info("  --hardware TEXT     anonymize only: what hardware you use, saved into");
    Console::info("                      MANIFEST.txt verbatim. Optional.");
    Console::info("  --notes TEXT        anonymize only: anything you'd like tested, saved into");
    Console::info("                      MANIFEST.txt verbatim. Optional.");
    Console::info("  --unanalysed WHAT   copy-beatgrids only: what to do with a track the player");
    Console::info("                      has not analysed yet. skip (the default) leaves it alone;");
    Console::info("                      fill gives it the grid, at the file's own sample rate;");
    Console::info("                      fill-lock also locks the grid. The fill modes are for");
    Console::info("                      testing on hardware: what a player then does is not known.");
    Console::info("  --overwrite-engine-edits  copy-beatgrids only: write over a grid that is");
    Console::info("                      locked, or was moved on the player. Off by default.");
    Console::info("  --playlist NAME     copy-beatgrids only: copy only to the tracks of this");
    Console::info("                      rekordbox playlist (its whole path, or its own name;");
    Console::info("                      case-insensitive). Repeatable.");
    Console::info("  --waveforms         copy-beatgrids only, an experiment: copy rekordbox's");
    Console::info("                      waveform too, where the player has drawn none, and");
    Console::info("                      complete the tracks the player has not analysed from");
    Console::info("                      rekordbox's analysis. Not with --unanalysed fill or");
    Console::info("                      fill-lock.");
    Console::info("  --overwrite-player-waveforms  copy-beatgrids --waveforms: write over the");
    Console::info("                      waveform the player drew. Off by");
    Console::info("                      default: such a waveform is left alone.");
    Console::info("  --no-overview-file  copy-beatgrids --waveforms, for testing on hardware:");
    Console::info("                      leave out the overview file the player keeps beside");
    Console::info("                      its database (Database2/OverviewData).");
    Console::info("  --zero-loudness     copy-beatgrids --waveforms, for testing on hardware:");
    Console::info("                      write zero loudness into the tracks it completes.");
    Console::info("  --restore-engine-analysis  copy-beatgrids: put back the player's own");
    Console::info("                      analysis, kept on the stick when a copy replaced it, and");
    Console::info("                      copy nothing. A track changed on the player since is");
    Console::info("                      left alone unless --overwrite-engine-edits is given;");
    Console::info("                      one the player analysed again since is always left alone.");
    Console::info("  --let-player-analyse  copy-beatgrids: mark the analysed tracks for the");
    Console::info("                      player to analyse again, and copy nothing. The player's");
    Console::info("                      own analysis is kept on the stick first, so it can be");
    Console::info("                      put back until the player has analysed them. A track");
    Console::info("                      whose beat grid is locked, was moved on the player or");
    Console::info("                      cannot be read is left alone unless");
    Console::info("                      --overwrite-engine-edits is given.");
    Console::info("  --verbose           Print extra detail (resolved paths, per-item");
    Console::info("                      diagnostics). Default output is already");
    Console::info("                      informational, not silent. This adds more on top.");
    Console::info("  --help, -h          Show this help and exit.");
    Console::info("");
    Console::heading("Auto-detection");
    Console::info("  Run \"seabass-cli scan\" with no --rekordbox/--engine PATH to auto-detect");
    Console::info("  inserted USB stick(s). A single stick often carries both a \"PIONEER\" folder");
    Console::info("  and an \"Engine Library\" folder side by side. If so, both are scanned and");
    Console::info("  reported. Scanning is read-only, so if more than one stick is mounted, ALL of");
    Console::info("  them get scanned (each report labeled with the stick it came from); pass");
    Console::info("  --rekordbox/--engine with a PATH to scan just one specific stick instead.");
    Console::info("  \"seabass-cli backups\", which can delete old backups, is stricter: it always");
    Console::info("  requires a single unambiguous stick and will ask you to specify one.");
    Console::info("");
    Console::heading("Duplicate-track cue consolidation");
    Console::info("  A stick can hold the same track more than once (re-imports, duplicate");
    Console::info("  rows). If exactly one copy has hot cues and the others have none, Seabass");
    Console::info("  offers to copy those cues onto the cue-less copies. This runs as the last");
    Console::info("  step of a scan, after all reporting is done, for both rekordbox and Engine.");
    Console::info("  If copies have cues that actually *differ*, that's reported as a conflict and");
    Console::info("  never touched: you decide by hand which copy is right.");
    Console::info("");
    Console::heading("Sync");
    Console::info("  Matches tracks between a rekordbox source and an Engine source by filename +");
    Console::info("  duration, then for each matched pair: if only one side has cues, they'd move");
    Console::info("  to the other side; if both have the *same* cues, nothing happens; if both");
    Console::info("  have *different* cues, that's a conflict, resolved by which side's underlying");
    Console::info("  file was modified more recently (a heuristic, not a true edit timestamp,");
    Console::info("  documented as such, not treated as certain). Both directions can be written");
    Console::info("  now. Writing to rekordbox (rewriting the target track's ANLZ .EXT file) is the");
    Console::info("  least-proven part of Seabass: validated by round-tripping real files and");
    Console::info("  cross-checking with an independent reader, but not yet confirmed against real");
    Console::info("  rekordbox software or real CDJ/XDJ hardware. Verify on your own gear before");
    Console::info("  trusting it for a gig. The full proposal is always printed before anything is");
    Console::info("  written: --auto only skips the confirmation prompt afterwards, it never");
    Console::info("  skips the analysis step.");
    Console::info("");
    Console::info("  On positions: the same cue rarely sits at the same millisecond in two");
    Console::info("  catalogs. rekordbox keeps a pad in more than one list of its own that can");
    Console::info("  disagree by half a second, and every cross-format conversion rounds, so two");
    Console::info("  cues within half a second are treated as the same cue rather than as a");
    Console::info("  difference. Quantize on the player hides the small ones (it snaps the");
    Console::info("  moment a cue fires to the beat grid), but it never changes what is stored,");
    Console::info("  and a cue further off than half a quantize step snaps to the next beat");
    Console::info("  instead of the one you meant.");
    Console::info("");
    Console::heading("Backups");
    Console::info("  Every write Seabass makes (duplicate-cue consolidation, sync) backs up the");
    Console::info("  file(s) it's about to touch first, under");
    Console::info("  \"<stick root>/Seabass/backups/<timestamp>-<label>/\", shared across");
    Console::info("  rekordbox and Engine, since both live under the same stick root. Nothing");
    Console::info("  is ever deleted automatically; run \"seabass-cli backups --clean\" yourself to");
    Console::info("  prune old ones once they've accumulated (default: keep the " +
                   std::to_string(DefaultKeepBackups) + " most recent).");
    Console::info("  A command starts writing only when the stick has the room to put everything");
    Console::info("  back. If a write fails, it does so by itself, says so, and exits with 1. If");
    Console::info("  that cannot be finished, or the command is stopped midway, the backup stays");
    Console::info("  and Seabass offers Undo Last Save when it opens the stick. Until then a");
    Console::info("  command does not write to it, unless told to with --force. A single track");
    Console::info("  whose own analysis file or Engine row is damaged stops nothing: it is left");
    Console::info("  as it is and named, and the others are written.");
    Console::info("  \"scan\" finishes one library before it begins the next: the ones finished");
    Console::info("  before a failure stay as written, and are named. \"copy-beatgrids\" also exits");
    Console::info("  with 1 when the check before the write finds a row it cannot write. That row");
    Console::info("  is named; the others are written and stay.");
    Console::info("  Every write is also appended to a plain-text log at");
    Console::info("  \"<stick root>/Seabass/seabass.log\" (what was copied, to/from which track id,");
    Console::info("  and which backup covers it), kept forever, since it's just text.");
    Console::info("");
    Console::heading("Examples");
    Console::info("  seabass-cli scan                              # auto-detect an inserted stick");
    Console::info("  seabass-cli scan --rekordbox                  # auto-detect, rekordbox side only");
    Console::info("  seabass-cli scan --rekordbox /media/me/NEXUS  # scan a specific rekordbox stick");
    Console::info("  seabass-cli scan --engine /media/me/NEXUS --verbose");
    Console::info("  seabass-cli scan --engine --auto              # also auto-fix unambiguous duplicates");
    Console::info("  seabass-cli backups                           # list backups on an inserted stick");
    Console::info("  seabass-cli backups --clean --keep 3          # keep only the 3 most recent");
    Console::info("  seabass-cli scan --engine --track concorde    # look up a track by (fuzzy) name");
    Console::info("  seabass-cli scan --rekordbox --needs-cues 10  # top 10 most-played tracks with no cues");
    Console::info("  seabass-cli export-xml --rekordbox --engine --prefer engine --out rb.xml");
    Console::info("  seabass-cli export-xml --engine --exclude-ext flac --out rb.xml  # no FLAC for the RX2");
    Console::info("  seabass-cli sync --rekordbox --engine --dry-run  # see the proposal, change nothing");
    Console::info("  seabass-cli sync --rekordbox --engine            # analyze, then confirm before writing");
    Console::info("  seabass-cli sync-after-export                    # what a rekordbox export changed for Engine");
    Console::info("  seabass-cli copy-beatgrids --rekordbox --engine --dry-run  # which grids would be copied");
}

// Which tracks printReport shows detail for, beyond the always-printed
// summary counts. With neither set, it falls back to the original
// behavior: up to 5 tracks that have cues, as a representative sample.
struct ReportOptions
{
    std::optional<std::string> trackFilter;  // fuzzy match against title/artist/filename
    bool needsCues = false;
    size_t needsCuesLimit = 20;
};

constexpr double MinFuzzyMatchScore = 0.4;

std::string formatTimestamp(std::chrono::system_clock::time_point tp)
{
    return seabass::infrastructure::utcTimestamp(tp, "%Y-%m-%d");
}

void printTrackDetail(const Track &track)
{
    Console::info("");
    Console::info(Console::colorize(track.title, Color::Bold) + " (" + track.artist + ") [" +
                   std::to_string(static_cast<int>(track.durationSeconds)) + "s]");
    Console::verbose("  id=" + track.sourceId + " file=" + track.filename);
    if (track.playCount) {
        Console::info("  plays: " + std::to_string(*track.playCount));
    }
    if (track.lastPlayedAt) {
        Console::info("  last played: " + formatTimestamp(*track.lastPlayedAt));
    }
    for (const auto &playlist : track.playlists) {
        Console::info("  playlist: " + playlist.name + " (position " + std::to_string(playlist.position) + ")");
    }

    if (track.cues.empty()) {
        Console::info(Console::colorize("  no cues yet", Color::Gray));
        return;
    }
    for (const auto &cue : track.cues) {
        bool isHot = cue.kind == seabass::domain::CuePoint::Kind::Hot;
        std::string line = std::string("  ") + (isHot ? "hot" : "mem") + " " + std::to_string(cue.hotCueNumber) +
                            " @ " + std::to_string(static_cast<long>(cue.positionMs)) + "ms";
        if (cue.isLoop) {
            line += "-" + std::to_string(static_cast<long>(cue.loopEndMs)) + "ms (loop)";
        }
        Console::info(Console::colorize(line, isHot ? Color::Cyan : Color::Gray) + " " + cue.color +
                       (cue.comment.empty() ? "" : (" \"" + cue.comment + "\"")));
    }
}

void printReport(const std::string &heading, const std::vector<Track> &tracks, const ReportOptions &options)
{
    int tracksWithCues = 0;
    int totalCues = 0;
    for (const auto &track : tracks) {
        if (!track.cues.empty()) {
            tracksWithCues++;
            totalCues += static_cast<int>(track.cues.size());
        }
    }

    Console::info("");
    Console::heading(heading);
    Console::info("  tracks:           " + std::to_string(tracks.size()));
    Console::info("  tracks with cues: " + std::to_string(tracksWithCues));
    Console::info("  total cues:       " + std::to_string(totalCues));
    // #60: the analysis files whose legacy cue lists (what an XDJ-RX2
    // shows) disagree with the modern ones, as the cue pass found them.
    // Said only once every file was examined; otherwise how many could
    // not be read. Nothing for a catalog without analysis files.
    const std::string cueLists = seabass::domain::describeCueListCount(seabass::domain::countCueLists(tracks), true);
    if (!cueLists.empty()) {
        Console::info("  " + cueLists);
    }

    if (!options.trackFilter && !options.needsCues) {
        int shown = 0;
        for (const auto &track : tracks) {
            if (track.cues.empty() || shown >= 5) {
                continue;
            }
            shown++;
            printTrackDetail(track);
        }
        return;
    }

    std::vector<Track> candidates = tracks;

    if (options.trackFilter) {
        struct ScoredTrack
        {
            Track track;
            double score;
        };
        std::vector<ScoredTrack> scored;
        for (const auto &track : candidates) {
            double score = std::max({FuzzyMatcher::score(*options.trackFilter, track.title),
                                      FuzzyMatcher::score(*options.trackFilter, track.artist),
                                      FuzzyMatcher::score(*options.trackFilter, track.filename)});
            if (score >= MinFuzzyMatchScore) {
                scored.push_back({track, score});
            }
        }
        std::sort(scored.begin(), scored.end(), [](const auto &a, const auto &b) { return a.score > b.score; });
        candidates.clear();
        for (auto &s : scored) {
            candidates.push_back(std::move(s.track));
        }
    }

    if (options.needsCues) {
        candidates = TrackPrioritizer::tracksNeedingCues(candidates, options.needsCuesLimit);
    }

    if (candidates.empty()) {
        Console::info("");
        Console::info(options.trackFilter ? "no tracks matching \"" + *options.trackFilter + "\""
                                           : "no tracks need cues");
        return;
    }

    for (const auto &track : candidates) {
        printTrackDetail(track);
    }
}

// Fills in the lengths neither catalog recorded, so duplicate detection
// has the one field that can tell a radio edit from an extended mix.
// Engine leaves `length` NULL on every track it has not analyzed (77.6%
// of rows on a real stick), and without a length DuplicateTrackFinder
// refuses to group at all -- see its header.
void fillDurations(std::vector<Track> &tracks, const std::string &libraryPath)
{
    const auto result = seabass::infrastructure::audio::fillTrackDurations(tracks, libraryPath);
    if (result.probed > 0 || result.fromCache > 0) {
        Console::verbose("durations: " + std::to_string(result.alreadyKnown) + " from catalog, " +
                          std::to_string(result.fromCache) + " cached, " + std::to_string(result.probed) +
                          " probed, " + std::to_string(result.unreadable) + " still unknown");
    }
}

std::vector<Track> scanPath(LibraryReader &reader, const std::string &libraryPath)
{
    seabass::cli::TerminalProgressReporter progress;
    reader.setProgressReporter(progress);

    ScanLibrary useCase(reader);
    auto tracks = useCase.execute();
    fillDurations(tracks, libraryPath);
    return tracks;
}

std::vector<Track> scanPath(std::unique_ptr<LibraryReader> reader, const std::string &libraryPath)
{
    return scanPath(*reader, libraryPath);
}

// Engine's tracks were read and its playlists were not (#643). `consequence`
// finishes "..., so ".
std::string enginePlaylistsUnreadText(const std::string &why, const std::string &consequence)
{
    return "The songs in the playlists of this stick's Engine Library could not be read (" + why + "), so " + consequence
        + ". Try again; if it says the same, that library is damaged: restore the stick from a backup, or export your "
          "playlists to it again from Engine DJ.";
}

// scanPath for an Engine library, with Engine's cues at each file's own
// sample rate (docs/sync-after-rekordbox-export-plan.md, step 6b): a row
// the player has not analysed yet records no rate, and without a source
// the reader takes 44.1 kHz, which reads a 48 kHz file's cues 9 percent
// late. The rate comes from the stick's metadata cache, or a probe of the
// file, as the app's Cues stage and sync-after-export take it.
//
// What was probed is never saved: scan, sync and export-xml read the
// stick before anything is asked, and the cache file is the app's to
// keep. A stick the app has read has most rates cached already.
struct EngineFileRates
{
    explicit EngineFileRates(const std::string &enginePath)
        : rates(seabass::infrastructure::paths::stickRootForCatalogPath(enginePath), probe)
    {
    }
    // For the reader and the writer alike, so that cues are written at the
    // rate they were read at (#433). Outlives what it is given to.
    std::function<std::optional<double>(const std::string &)> source()
    {
        return [this](const std::string &file) { return rates.rateOrStartOf(file); };
    }
#ifdef SEABASS_HAVE_TAGLIB
    seabass::infrastructure::audio::TagLibMetadataProbe probe;
#else
    seabass::application::NullTrackMetadataProbe probe;
#endif
    seabass::infrastructure::local::CachedSampleRates rates;
};

// Why cues can be neither taken from the Engine row `track` nor written to
// it (`into`), for the user; empty when they can. A row without a sample
// rate whose file gives none either has them at a guess, or had at the scan
// (#433). Asked before anything of the track is written.
std::string engineCuesUnplaceable(seabass::infrastructure::engine::LibdjinteropEngineCueWriter &writer, const Track &track,
                                  bool into)
{
    if (track.format != "engine" || !track.cueRateUnverified) {
        return {};
    }
    try {
        if (into) {
            writer.requireCueRate(track.sourceId);
        }
        // Planned at a guess when the scan could not read the file.
        writer.requirePlacedCues(track.cues, track.title.empty() ? track.filename : track.title);
        return {};
    } catch (const seabass::infrastructure::engine::DamagedEngineRowError &e) {
        return e.what();
    }
}

// `playlistsUnread`, when given, gets why its playlists did not read.
std::vector<Track> scanEnginePath(const std::string &enginePath, std::string *playlistsUnread = nullptr)
{
    EngineFileRates files(enginePath);
    auto &rates = files.rates;
    seabass::infrastructure::engine::LibdjinteropEngineReader reader(enginePath);
    reader.setSampleRateSource(files.source());
    reader.setLeadInSource([&rates](const std::string &file) { return rates.leadInOf(file); });
    std::vector<Track> tracks = scanPath(reader, enginePath);
    if (playlistsUnread != nullptr) {
        *playlistsUnread = reader.playlistsUnread();
    }
    Console::verbose("sample rates probed: " + std::to_string(rates.probes()));
    return tracks;
}

// Last step of a scan: find duplicate tracks and, where an unambiguous
// consolidation is possible and a CueWriter exists for this format, offer
// to apply it (backing up first). writer/backupStore/log may be null when
// the format has no write path yet -- such duplicates are still detected
// and reported, just never modified.
//
// filesToBackUpFor resolves which underlying file(s) a given track's data
// lives in -- for Engine that's always the same m.db regardless of track,
// but for rekordbox each track's cues live in its own ANLZ .EXT file, so
// the backup target genuinely depends on which track is being written.
// `acquireLocks` is called once, immediately before the first write, and
// `guard` holds what it returns until everything is written or put back. Not before: taking
// the stick's write lock creates Seabass/backups/.write.lock on the
// stick, and the lock's destructor releases the lock without removing
// the file. `scan` is documented as reading only, so a scan that took
// the lock up front left a file behind on every stick it looked at --
// including one the rig points read-only checks at, and including a
// reference stick nobody meant to touch. Almost every scan finds nothing
// to consolidate, and one that does still asks before writing.
// True when it wrote cues, all of them.
bool handleDuplicates(const std::string &formatName, const std::string &stickRoot, const std::vector<Track> &tracks,
                       CueWriter *writer,
                       seabass::cli::UndoableWrite &guard, OperationLog *log,
                       const std::function<std::vector<std::string>(const std::string &)> &filesToBackUpFor,
                       bool autoMode,
                       const std::function<std::vector<std::unique_ptr<seabass::infrastructure::backup::StickWriteLock>>()>
                           &acquireLocks,
                       bool listGroups,
                       const std::function<void(const Track &, const std::vector<seabass::domain::CuePoint> &)>
                           &afterWrite = {},
                       const std::function<std::string(const Track &, bool into)> &unplaceable = {})
{
    // Copies of one song are often not sample-aligned, and every cue this
    // copies crosses from one copy to another: each group with cues is
    // lined up first (domain/duplicate_cue_shift.hpp), and a copy that
    // cannot be is never copied onto. Byte-identical copies need no
    // decoder; anything else needs this build's.
    // The stick's cache is read, so pairs the app has already measured
    // are not decoded again, but never written: `scan` writes nothing on
    // the stick until it asks to (see above), and a cache file is a write.
    auto alignment = seabass::infrastructure::audio::makeAudioAlignmentProbe(
        stickRoot, seabass::infrastructure::local::CachedAudioAlignmentProbe::Writes::ReadOnly);
    auto plans = ConsolidateDuplicateCues().execute(tracks, nullptr, [&](std::vector<seabass::domain::DuplicateGroup> &groups) {
        seabass::domain::measureCueShifts(groups, alignment.get(), seabass::infrastructure::audio::cueTimelineOffsetMs);
    });
    if (plans.empty()) {
        return false;
    }
    // Every group, whatever its cues say: what Clean Up would offer. The
    // section below only names the groups whose cues need attention, and
    // "how many groups, and which" is the question when two platforms
    // disagree on a count (Windows offered 8 where Linux offered 9 on the
    // same stick, shakedown round 8).
    if (listGroups) {
        Console::info("");
        Console::heading(formatName + ": duplicate groups (" + std::to_string(plans.size()) + ")");
        size_t n = 0;
        for (const auto &plan : plans) {
            const Track &first = plan.group.tracks.front();
            Console::info("group " + std::to_string(++n) + ": " + first.title + " (" + first.artist + ")");
            for (size_t i = 0; i < plan.group.tracks.size(); ++i) {
                const Track &t = plan.group.tracks[i];
                std::ostringstream line;
                line << "  id=" << t.sourceId << "  " << t.filename << "  [" << t.durationSeconds << "s]  cues="
                     << t.cues.size();
                if (i > 0 && plan.group.cueShiftsMeasured) {
                    const auto shift = seabass::domain::cueShiftBetween(plan.group, 0, i);
                    if (!shift) {
                        line << "  shift=unknown against the first";
                    } else {
                        line << "  shift=" << *shift << "ms";
                    }
                }
                Console::info(line.str());
            }
        }
    }
    bool printedHeading = false;
    // Asked about first, then written together: one backup holds what all
    // of them write, and a write that fails takes all of them back (#472).
    std::vector<const ConsolidationPlan *> accepted;
    auto ensureHeading = [&]() {
        if (!printedHeading) {
            Console::info("");
            Console::heading(formatName + ": duplicate tracks");
            printedHeading = true;
        }
    };

    for (const auto &plan : plans) {
        if (plan.kind == ConsolidationPlan::Kind::NoCues || plan.kind == ConsolidationPlan::Kind::AlreadyConsistent) {
            continue;
        }

        ensureHeading();

        if (plan.kind == ConsolidationPlan::Kind::Unaligned) {
            Console::warn("\"" + plan.group.tracks.front().filename +
                           "\" has duplicate copies whose audio could not be lined up (not touching their cues):");
            for (size_t i = 0; i < plan.group.tracks.size(); ++i) {
                const Track &t = plan.group.tracks[i];
                bool known = false;
                for (size_t j = 0; j < plan.group.tracks.size() && !known; ++j) {
                    known = j != i && seabass::domain::cueShiftBetween(plan.group, j, i).has_value();
                }
                Console::info("  id=" + t.sourceId + "  cues=" + std::to_string(t.cues.size())
                              + (known ? "" : "  (could not be lined up with any other copy)"));
            }
            switch (seabass::infrastructure::audio::audioDecoding()) {
            case seabass::infrastructure::audio::AudioDecoding::NotInThisBuild:
                Console::info("  this build cannot decode audio, so only identical files can be lined up.");
                break;
            case seabass::infrastructure::audio::AudioDecoding::DidNotLoad:
                Console::info("  the audio decoder did not load on this computer, so only identical files can be "
                              "lined up.");
                break;
            case seabass::infrastructure::audio::AudioDecoding::Available:
                break;
            }
            continue;
        }

        if (plan.kind == ConsolidationPlan::Kind::Conflict) {
            Console::warn("\"" + plan.group.tracks.front().filename +
                           "\" has duplicate copies with different cues (not touching them):");
            for (const auto &t : plan.group.tracks) {
                Console::info("  id=" + t.sourceId + "  cues=" + std::to_string(t.cues.size()));
            }
            continue;
        }

        // Kind::Unambiguous
        Console::info("\"" + plan.source->filename + "\": " + std::to_string(plan.source->cues.size()) +
                       " cue(s) on one copy (id=" + plan.source->sourceId + "), missing on " +
                       std::to_string(plan.targets.size()) + " other copy/copies.");

        if (!writer) {
            Console::info("  " + formatName + " writing isn't supported yet: cues not copied.");
            continue;
        }

        bool apply = autoMode || Console::confirm("  copy these cues onto the other copy/copies?");
        if (!apply) {
            Console::info("  skipped.");
            continue;
        }

        accepted.push_back(&plan);
    }
    if (accepted.empty()) {
        return false;
    }

    // The first write of this scan, and the first moment the stick may be
    // touched at all.
    guard.hold(acquireLocks());

    struct Copy
    {
        const ConsolidationPlan *plan;
        const Track *target;
        double shift;
        seabass::domain::MovedCues moved;
    };
    std::vector<Copy> copies;
    std::vector<std::string> files;
    size_t groupsConsolidated = 0;
    for (const ConsolidationPlan *plan : accepted) {
        // The whole group or nothing of it, as in the app.
        std::string why = unplaceable ? unplaceable(*plan->source, false) : std::string();
        for (size_t i = 0; unplaceable && why.empty() && i < plan->targets.size(); ++i) {
            why = unplaceable(plan->targets[i], true);
        }
        if (!why.empty()) {
            Console::warn("  " + why + ".");
            if (log) {
                log->record(formatName + ": left the copies of track id=" + plan->source->sourceId + " alone: " + why);
            }
            continue;
        }
        for (size_t targetIndex = 0; targetIndex < plan->targets.size(); ++targetIndex) {
            const Track &target = plan->targets[targetIndex];
            const double shift = targetIndex < plan->targetShiftMs.size() ? plan->targetShiftMs[targetIndex] : 0.0;
            seabass::domain::MovedCues moved =
                seabass::domain::movedCues(plan->source->cues, shift, target.durationSeconds);
            if (moved.cues.empty()) {
                Console::info("  copied nothing to id=" + target.sourceId + ": all " + std::to_string(moved.leftOut)
                              + " cue(s) would land outside it once moved by " + std::to_string(shift) + " ms.");
                continue;
            }
            for (std::string &file : filesToBackUpFor(target.sourceId)) {
                files.push_back(std::move(file));
            }
            copies.push_back({plan, &target, shift, std::move(moved)});
        }
        groupsConsolidated++;
    }

    size_t totalCuesCopied = 0;
    if (!copies.empty()) {
        Console::info("  backed up to " + guard.begin(files).path);
    }
    for (const Copy &copy : copies) {
        const Track &source = *copy.plan->source;
        const Track &target = *copy.target;
        writer->writeHotCues(target.sourceId, copy.moved.cues);
        std::string how;
        if (copy.shift != 0.0) {
            how += ", moved by " + std::to_string(copy.shift) + " ms to line up with it";
        }
        if (copy.moved.leftOut > 0) {
            how += ", " + std::to_string(copy.moved.leftOut) + " left out (outside the track once moved)";
        }
        Console::info("  copied " + std::to_string(copy.moved.cues.size()) + " cue(s) from \"" + source.filename
                      + "\" (id=" + source.sourceId + ") to id=" + target.sourceId + how);
        if (log) {
            log->record(formatName + ": copied " + std::to_string(copy.moved.cues.size()) + " cue(s) from track id="
                        + source.sourceId + " (\"" + source.title + "\") to track id=" + target.sourceId + how);
        }
        if (afterWrite) {
            afterWrite(target, copy.moved.cues);
        }
        totalCuesCopied += copy.moved.cues.size();
    }
    guard.done();

    if (groupsConsolidated > 0) {
        Console::info("");
        Console::heading(formatName + ": summary");
        Console::info("  consolidated " + std::to_string(groupsConsolidated) + " duplicate track(s): copied " +
                       std::to_string(totalCuesCopied) + " cue(s) total onto " + std::to_string(copies.size()) +
                       " track(s)");
    }
    return !copies.empty();
}

// Resolves the path to scan for one format: the explicit path if the user
// gave one, otherwise the unique auto-detected stick carrying that format.
// Returns an empty optional (after printing an explanatory message) when
// resolution isn't possible -- no path found, or more than one candidate.
std::optional<std::string> resolvePath(const std::optional<std::string> &explicitPath,
                                        const std::vector<DetectedStick> &detected,
                                        const std::string &formatName,
                                        std::optional<std::string> DetectedStick::*member)
{
    if (explicitPath) {
        return explicitPath;
    }

    std::vector<const DetectedStick *> candidates;
    for (const auto &stick : detected) {
        if (stick.*member) {
            candidates.push_back(&stick);
        }
    }

    if (candidates.empty()) {
        Console::error("no " + formatName + " USB stick found. Mount one, or pass a path explicitly.");
        return std::nullopt;
    }
    if (candidates.size() > 1) {
        Console::warn("multiple " + formatName + " USB sticks found. Specify one explicitly:");
        for (const auto *stick : candidates) {
            Console::info("  " + stick->label + "  (" + stick->mountPoint + ")");
        }
        return std::nullopt;
    }

    Console::verbose("auto-detected " + formatName + " stick: " + candidates[0]->label);
    return *(candidates[0]->*member);
}

struct ResolvedLibraryPaths
{
    std::optional<std::string> rekordboxPath;
    std::optional<std::string> enginePath;
    bool ok = true;
};

// A drive that did not answer in time (#637) may hold what was asked for.
bool anySilent(const std::vector<DetectedStick> &sticks)
{
    bool silent = false;
    for (const auto &stick : sticks) {
        if (stick.silent) {
            Console::warn("USB stick " + stick.label + " doesn't answer. Try again in a moment. If it still doesn't answer "
                          "and nothing is being copied to it, unplug it and plug it back in.");
            silent = true;
        }
    }
    return silent;
}

// Used by "backups": resolves which format(s) to act on and their paths,
// auto-detecting a USB stick where a PATH wasn't given. Requires a single
// unambiguous stick, since pruning targets one specific backup directory --
// unlike "scan" (see resolveScanTargets below), which happily scans every
// detected stick since reading is never destructive. wantRekordbox/
// wantEngine are updated in place when neither was requested (a bare
// invocation infers both from whatever the detected stick carries).
ResolvedLibraryPaths resolveLibraryPaths(bool &wantRekordbox, bool &wantEngine,
                                          const std::optional<std::string> &rekordboxPathArg,
                                          const std::optional<std::string> &enginePathArg)
{
    auto locator = seabass::infrastructure::media::createRemovableMediaLocator();
    bool needsDetection = (wantRekordbox && !rekordboxPathArg) || (wantEngine && !enginePathArg) ||
                          (!wantRekordbox && !wantEngine);
    std::vector<DetectedStick> detected;
    if (needsDetection) {
        detected = locator->detect();
        if (anySilent(detected)) {
            Console::error("cannot tell which USB stick is meant. Pass a path explicitly.");
            return {.ok = false};
        }
    }

    if (!wantRekordbox && !wantEngine) {
        if (detected.empty()) {
            Console::error("no rekordbox or Engine USB stick found. Mount one, or pass a path explicitly.");
            return {.ok = false};
        }
        if (detected.size() > 1) {
            Console::warn("multiple USB sticks found. Specify one explicitly with --rekordbox/--engine:");
            for (const auto &stick : detected) {
                std::string formats = (stick.rekordboxPath ? "rekordbox" : "");
                if (stick.enginePath) {
                    formats += (formats.empty() ? "" : "+") + std::string("engine");
                }
                Console::info("  " + stick.label + "  (" + stick.mountPoint + ")  [" + formats + "]");
            }
            return {.ok = false};
        }
        wantRekordbox = static_cast<bool>(detected[0].rekordboxPath);
        wantEngine = static_cast<bool>(detected[0].enginePath);
    }

    ResolvedLibraryPaths result;
    if (wantRekordbox) {
        result.rekordboxPath = resolvePath(rekordboxPathArg, detected, "rekordbox", &DetectedStick::rekordboxPath);
        result.ok = result.ok && result.rekordboxPath.has_value();
    }
    if (wantEngine) {
        result.enginePath = resolvePath(enginePathArg, detected, "engine", &DetectedStick::enginePath);
        result.ok = result.ok && result.enginePath.has_value();
    }
    return result;
}

// One thing to scan: a path plus a human label for its report heading
// (the stick's label when auto-detected, or the path itself when given
// explicitly -- only shown when there's more than one target, to avoid
// cluttering the common single-target case).
struct ScanTarget
{
    std::string label;
    std::string path;
};

struct ResolvedScanTargets
{
    std::vector<ScanTarget> rekordboxTargets;
    std::vector<ScanTarget> engineTargets;
};

// Used by "scan": resolves every target to scan for each requested format.
// Unlike resolveLibraryPaths (used by "backups"), multiple detected sticks
// are never an error here -- scanning is read-only, so there's no harm in
// just scanning all of them. An explicit PATH for a format always means
// exactly one target for that format, no detection needed.
ResolvedScanTargets resolveScanTargets(bool wantRekordbox, bool wantEngine,
                                        const std::optional<std::string> &rekordboxPathArg,
                                        const std::optional<std::string> &enginePathArg, bool &ok)
{
    ResolvedScanTargets result;
    ok = true;
    bool bareInvocation = !wantRekordbox && !wantEngine;

    std::vector<DetectedStick> detected;
    if ((!rekordboxPathArg && (bareInvocation || wantRekordbox)) ||
        (!enginePathArg && (bareInvocation || wantEngine))) {
        auto locator = seabass::infrastructure::media::createRemovableMediaLocator();
        detected = locator->detect();
        ok = !anySilent(detected);
        std::erase_if(detected, [](const DetectedStick &stick) { return stick.silent; });
    }

    if (rekordboxPathArg) {
        result.rekordboxTargets.push_back({*rekordboxPathArg, *rekordboxPathArg});
    } else if (bareInvocation || wantRekordbox) {
        for (const auto &stick : detected) {
            if (stick.rekordboxPath) {
                result.rekordboxTargets.push_back({stick.label, *stick.rekordboxPath});
            }
        }
        if (wantRekordbox && result.rekordboxTargets.empty()) {
            Console::error("no rekordbox USB stick found. Mount one, or pass a path explicitly.");
            ok = false;
        }
    }

    if (enginePathArg) {
        result.engineTargets.push_back({*enginePathArg, *enginePathArg});
    } else if (bareInvocation || wantEngine) {
        for (const auto &stick : detected) {
            if (stick.enginePath) {
                result.engineTargets.push_back({stick.label, *stick.enginePath});
            }
        }
        if (wantEngine && result.engineTargets.empty()) {
            Console::error("no engine USB stick found. Mount one, or pass a path explicitly.");
            ok = false;
        }
    }

    if (bareInvocation && result.rekordboxTargets.empty() && result.engineTargets.empty()) {
        Console::error("no rekordbox or Engine USB stick found. Mount one, or pass a path explicitly.");
        ok = false;
    }

    return result;
}

// "digest": what each catalog SAYS, as a sha256 over its content rather
// than its bytes.
//
// For the shakedown rig, which compares catalogs between checks and
// cannot otherwise tell a SQLite checkpoint from a real change: a
// checkpoint rewrites the database file, so the bytes differ and the
// library does not. exportLibrary.db is SQLCipher-encrypted, so nothing
// outside Seabass can read it to find out. See application/catalog_digest.
//
// One line per catalog, "<name>\t<sha256>", and nothing else on stdout,
// so a script can read it without parsing prose. --verbose adds the
// lines the digest was taken over, which is what turns "these differ"
// into "this track differs".
int runDigestCommand(bool wantRekordbox, bool wantEngine, const std::optional<std::string> &rekordboxPathArg,
                     const std::optional<std::string> &enginePathArg)
{
    bool ok = true;
    auto targets = resolveScanTargets(wantRekordbox, wantEngine, rekordboxPathArg, enginePathArg, ok);
    if (!ok) {
        return 1;
    }

    // Counted, because a run that resolved nothing and printed nothing
    // would exit 0 and read to a script exactly like a stick whose
    // catalogs all matched.
    int printed = 0;
    auto emitDigest = [&printed](const std::string &name, const std::vector<seabass::domain::Track> &tracks) {
        Console::info(name + "\t" + seabass::application::catalogDigest(tracks));
        for (const std::string &line : seabass::application::catalogDigestLines(tracks)) {
            Console::verbose("  " + line);
        }
        ++printed;
    };

    // What the GUI's Full stage and ScanLibrary do after a read: sizes and
    // missing covers, so the two agree on a catalog.
    const auto completed = [](std::vector<seabass::domain::Track> tracks) {
        seabass::application::completeTracks(tracks);
        return tracks;
    };

    try {
        for (const auto &target : targets.rekordboxTargets) {
            emitDigest("rekordbox:" + target.path,
                 completed(seabass::infrastructure::rekordbox::KaitaiRekordboxReader(target.path).readAll()));
            // The other half of the same library, when this stick has
            // one. Named separately because it is a different file and
            // the whole point is to say WHICH catalog moved.
            if (seabass::infrastructure::onelibrary::OneLibraryCueWriter::existsFor(target.path)) {
                emitDigest("onelibrary:" + target.path,
                     completed(seabass::infrastructure::onelibrary::OneLibraryReader(target.path).readAll()));
            }
        }
        for (const auto &target : targets.engineTargets) {
            emitDigest("engine:" + target.path,
                 completed(seabass::infrastructure::engine::LibdjinteropEngineReader(target.path).readAll()));
        }
    } catch (const std::exception &e) {
        Console::error(std::string("could not read a catalog: ") + e.what());
        return 1;
    }

    if (printed == 0) {
        Console::error("no catalog was read, so nothing was digested");
        return 1;
    }
    return 0;
}


std::string humanSize(std::uint64_t bytes)
{
    static const char *units[] = {"B", "KB", "MB", "GB"};
    double value = static_cast<double>(bytes);
    size_t unit = 0;
    while (value >= 1024.0 && unit + 1 < std::size(units)) {
        value /= 1024.0;
        unit++;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f %s", value, units[unit]);
    return buf;
}

// Backups live under <stick root>/Seabass/backups, shared across formats
// (the rekordbox and Engine folders on one stick share the same parent).
std::string backupDirFor(const ResolvedLibraryPaths &resolved)
{
    const fs::path anyPath = seabass::pathFromUtf8(resolved.enginePath ? *resolved.enginePath : *resolved.rekordboxPath);
    return seabass::pathToUtf8(seabass::infrastructure::paths::stickBackupsDir(anyPath.parent_path()));
}

// The library folder a run was given must still be the one it read when its locks, backup records and log are
// made (#308): a stick pulled while the run waited for the confirmation leaves a mount point (an fstab line, a
// stale folder) that is empty, or another stick's folder; the Seabass folder would be made on the computer's
// own disk. `atRead` is what the folder was when the run took its hold of it, before the question.
static seabass::infrastructure::paths::FolderIdentity libraryAtRead(const std::string &catalogPath)
{
    return seabass::infrastructure::paths::folderIdentityOf(seabass::pathFromUtf8(catalogPath));
}

// `in`: where nothing was changed (WrittenPlace::in()), when the command is done with another library.
static void requireLibraryFolderThere(const std::string &catalogPath,
                                      const seabass::infrastructure::paths::FolderIdentity &atRead,
                                      const std::string &in = {})
{
    // An empty folder is what a mount point that stays leaves when the stick is pulled: a library folder
    // always holds its catalog.
    std::error_code ec;
    const std::filesystem::path folder = seabass::pathFromUtf8(catalogPath);
    // (A catalog path that is a file only has to exist.)
    const bool there = std::filesystem::is_directory(folder, ec) ? !std::filesystem::is_empty(folder, ec)
                                                                 : std::filesystem::exists(folder, ec);
    const bool same = !atRead.known || seabass::infrastructure::paths::folderIdentityOf(folder) == atRead;
    if (!there || !same) {
        throw std::runtime_error(catalogPath + " is no longer there, or is not the folder that was read (was the stick pulled?): nothing was changed" + in + ". Put it back, and run the command again.");
    }
}

// The folder of an overview file, below the stick root the run holds (#308): made level by level, never the
// root, and not at all when the root is gone or is another folder (a pull mid-run would otherwise rebuild
// "Engine Library/..." on the computer's own disk).
static void makeOverviewFolder(const std::string &file, const std::filesystem::path &root,
                               const seabass::infrastructure::paths::FolderIdentity &rootHeld)
{
    std::error_code ec;
    if (!seabass::infrastructure::paths::makeFolderOnStick(seabass::pathFromUtf8(file).parent_path(), root, ec, &rootHeld)) {
        throw std::runtime_error("could not make the folder of the overview file " + file + ": "
                                 + (ec ? ec.message() : std::string("the stick is no longer there")));
    }
}

// A command that writes failed with `e`: said, with what came of the put back (UndoableWrite), and its exit code.
static int failedWrite(const std::exception &e, const std::string &putBackSaid)
{
    Console::error(e.what());
    if (!putBackSaid.empty()) {
        Console::warn(putBackSaid);
    }
    return 1;
}

// After done(): what it said of a stick that did not take everything (#542) ends the command as a failure.
static void requireStickTookAll(std::string &said)
{
    if (!said.empty()) {
        throw std::runtime_error(std::exchange(said, {}));
    }
}

// The GUI's per-library edit lock (docs/edit-mode-and-cancel.md): a
// Seabass window on this machine has unsaved changes for, or is writing
// to, the library at `catalogPath`. Writing underneath it would race
// that save. Returns true when the write must be skipped; --force only
// warns. Read-only commands never call this.
bool refuseIfLockedByGui(const std::string &catalogPath, bool force)
{
    namespace local = seabass::infrastructure::local;
    fs::path stickRoot = seabass::pathFromUtf8(catalogPath).parent_path();
    auto info = seabass::infrastructure::system::readStickHardwareInfo(seabass::pathToUtf8(stickRoot),
                                                                       seabass::pathToUtf8(stickRoot.filename()));
    if (info.stickIdentifier.empty()) {
        return false;
    }
    local::FileLibraryEditLockStore store(local::FileLibraryEditLockStore::defaultDirectory());
    auto probe = store.probe(info.stickIdentifier, "seabass-cli");
    if (probe.status != seabass::application::EditLockStatus::HeldByOther) {
        return false;
    }
    std::string holder = "another Seabass instance";
    if (probe.holder) {
        holder = "Seabass on " + probe.holder->hostname + " (process " + std::to_string(probe.holder->pid) + ")";
    }
    if (force) {
        Console::warn("the library under " + seabass::pathToUtf8(stickRoot) + " is being edited by " + holder +
                      "; writing anyway because of --force");
        return false;
    }
    Console::error("the library under " + seabass::pathToUtf8(stickRoot) + " is being edited by " + holder +
                   ". Save or discard those changes there first, or pass --force to write anyway.");
    return true;
}

// A time in seconds since 1970 as "2026-11-26 14:03:00 UTC"; a number
// that is no such time (a damaged or hostile file) as the number itself.
std::string utcText(std::int64_t unixSeconds)
{
    return seabass::infrastructure::utcTimestampOfUnixSeconds(unixSeconds, "%Y-%m-%d %H:%M:%S UTC")
        .value_or(std::to_string(unixSeconds));
}

// analysis-ledger: the stick's record of Seabass's own analyses
// (local/analysis_ledger_file.hpp), printed as it is. Read-only, unless
// `reset`: then a ledger that cannot be used (one that cannot be read
// stays so, and every save warns about it) is moved aside in its folder,
// never deleted, and the next save that writes an analysis starts a new
// one. A ledger that can be read is never moved: there is nothing to
// reset. Like backups --clean, --reset is refused while a Seabass window
// on this machine edits the stick, unless --force.
int runAnalysisLedgerReset(const std::string &stickRoot, const std::string &catalogPath, const std::string &lockDir,
                           bool force)
{
    namespace local = seabass::infrastructure::local;
    namespace paths = seabass::infrastructure::paths;
    const std::string file = seabass::pathToUtf8(paths::stickAnalysisLedger(seabass::pathFromUtf8(stickRoot)));
    Console::heading("Analysis ledger (" + file + ")");
    if (refuseIfLockedByGui(catalogPath, force)) {
        return 1;
    }
    try {
        auto locks = seabass::infrastructure::backup::acquireStickLocks({lockDir});
        std::string error;
        local::AnalysisLedgerFault fault = local::AnalysisLedgerFault::None;
        (void)local::readAnalysisLedger(seabass::pathFromUtf8(stickRoot), &error, &fault);
        std::error_code ec;
        if (fault == local::AnalysisLedgerFault::None) {
            Console::error(fs::exists(fs::symlink_status(seabass::pathFromUtf8(file), ec))
                               ? "--reset moves aside a record that cannot be used, and this one can be read: "
                                 "nothing was moved."
                               : "--reset found no record on this stick: nothing was moved.");
            return 1;
        }
        Console::info("It cannot be used: " + error);
        const auto aside = local::moveAnalysisLedgerAside(seabass::pathFromUtf8(stickRoot),
                                                          std::chrono::system_clock::now(), &error);
        if (!aside) {
            Console::error("it could not be moved aside: " + error);
            return 1;
        }
        Console::info("Moved it aside to " + seabass::pathToUtf8(*aside) + ". Nothing was deleted.");
        Console::info("The next save that writes an analysis of Seabass's own starts a new record, marked as "
                      "incomplete: the tracks the old one listed are not in it, and Seabass does not take a track "
                      "missing from it for one it never analysed.");
        return 0;
    } catch (const std::exception &e) {
        Console::error(e.what());
        return 1;
    }
}

// kept-analysis: the original analyses kept on the stick
// (local/kept_rekordbox_analysis_file.hpp, kept_engine_analysis_file.hpp),
// counted with their size and how many are of tracks gone from the stick.
// Read-only.
int runKeptAnalysisCommand(bool wantRekordbox, bool wantEngine, const std::optional<std::string> &rekordboxPathArg,
                           const std::optional<std::string> &enginePathArg)
{
    namespace local = seabass::infrastructure::local;
    namespace paths = seabass::infrastructure::paths;
    auto resolved = resolveLibraryPaths(wantRekordbox, wantEngine, rekordboxPathArg, enginePathArg);
    if (!resolved.ok || (!resolved.rekordboxPath && !resolved.enginePath)) {
        Console::error("kept-analysis needs a stick with a rekordbox export or an Engine library");
        return 1;
    }
    const std::string stickRoot = paths::normalStickRootForCatalogPath(
        resolved.rekordboxPath ? *resolved.rekordboxPath : *resolved.enginePath);
    const fs::path root = seabass::pathFromUtf8(stickRoot);
    const fs::path engineLibrary =
        resolved.enginePath ? seabass::pathFromUtf8(*resolved.enginePath) : root / "Engine Library";
    Console::heading("Original analyses kept on " + stickRoot);
    const auto report = [](const std::string &what, const std::vector<local::KeptAnalysisFileInfo> &kept,
                           const std::function<bool(const local::KeptAnalysisFileInfo &)> &gone,
                           const std::string &error) {
        std::uintmax_t bytes = 0;
        std::uintmax_t goneBytes = 0;
        std::size_t goneCount = 0;
        for (const auto &info : kept) {
            bytes += info.bytes;
            if (gone(info)) {
                ++goneCount;
                goneBytes += info.bytes;
            }
        }
        Console::info("  " + what + ": " + std::to_string(kept.size()) + " track(s), " + humanSize(bytes)
                      + (goneCount > 0 ? "; of them " + std::to_string(goneCount) + " no longer on the stick ("
                                             + humanSize(goneBytes) + ")"
                                       : std::string()));
        if (!error.empty()) {
            Console::error(error);
        }
        return error.empty();
    };
    std::string error;
    const auto rekordbox = local::listKeptRekordboxAnalyses(root, &error);
    bool ok = report("rekordbox's analysis", rekordbox, [&](const local::KeptAnalysisFileInfo &info) {
        std::error_code ec;
        return !info.readable || info.trackFile.size() < 2
               || !fs::is_regular_file(root / seabass::pathFromUtf8(info.trackFile.substr(1)), ec);
    }, error);
    const auto engine = local::listKeptEngineAnalyses(root, &error);
    ok = report("the player's analysis", engine, [&](const local::KeptAnalysisFileInfo &info) {
        std::error_code ec;
        return !info.readable
               || !fs::is_regular_file((engineLibrary / seabass::pathFromUtf8(info.trackFile)).lexically_normal(), ec);
    }, error) && ok;
    return ok ? 0 : 1;
}

int runAnalysisLedgerCommand(bool wantRekordbox, bool wantEngine, const std::optional<std::string> &rekordboxPathArg,
                             const std::optional<std::string> &enginePathArg, bool reset, bool force)
{
    namespace local = seabass::infrastructure::local;
    namespace paths = seabass::infrastructure::paths;
    auto resolved = resolveLibraryPaths(wantRekordbox, wantEngine, rekordboxPathArg, enginePathArg);
    if (!resolved.ok || (!resolved.rekordboxPath && !resolved.enginePath)) {
        Console::error("analysis-ledger needs a stick with a rekordbox export or an Engine library");
        return 1;
    }
    const std::string stickRoot = paths::normalStickRootForCatalogPath(
        resolved.rekordboxPath ? *resolved.rekordboxPath : *resolved.enginePath);
    if (resolved.rekordboxPath && resolved.enginePath
        && paths::normalStickRootForCatalogPath(*resolved.enginePath) != stickRoot) {
        Console::error("analysis-ledger reads one stick; the rekordbox export and the Engine library given are on two: "
                       + stickRoot + " and " + paths::normalStickRootForCatalogPath(*resolved.enginePath));
        return 1;
    }
    if (reset) {
        return runAnalysisLedgerReset(stickRoot, resolved.enginePath ? *resolved.enginePath : *resolved.rekordboxPath,
                                      backupDirFor(resolved), force);
    }
    const std::string file = seabass::pathToUtf8(paths::stickAnalysisLedger(seabass::pathFromUtf8(stickRoot)));
    std::string error;
    local::AnalysisLedgerFault fault = local::AnalysisLedgerFault::None;
    std::string incompleteSince;
    const local::AnalysisLedger ledger =
        local::readAnalysisLedger(seabass::pathFromUtf8(stickRoot), &error, &fault, &incompleteSince);
    Console::heading("Analysis ledger (" + file + ")");
    if (error.empty() && !incompleteSince.empty()) {
        Console::info("It is incomplete since " + incompleteSince + ": an earlier record was moved aside, so a track it "
                      "does not list may still hold Seabass's analysis.");
    }
    if (!error.empty()) {
        Console::error("the record of the tracks Seabass analysed cannot be used: " + error);
        if (fault == local::AnalysisLedgerFault::Unreadable) {
            Console::info("It cannot be read, so no save replaces it, and every save that writes an analysis warns "
                          "about it. Check the stick for errors on a computer; if it stays unreadable, run this "
                          "command again with --reset to move it aside (nothing is deleted).");
        } else {
            Console::info("Nothing in it is believed. The next save that writes an analysis replaces it; --reset "
                          "moves it aside first, to keep it.");
        }
        return 1;
    }
    if (ledger.empty()) {
        std::error_code ec;
        Console::info(fs::exists(seabass::pathFromUtf8(file), ec)
                          ? "It lists no track."
                          : "There is none: Seabass has written no analysis of its own to this stick.");
        return 0;
    }

    const musicanalyze::Revisions revisions = musicanalyze::revisions();
    local::CurrentAnalyser now;
    now.inputRevision = seabass::infrastructure::audio::AnalysisInputRevision;
    now.gridRevision = revisions.grid;
    now.keyRevision = revisions.key;
    now.waveformRevision = revisions.waveform;
    std::size_t older = 0;
    for (const auto &[key, entry] : ledger) {
        const bool behind = local::behindRevisions(entry, now);
        older += behind ? 1 : 0;
        Console::info("");
        Console::info("  " + key);
        Console::info("    file:      " + std::to_string(entry.fileSize) + " bytes, modified "
                      + utcText(entry.fileMtimeUnix));
        Console::info("    analysed:  " + utcText(entry.analysedAtUnix) + " by musicanalyze "
                      + (entry.libraryVersion.empty() ? std::string("(version not recorded)") : entry.libraryVersion));
        Console::info("    revisions: input " + std::to_string(entry.inputRevision) + ", grid "
                      + std::to_string(entry.gridRevision) + ", key " + std::to_string(entry.keyRevision)
                      + ", waveform " + std::to_string(entry.waveformRevision)
                      + (behind ? "  (older than this Seabass's)" : ""));
        Console::info("    tempo:     " + entry.tempoMin + " to " + entry.tempoMax + " BPM");
        Console::info("    settings:  "
                      + (entry.analyserSettings == "?"    ? std::string("the defaults, or not recorded")
                         : entry.analyserSettings == "-"  ? std::string("the defaults")
                         : entry.analyserSettings == "w"  ? std::string("prefer a whole BPM")
                         : entry.analyserSettings == "s"  ? std::string("only static grids")
                                                          : std::string("prefer a whole BPM, only static grids")));
        Console::info("    rekordbox: " + (entry.rekordboxGrid.empty() ? std::string("no grid recorded") : entry.rekordboxGrid));
        Console::info("    Engine:    " + (entry.engineGrid.empty() ? std::string("no grid recorded") : entry.engineGrid));
        Console::info("    key:       " + (entry.key.empty() ? std::string("none heard")
                                           : entry.key + (entry.keyWritten ? ", written into the rows that named none"
                                                                           : ", not written (the rows named a key)")));
        Console::info("    grid confidence: "
                      + (entry.gridConfidence.empty()
                             ? std::string("not recorded")
                             : entry.gridConfidence
                                   + (entry.gridFollowsTempo == "1" ? ", follows a moving tempo" : ", one tempo")));
        Console::info("    key margin:      " + (entry.keyMargin.empty() ? std::string("not recorded") : entry.keyMargin));
        Console::info("    damaged audio:   "
                      + (entry.damagedAudio == "?"   ? std::string("not known")
                         : entry.damagedAudio == "-" ? std::string("none")
                                                     : entry.damagedAudio + " (d: damaged at, u: unreadable from, ms)"));
    }
    Console::info("");
    Console::info(std::to_string(ledger.size()) + " track(s) analysed by Seabass; " + std::to_string(older)
                  + " of them by an older analyser than this Seabass has (input " + std::to_string(now.inputRevision)
                  + ", grid " + std::to_string(now.gridRevision) + ", key " + std::to_string(now.keyRevision)
                  + ", waveform " + std::to_string(now.waveformRevision) + ").");
    return 0;
}

int runBackupsCommand(bool wantRekordbox, bool wantEngine, const std::optional<std::string> &rekordboxPath,
                       const std::optional<std::string> &enginePath, bool clean, size_t keepCount, bool force)
{
    auto resolved = resolveLibraryPaths(wantRekordbox, wantEngine, rekordboxPath, enginePath);
    if (!resolved.rekordboxPath && !resolved.enginePath) {
        return 1;
    }

    seabass::infrastructure::backup::FilesystemBackupStore store(backupDirFor(resolved));

    if (clean) {
        if (refuseIfLockedByGui(resolved.enginePath ? *resolved.enginePath : *resolved.rekordboxPath, force)) {
            return 1;
        }
        // The same on-stick write lock the GUI's writes hold. It throws
        // when another Seabass is mid-write, and this command sat
        // outside every try in this file, so the answer to "can I tidy
        // up while a save is running" was an abort and a C++ exception
        // name rather than a sentence.
        seabass::application::PruneResult pruned;
        try {
            auto locks = seabass::infrastructure::backup::acquireStickLocks({backupDirFor(resolved)});
            pruned = store.prune(keepCount);
        } catch (const std::exception &e) {
            Console::error(e.what());
            return 1;
        }
        if (pruned.noteUnreadable) {
            Console::error(std::string("no backup was removed: Seabass's note of a save that did not finish ")
                           + (pruned.noteReadFailed ? "could not be read" : "is damaged")
                           + ", so Seabass cannot tell which backups Undo Last Save needs. "
                           + (pruned.noteReadFailed
                                  ? "Take the stick out and plug it in again, then run this again."
                                  : "Saving a change to this stick in Seabass replaces the note, and then you can run "
                                    "this again. After that, Undo Last Save cannot undo the save that did not finish "
                                    "any more."));
            return 1;
        }
        Console::info("freed " + humanSize(pruned.bytesFreed) + " from " + std::to_string(pruned.removed) +
                       " backup(s) (kept up to " + std::to_string(keepCount) +
                       " most recent automatic backup(s), and every backup you made yourself)");
        if (pruned.keptForUndo > 0) {
            Console::info("also kept " + std::to_string(pruned.keptForUndo) +
                           " older backup(s): the last save to this stick did not finish, and Undo Last Save needs "
                           "them. Press Undo Last Save in Seabass, then run this again.");
        }
        if (pruned.failed > 0) {
            // Said out loud rather than folded into the byte count: the
            // space the user asked for is still gone, and a backup that
            // would not delete is worth looking at.
            Console::error(std::to_string(pruned.failed) +
                            " backup(s) could not be deleted and are still on the stick");
            return 1;
        }
        return resolved.ok ? 0 : 1;
    }

    auto records = store.list();
    if (records.empty()) {
        Console::info("no backups found under " + backupDirFor(resolved));
        return resolved.ok ? 0 : 1;
    }

    Console::heading("Backups (" + backupDirFor(resolved) + ")");
    std::uint64_t total = 0;
    for (const auto &record : records) {
        Console::info("  " + record.id + "  " + humanSize(record.sizeBytes));
        total += record.sizeBytes;
    }
    Console::info("  total: " + humanSize(total) + " across " + std::to_string(records.size()) + " backup(s)");
    Console::info("run with --clean [--keep N] to prune old backups (default keep " +
                   std::to_string(DefaultKeepBackups) + ")");
    return resolved.ok ? 0 : 1;
}

std::chrono::system_clock::time_point fileMtime(const std::string &path)
{
    // As the app reads it (#218): under MinGW finer than whole seconds,
    // so the CLI's newer-wins decides as the GUI's does.
    return seabass::infrastructure::toSystemClock(
        seabass::infrastructure::lastWriteTime(seabass::pathFromUtf8(path)));
}

std::string describeCues(const std::vector<seabass::domain::CuePoint> &cues)
{
    int hot = 0;
    int memory = 0;
    for (const auto &cue : cues) {
        (cue.kind == seabass::domain::CuePoint::Kind::Hot ? hot : memory)++;
    }
    std::string result = std::to_string(hot) + " hot";
    if (memory > 0) {
        result += ", " + std::to_string(memory) + " memory";
    }
    return result;
}

// "sync-after-export": what Sync after Rekordbox Export would propose for
// one stick, printed and never applied
// (docs/sync-after-rekordbox-export-plan.md, "Hardware checks owed" 6).
// The same input the app builds
// (application::buildEngineUpdateInput over infrastructure::local::
// readEngineUpdateStickFacts) and the same planner, so after a hardware
// round an empty proposal here is an empty page there.
//
// Read-only, more strictly than a scan: no duration fill and no sample-rate
// cache save, since both write their caches onto the stick. Engine's cues
// are read at each file's own rate (the stick's metadata cache, or a probe
// of the file), as the app's Cues stage does; what was probed is not kept.
//
// Exit codes, as diff(1) has them, for a script that asks "is the stick in
// line": 0 nothing to do, 1 something to write or decide, 2 an error. The
// other commands exit 1 on an error; this one cannot, since 1 is an answer.
constexpr int SyncAfterExportNothingToDo = 0;
constexpr int SyncAfterExportSomethingToDo = 1;
constexpr int SyncAfterExportError = 2;

std::string checkbox(const seabass::domain::EngineUpdateItemHeader &header)
{
    return header.checkedByDefault ? "[x] " : "[ ] ";
}

std::string trackLine(const Track &track, const std::string &stickRoot)
{
    std::string path = seabass::application::stickRelativePathOf(track.filePath, stickRoot);
    if (path.empty()) {
        path = track.filePath.empty() ? "(no file)" : track.filePath;
    }
    return path + "  " + track.title + " (" + track.artist + ")";
}

// Where a track sits in one of its playlists, 1 for the first, as the
// reader numbers it; empty when it is not there or the reader could not say.
std::string positionIn(const Track &track, const std::string &playlistPath)
{
    for (const auto &membership : track.playlists) {
        if (membership.name == playlistPath && membership.position >= 0) {  // path-ok: only printed
            return " #" + std::to_string(membership.position);
        }
    }
    return {};
}

std::string describeEngineUpdateEdit(const seabass::domain::EngineUpdateEdit &edit, const std::string &stickRoot)
{
    using namespace seabass::domain;
    struct Describe
    {
        const std::string &root;
        std::string operator()(const TrackToAdd &e) const
        {
            return "add " + e.stickRelativePath + "  " + e.rekordbox.title + " (" + e.rekordbox.artist + ")";
        }
        std::string operator()(const TrackToRemove &e) const
        {
            return "remove " + trackLine(e.engine, root) + ", in " + std::to_string(e.playlistCount)
                + " playlist(s)";
        }
        std::string operator()(const PlaylistCreate &e) const
        {
            return std::string("create ") + (e.folder ? "folder" : "playlist") + " \"" + e.path + "\"";
        }
        std::string operator()(const PlaylistRename &e) const
        {
            return "rename \"" + e.fromPath + "\" to \"" + e.toPath + "\"";
        }
        std::string operator()(const PlaylistDelete &e) const
        {
            return std::string("delete ") + (e.folder ? "folder" : "playlist") + " \"" + e.path + "\" ("
                + std::to_string(e.engineMembers) + " member(s))";
        }
        std::string operator()(const MembershipEdit &e) const
        {
            if (e.kind == MembershipEdit::Kind::Remove) {
                return "take out of \"" + e.playlistPath + "\"" + positionIn(e.track, e.playlistPath) + ": "
                    + trackLine(e.track, root);
            }
            return "put into \"" + e.playlistPath + "\"" + positionIn(e.track, e.playlistPath) + ": "
                + trackLine(e.track, root) + (e.afterPathKey.empty() ? ", first" : ", after " + e.afterPathKey);
        }
        std::string operator()(const MetadataEdit &e) const
        {
            const Track &named = e.direction == MetadataEdit::Direction::ToEngine ? e.rekordbox : e.engine;
            const std::string target =
                e.direction == MetadataEdit::Direction::ToEngine ? catalogDisplayName("engine") : "rekordbox";
            if (e.field == MetadataEdit::Field::Rating) {
                return "rating on " + target + " of " + trackLine(named, root) + ": "
                    + (e.rating ? std::to_string(*e.rating) : std::string("none"));
            }
            if (e.field == MetadataEdit::Field::Genre) {
                return "genre on " + target + " of " + trackLine(named, root) + ": "
                    + (e.genre.empty() ? std::string("none") : "\"" + e.genre + "\"");
            }
            return "comment on " + target + " of " + trackLine(named, root) + ": "
                + (e.comment.empty() ? std::string("none") : "\"" + e.comment + "\"");
        }
        std::string operator()(const CueEdit &e) const
        {
            const bool toEngine = e.plan.direction == SyncPlan::Direction::ToB;
            return std::string("cues onto ") + (toEngine ? catalogDisplayName("engine") : "rekordbox") + " for "
                + trackLine(e.plan.match.trackA, root) + ": " + describeCues(seabass::domain::copiedCuesOf(e.plan));
        }
        std::string operator()(const seabass::domain::CueGridMoveEdit &e) const
        {
            return catalogDisplayName("engine") + std::string("'s cues onto rekordbox's beat grid for ")
                + trackLine(e.rekordbox, root) + ": " + std::to_string(e.cuesMoving) + " moving, the largest by "
                + std::to_string(std::lround(e.largestMoveMs)) + " ms";
        }
        std::string operator()(const AnalysisEdit &e) const
        {
            return std::string("rekordbox's ") + (e.part == AnalysisEdit::Part::Grid ? "beat grid" : "waveform")
                + " onto " + catalogDisplayName("engine") + " for " + trackLine(e.rekordbox, root);
        }
        std::string operator()(const TagEdit &e) const { return "\"" + tagShown(e.tag) + "\": " + tagEditSummary(e); }
    };
    return std::visit(Describe{stickRoot}, edit);
}

template <typename Row>
void printEngineUpdateRows(const std::vector<Row> &rows, const std::string &stickRoot)
{
    for (const auto &row : rows) {
        Console::info("  " + checkbox(row.header) + describeEngineUpdateEdit(row, stickRoot));
        Console::info("      why: " + row.header.reasonText);
    }
}

int runSyncAfterExportCommand(const std::optional<std::string> &rekordboxPathArg,
                              const std::optional<std::string> &enginePathArg)
{
    using namespace seabass::domain;
    // Both catalogs, always: a bare invocation means both, and one flag
    // alone still needs the other catalog of the same stick.
    bool wantRekordbox = true;
    bool wantEngine = true;
    auto resolved = resolveLibraryPaths(wantRekordbox, wantEngine, rekordboxPathArg, enginePathArg);
    if (!resolved.ok || !resolved.rekordboxPath || !resolved.enginePath) {
        Console::error("sync-after-export needs a stick with both a rekordbox export and an Engine library");
        return SyncAfterExportError;
    }
    // Absolute and without a trailing separator, so the stick root is
    // the catalogs' parent and every Track::filePath lies under it.
    const auto catalogDir = [](const std::string &given) {
        fs::path path = fs::absolute(seabass::pathFromUtf8(given)).lexically_normal();
        if (path.filename().empty() && path.has_parent_path()) {
            path = path.parent_path();
        }
        return seabass::pathToUtf8(path);
    };
    const std::string pioneerRoot = catalogDir(*resolved.rekordboxPath);
    const std::string engineRoot = catalogDir(*resolved.enginePath);
    const fs::path pdb = seabass::pathFromUtf8(pioneerRoot) / "rekordbox" / "export.pdb";
    const fs::path mdb = seabass::pathFromUtf8(engineRoot) / "Database2" / "m.db";
    std::error_code ec;
    if (!fs::is_regular_file(pdb, ec) || !fs::is_regular_file(mdb, ec)) {
        Console::error("sync-after-export needs both catalogs on the stick, found: "
                       + std::string(fs::is_regular_file(pdb, ec) ? "rekordbox" : "no rekordbox") + ", "
                       + std::string(fs::is_regular_file(mdb, ec) ? "engine" : "no engine"));
        return SyncAfterExportError;
    }

    seabass::application::EngineUpdateStickFacts facts;
    std::vector<Track> rekordboxTracks;
    std::vector<Track> engineTracks;
    try {
        facts = seabass::infrastructure::local::readEngineUpdateStickFacts(pioneerRoot, engineRoot);

        seabass::cli::TerminalProgressReporter progress;
        seabass::infrastructure::rekordbox::KaitaiRekordboxReader rekordboxReader(pioneerRoot);
        rekordboxReader.setProgressReporter(progress);
        rekordboxTracks = rekordboxReader.readAll();

#ifdef SEABASS_HAVE_TAGLIB
        seabass::infrastructure::audio::TagLibMetadataProbe probe;
#else
        seabass::application::NullTrackMetadataProbe probe;
#endif
        // Never saved: this command writes nothing onto the stick.
        seabass::infrastructure::local::CachedSampleRates rates(facts.stickRoot, probe);
        seabass::infrastructure::engine::LibdjinteropEngineReader engineReader(engineRoot);
        engineReader.setProgressReporter(progress);
        engineReader.setSampleRateSource([&rates](const std::string &file) { return rates.rateOf(file); });
        engineReader.setLeadInSource([&rates](const std::string &file) { return rates.leadInOf(file); });
        engineTracks = engineReader.readTracks();
        if (!engineReader.playlistsUnread().empty()) {
            throw std::runtime_error(enginePlaylistsUnreadText(
                engineReader.playlistsUnread(),
                "nothing was compared: every song would look as if it had been taken out in Engine"));
        }
        Console::verbose("sample rates probed: " + std::to_string(rates.probes()));

        // The sizes: a row whose file is on the stick is that file, and
        // only a row without one is matched by name (MatchScope::OneStick).
        seabass::application::completeTracks(rekordboxTracks);
        seabass::application::completeTracks(engineTracks);
    } catch (const std::exception &e) {
        Console::error(e.what());
        return SyncAfterExportError;
    }

    const std::string stickRoot = facts.stickRoot;
    const std::size_t rekordboxPlaylists = facts.rekordboxPlaylists.size();
    const std::size_t enginePlaylists = facts.enginePlaylists.size();
    const std::size_t rekordboxCount = rekordboxTracks.size();
    const std::size_t engineCount = engineTracks.size();
    const auto streaming = static_cast<std::size_t>(std::count_if(
        engineTracks.begin(), engineTracks.end(), [](const Track &t) { return !t.streamingSource.empty(); }));
    const EngineUpdateProposal proposal = EngineUpdatePlanner::plan(
        seabass::application::buildEngineUpdateInput(std::move(rekordboxTracks), std::move(engineTracks),
                                                      std::move(facts)));

    const std::string engineName = catalogDisplayName("engine");
    Console::info("");
    Console::heading("sync after rekordbox export");
    Console::info("  rekordbox tracks:  " + std::to_string(rekordboxCount));
    Console::info("  engine tracks:     " + std::to_string(engineCount)
                  + (streaming > 0 ? " (" + std::to_string(streaming) + " streaming, left out)" : ""));
    Console::info("  rekordbox playlists and folders: " + std::to_string(rekordboxPlaylists));
    Console::info("  engine playlists and folders:    " + std::to_string(enginePlaylists));
    Console::info("  rekordbox export now: " + std::to_string(proposal.currentSequence));
    Console::info("");
    Console::info(seabass::application::engineUpdateIntroText(proposal));

    std::size_t rows = 0;
    std::size_t checked = 0;
    const auto section = [&](const std::string &title, std::size_t count) {
        if (count == 0) {
            return false;
        }
        Console::info("");
        Console::heading(title + " (" + std::to_string(count) + ")");
        return true;
    };
    const auto tally = [&](const auto &list) {
        for (const auto &row : list) {
            ++rows;
            checked += row.header.checkedByDefault ? 1 : 0;
        }
    };

    // The page's order (the plan's "The page"), not the staging order.
    const std::size_t playlistRows =
        proposal.playlistsToCreate.size() + proposal.playlistsToRename.size() + proposal.playlistsToDelete.size();
    if (section("Playlists to create, rename, delete", playlistRows)) {
        printEngineUpdateRows(proposal.playlistsToCreate, stickRoot);
        printEngineUpdateRows(proposal.playlistsToRename, stickRoot);
        printEngineUpdateRows(proposal.playlistsToDelete, stickRoot);
    }
    if (section("My Tags", proposal.tags.size())) {
        printEngineUpdateRows(proposal.tags, stickRoot);
    }
    if (section("Tracks to add to " + engineName, proposal.tracksToAdd.size())) {
        printEngineUpdateRows(proposal.tracksToAdd, stickRoot);
    }
    if (section("Tracks to remove from " + engineName, proposal.tracksToRemove.size())) {
        printEngineUpdateRows(proposal.tracksToRemove, stickRoot);
    }
    if (section("Playlist membership", proposal.membership.size())) {
        printEngineUpdateRows(proposal.membership, stickRoot);
    }
    if (section("Ratings and comments to " + engineName, proposal.metadataToEngine.size())) {
        printEngineUpdateRows(proposal.metadataToEngine, stickRoot);
    }
    if (section("Cues to " + engineName, proposal.cuesToEngine.size())) {
        printEngineUpdateRows(proposal.cuesToEngine, stickRoot);
    }
    if (section("Cues and ratings back onto rekordbox",
                proposal.restoresToRekordbox.size() + proposal.cuesToRekordbox.size())) {
        printEngineUpdateRows(proposal.restoresToRekordbox, stickRoot);
        printEngineUpdateRows(proposal.cuesToRekordbox, stickRoot);
    }
    tally(proposal.playlistsToCreate);
    tally(proposal.playlistsToRename);
    tally(proposal.playlistsToDelete);
    tally(proposal.tags);
    tally(proposal.tracksToAdd);
    tally(proposal.tracksToRemove);
    tally(proposal.membership);
    tally(proposal.metadataToEngine);
    tally(proposal.cuesToEngine);
    tally(proposal.restoresToRekordbox);
    tally(proposal.cuesToRekordbox);

    if (section("Conflicts", proposal.conflicts.size())) {
        for (const auto &conflict : proposal.conflicts) {
            std::string subject;
            if (!conflict.rekordboxChoice.empty()) {
                subject = describeEngineUpdateEdit(conflict.rekordboxChoice.front(), stickRoot);
            } else if (!conflict.engineChoice.empty()) {
                subject = describeEngineUpdateEdit(conflict.engineChoice.front(), stickRoot);
            } else {
                subject = conflict.pathKey.empty() ? conflict.header.key : conflict.pathKey;
            }
            Console::info("  " + checkbox(conflict.header) + subject);
            Console::info("      why: " + conflict.header.reasonText);
            Console::info("      rekordbox's side: " + conflict.rekordboxSide);
            Console::info("      " + engineName + "'s side: " + conflict.engineSide);
            if (conflict.rekordboxChoice.empty() && conflict.engineChoice.empty()) {
                Console::info("      neither choice writes anything: settle it elsewhere first");
            }
        }
    }
    if (section(engineName + "'s own, kept", proposal.engineOwnKept.size())) {
        for (const auto &kept : proposal.engineOwnKept) {
            const std::string subject = kept.playlistPath.empty() ? trackLine(kept.engine, stickRoot)
                                                                  : "\"" + kept.playlistPath + "\"";
            Console::info("  " + subject);
            Console::info("      why: " + kept.header.reasonText);
        }
    }
    if (section("Not added", proposal.notAdded.size())) {
        for (const auto &add : proposal.notAdded) {
            Console::info("  " + add.stickRelativePath + "  " + add.rekordbox.title + " (" + add.rekordbox.artist
                          + ")");
            Console::info("      why: " + add.header.reasonText);
        }
    }
    if (proposal.declinedBefore > 0) {
        Console::info("");
        Console::info(std::to_string(proposal.declinedBefore)
                      + " item(s) you decided before stay as they are: rekordbox has not changed them since.");
    }

    Console::info("");
    Console::info("total: " + std::to_string(rows) + " change(s), " + std::to_string(checked) + " checked; "
                  + std::to_string(proposal.conflicts.size()) + " conflict(s); "
                  + std::to_string(proposal.engineOwnKept.size()) + " of " + engineName + "'s own kept; "
                  + std::to_string(proposal.notAdded.size()) + " not added");
    if (proposal.empty()) {
        Console::info("nothing to do: " + engineName + " is in line with this rekordbox export.");
        return SyncAfterExportNothingToDo;
    }
    Console::info("read-only: nothing was written.");
    return SyncAfterExportSomethingToDo;
}

// "sync": two phases. First, analyze both libraries and print the full
// proposal -- what would move which direction, and what can't be applied
// because rekordbox has no write path yet -- without touching anything.
// Only after that does it ask for confirmation (unless --auto or
// --dry-run) before actually writing.
int runSyncCommand(bool wantRekordbox, bool wantEngine, const std::optional<std::string> &rekordboxPath,
                    const std::optional<std::string> &enginePath, bool autoMode, bool dryRun, bool force)
{
    auto resolved = resolveLibraryPaths(wantRekordbox, wantEngine, rekordboxPath, enginePath);
    using seabass::domain::SyncPlan;

    // A stick can carry three catalogs, and sync needs any two of them.
    // OneLibrary lives beside export.pdb under the same PIONEER root.
    const bool hasRekordbox = resolved.rekordboxPath.has_value();
    const bool hasEngine = resolved.enginePath.has_value();
    const bool hasOneLibrary =
        hasRekordbox && seabass::infrastructure::onelibrary::OneLibraryCueWriter::existsFor(*resolved.rekordboxPath);

    if (static_cast<int>(hasRekordbox) + static_cast<int>(hasEngine) + static_cast<int>(hasOneLibrary) < 2) {
        Console::error("sync needs at least two catalogs, found: " +
                        std::string(hasRekordbox ? "rekordbox" : "no rekordbox") + ", " +
                        std::string(hasEngine ? "engine" : "no engine") + ", " +
                        std::string(hasOneLibrary ? "onelibrary" : "no onelibrary"));
        return 1;
    }

    // Before the reading, which takes a while: a stick exchanged in that time is another one, too (#626).
    const auto engineAtRead = hasEngine ? libraryAtRead(*resolved.enginePath) : seabass::infrastructure::paths::FolderIdentity{};
    const auto rekordboxAtRead = hasRekordbox ? libraryAtRead(*resolved.rekordboxPath) : seabass::infrastructure::paths::FolderIdentity{};

    std::vector<seabass::domain::Track> rekordboxTracks;
    std::vector<seabass::domain::Track> engineTracks;
    std::vector<seabass::domain::Track> oneLibraryTracks;
    std::string rekordboxDbFile;
    std::string engineDbFile;
    std::string oneLibraryDbFile;

    try {
        if (hasRekordbox) {
            rekordboxDbFile = seabass::pathToUtf8(seabass::pathFromUtf8(*resolved.rekordboxPath) / "rekordbox" / "export.pdb");
            rekordboxTracks = scanPath(
                std::make_unique<seabass::infrastructure::rekordbox::KaitaiRekordboxReader>(*resolved.rekordboxPath),
                *resolved.rekordboxPath);
        }
        if (hasEngine) {
            engineDbFile = seabass::pathToUtf8(seabass::pathFromUtf8(*resolved.enginePath) / "Database2" / "m.db");
            engineTracks = scanEnginePath(*resolved.enginePath);
            // Streaming tracks (TIDAL) have no real local file. Never sync
            // cues onto/from one, same as the app. See
            // domain::Track::streamingSource's own doc comment.
            engineTracks.erase(std::remove_if(engineTracks.begin(), engineTracks.end(),
                                              [](const seabass::domain::Track &t) { return !t.streamingSource.empty(); }),
                               engineTracks.end());
        }
        if (hasOneLibrary) {
            oneLibraryDbFile =
                seabass::infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(*resolved.rekordboxPath);
            oneLibraryTracks = scanPath(
                std::make_unique<seabass::infrastructure::onelibrary::OneLibraryReader>(*resolved.rekordboxPath),
                *resolved.rekordboxPath);
        }
    } catch (const std::exception &e) {
        Console::error(e.what());
        return 1;
    }
    // #516: a row of OneLibrary's cue table holds its pad as much as the
    // analysis file does, so an Engine loop sync moves never lands on one
    // (as the app's Sync page). Unreadable tables count nothing.
    if (hasOneLibrary && !oneLibraryTracks.empty()) {
        try {
            const seabass::infrastructure::onelibrary::OneLibraryCueTables tables(*resolved.rekordboxPath);
            seabass::domain::notePadsInCueTables(
                rekordboxTracks, oneLibraryTracks,
                [&tables](const seabass::domain::Track &t) {
                    try {
                        return tables.of(std::stoll(t.sourceId));
                    } catch (const std::exception &) {
                        return std::vector<seabass::domain::CueTableEntry>{};
                    }
                },
                [](const std::string &path) { return seabass::application::normalizedPathKey(path); });
        } catch (const std::exception &) {
        }
    }

    // Only for catalogs that are actually present: fileMtime() throws on a
    // path that is not there, and an absent catalog has no mtime to compare.
    auto mtimeOrEpoch = [](const std::string &path) {
        return path.empty() ? std::chrono::system_clock::time_point{} : fileMtime(path);
    };
    auto rekordboxMtime = mtimeOrEpoch(rekordboxDbFile);
    auto engineMtime = mtimeOrEpoch(engineDbFile);
    auto oneLibraryMtime = mtimeOrEpoch(oneLibraryDbFile);

    // rekordbox <-> OneLibrary is deliberately NOT a pair: for cues they
    // are one source, the analysis file both rows name (#59), so there is
    // nothing to compare. See sync_controller.cpp, which makes the same
    // choice for the same reason.
    std::vector<SyncPlan> plans;
    auto addPair = [&plans](const std::vector<seabass::domain::Track> &a,
                            const std::vector<seabass::domain::Track> &b,
                            std::chrono::system_clock::time_point mtimeA,
                            std::chrono::system_clock::time_point mtimeB) {
        for (auto &plan : seabass::application::SyncLibraries().execute(a, b, mtimeA, mtimeB)) {
            plans.push_back(std::move(plan));
        }
    };
    if (hasRekordbox && hasEngine) {
        addPair(rekordboxTracks, engineTracks, rekordboxMtime, engineMtime);
    }
    if (hasEngine && hasOneLibrary) {
        // Only the rows no DeviceLibrary row speaks for, as in the app: a
        // row sharing a DeviceLibrary row's analysis file, or its audio
        // file, is written by the rekordbox <-> Engine pair above.
        for (auto &plan : seabass::application::planEngineWithOneLibrary(engineTracks, oneLibraryTracks,
                                                                         rekordboxTracks, engineMtime, oneLibraryMtime)) {
            plans.push_back(std::move(plan));
        }
    }
    // Cues that could not be read are not "no cues": such a track is left
    // alone (#263). After matching, so its twin is not paired with another.
    plans.erase(std::remove_if(plans.begin(), plans.end(),
                               [](const SyncPlan &plan) {
                                   const auto *track = seabass::domain::trackWithUnreadCues(plan.match);
                                   if (track) {
                                       Console::info("  left alone, its cues could not be read: " + track->title);
                                   }
                                   return track != nullptr;
                               }),
                plans.end());
    // Plans the planner could not settle are the DJ's choice, made in the
    // app; this has no way to ask. The same function the app uses takes them
    // out -- one choice per file -- and holds back every other plan naming a
    // file with an open choice, so neither pair writes a track the DJ has
    // been told to decide about. Filtering only the flagged plans left the
    // other pair free to write that same file.
    // Counted before the choices and the plans waiting on them leave `plans`:
    // they are matched tracks all the same.
    const std::size_t matchedCount = plans.size();
    const std::vector<seabass::domain::CrossSourceSyncConflict> hotCueChoices =
        seabass::domain::CrossSourceConflictDetector::takeHotCueChoices(plans, seabass::application::normalizedPathKey);
    // Two pairs proposing different cues for one track of the third
    // catalog: neither pair can see it, and applying both would leave
    // whichever wrote last. The app's analysis runs the same detector over
    // the same plans; what it splits out is a choice here too, listed with
    // its reason and never written.
    const std::vector<seabass::domain::CrossSourceSyncConflict> sourceConflicts =
        seabass::domain::CrossSourceConflictDetector::takeSourceConflicts(plans);
    if (!hasEngine) {
        // The only two catalogs here are rekordbox and OneLibrary, which is
        // one library in two formats. They are kept level by mirroring on
        // every write, not by syncing, so there is no pair to plan -- and
        // saying "already consistent" would imply this checked something.
        Console::info("");
        Console::info("rekordbox and OneLibrary are one library in two formats, kept in step whenever");
        Console::info("Seabass writes either of them: there is nothing for sync to reconcile between");
        Console::info("them. Add an Engine library to have something to sync with.");
        return 0;
    }

    // --- Phase 1: analyze and propose, no writes yet ---
    Console::info("");
    Console::heading("sync analysis");
    if (hasRekordbox) {
        Console::info("  rekordbox tracks:  " + std::to_string(rekordboxTracks.size()));
    }
    if (hasEngine) {
        Console::info("  engine tracks:     " + std::to_string(engineTracks.size()));
    }
    if (hasOneLibrary) {
        Console::info("  onelibrary tracks: " + std::to_string(oneLibraryTracks.size()));
    }
    Console::info("  matched tracks:    " + std::to_string(matchedCount));

    // Bucketed by the TARGET's own format rather than by which side of the
    // pair it sits on. With more than one pair, trackA is no longer always
    // rekordbox, and position would silently write to the wrong catalog.
    auto targetOf = [](const SyncPlan &plan) {
        return plan.direction == SyncPlan::Direction::ToB ? &plan.match.trackB : &plan.match.trackA;
    };
    std::vector<const SyncPlan *> toEngine;
    std::vector<const SyncPlan *> toRekordbox;
    std::vector<const SyncPlan *> toOneLibrary;
    for (const auto &plan : plans) {
        if (plan.direction == SyncPlan::Direction::None) {
            continue;
        }
        const std::string &format = targetOf(plan)->format;
        if (format == "engine") {
            toEngine.push_back(&plan);
        } else if (format == "rekordbox") {
            toRekordbox.push_back(&plan);
        } else if (format == "onelibrary") {
            toOneLibrary.push_back(&plan);
        }
    }

    // Sync's rule where it cannot know which OneLibrary row a track's cues
    // belong to, as the app's SyncPlanChange has it (#155): a rekordbox
    // target whose file OneLibrary also lists under a row naming analysis
    // files of its own, or a OneLibrary target whose file has another row
    // naming other analysis files. Nothing is written for such a track.
    // Asked for the proposal (cannotTellFromRows() below), so it and the
    // count to confirm leave such a track out and say why, and asked here
    // again, of the writer, just before each write. A lookup that fails
    // is unsure too. Why, or empty; `sharing` gets the rows a rekordbox
    // target's cues are mirrored into.
    using seabass::infrastructure::onelibrary::OneLibraryCueWriter;
    auto cannotTell = [&](OneLibraryCueWriter &oneLibrary, const SyncPlan &plan,
                          std::vector<int64_t> *sharing) -> std::string {
        const auto *target = targetOf(plan);
        if (target->format == "onelibrary") {
            std::vector<int64_t> namingOther;
            try {
                oneLibrary.contentIdsWithAnalysisOf(std::stoll(target->sourceId), &namingOther);
            } catch (const std::exception &e) {
                return std::string("its OneLibrary rows could not be read (") + e.what() + ")";
            }
            return namingOther.empty() ? std::string()
                                       : "OneLibrary lists its file under another row with analysis files of its own";
        }
        if (target->filePath.empty()) {
            return {};
        }
        try {
            std::vector<std::string> written;
            if (auto analyzePath = seabass::infrastructure::rekordbox::findAnlzPathForTrackId(
                    *resolved.rekordboxPath, static_cast<uint32_t>(std::stoul(target->sourceId)))) {
                written = seabass::infrastructure::rekordbox::rekordboxCueFilesFor(*resolved.rekordboxPath, *analyzePath);
            }
            // The rows sharing the files are found by the files, whatever
            // path they store; the rows of the file naming files of their
            // own, by the path, in every spelling of it.
            std::vector<int64_t> ofTheirOwn;
            std::vector<int64_t> rows = oneLibrary.contentIdsSharingFiles(target->filePath, written, &ofTheirOwn);
            if (!ofTheirOwn.empty()) {
                return "OneLibrary lists its file under another row with analysis files of its own";
            }
            if (sharing) {
                *sharing = std::move(rows);
            }
            return {};
        } catch (const std::exception &e) {
            return std::string("its OneLibrary rows could not be read (") + e.what() + ")";
        }
    };
    // The same question for the proposal, from the rows already read: the
    // writer's own connection would be a write to exportLibrary.db (its
    // -wal and -shm), and a dry run writes nothing. A row counts when it
    // names an analysis file that is on the stick, as the writer counts it.
    const fs::path stickRootPath = seabass::pathFromUtf8(*resolved.rekordboxPath).parent_path();
    auto cannotTellFromRows = [&](const SyncPlan &plan) -> std::string {
        using seabass::application::normalizedPathKey;
        const auto *target = targetOf(plan);
        if (target->filePath.empty()) {
            return {};
        }
        const std::string fileKey = normalizedPathKey(target->filePath);
        const std::string ownKey = normalizedPathKey(target->analysisFile);
        for (const auto &row : oneLibraryTracks) {
            if (row.sourceId == target->sourceId && target->format == "onelibrary") {
                continue;
            }
            if (row.analysisFile.empty() || normalizedPathKey(row.filePath) != fileKey
                || normalizedPathKey(row.analysisFile) == ownKey) {
                continue;
            }
            std::error_code ec;
            if (fs::is_regular_file(stickRootPath / seabass::pathFromUtf8(row.analysisFile.substr(1)), ec)) {
                return "OneLibrary lists its file under another row with analysis files of its own";
            }
        }
        return {};
    };
    std::vector<std::pair<const SyncPlan *, std::string>> leftAloneUnsure;
    if (hasOneLibrary && (!toRekordbox.empty() || !toOneLibrary.empty())) {
        for (auto *bucket : {&toRekordbox, &toOneLibrary}) {
            std::vector<const SyncPlan *> kept;
            for (const auto *plan : *bucket) {
                std::string why = cannotTellFromRows(*plan);
                if (why.empty()) {
                    kept.push_back(plan);
                } else {
                    leftAloneUnsure.emplace_back(plan, std::move(why));
                }
            }
            *bucket = std::move(kept);
        }
    }

    if (!hotCueChoices.empty()) {
        Console::info("");
        Console::warn("Cues differ on both sides for " + std::to_string(hotCueChoices.size())
                      + " track(s) in a way sync cannot settle. Not changed: choose a side in the Seabass app's Sync page.");
        for (const auto &choice : hotCueChoices) {
            Console::info("  \"" + choice.sourceA.filename + "\": " + seabass::domain::catalogDisplayName(choice.sourceA.format) + " "
                          + describeCues(choice.sourceA.cues) + "  vs  " + seabass::domain::catalogDisplayName(choice.sourceB.format) + " "
                          + describeCues(choice.sourceB.cues));
            Console::info("  why: " + choice.reasonText);
            const std::string leftOut = seabass::domain::describeCuesLeftOut(choice.cuesLeftOut, choice.reasonText);
            if (!leftOut.empty()) {
                Console::info("  note: " + leftOut);
            }
        }
    }
    if (!sourceConflicts.empty()) {
        Console::info("");
        Console::warn("Two catalogs would write different cues onto " + std::to_string(sourceConflicts.size())
                      + " track(s). Not changed: choose a side in the Seabass app's Sync page.");
        for (const auto &conflict : sourceConflicts) {
            Console::info("  \"" + conflict.target.filename + "\" (" + conflict.target.format + "): "
                          + seabass::domain::catalogDisplayName(conflict.sourceA.format) + " " + describeCues(conflict.cuesFromA) + "  vs  "
                          + seabass::domain::catalogDisplayName(conflict.sourceB.format) + " " + describeCues(conflict.cuesFromB));
            Console::info("  why: " + conflict.reasonText);
        }
    }

    if (!leftAloneUnsure.empty()) {
        Console::info("");
        Console::warn("Left alone, " + std::to_string(leftAloneUnsure.size())
                      + " track(s): sync cannot tell which OneLibrary row their cue points belong to.");
        for (const auto &[plan, why] : leftAloneUnsure) {
            Console::info("  \"" + targetOf(*plan)->filename + "\" (" + targetOf(*plan)->format + ")");
            Console::info("  why: " + why);
        }
    }

    // Cues Engine has no free pad for. Never written and never counted as
    // missing, the way Engine DJ's own import leaves them; said here, so a
    // DJ knows which of rekordbox's memory cues the player will not show.
    std::vector<const SyncPlan *> withLeftOut;
    for (const auto &plan : plans) {
        if (!plan.cuesLeftOut.empty()) {
            withLeftOut.push_back(&plan);
        }
    }
    if (!withLeftOut.empty()) {
        Console::info("");
        Console::info(seabass::domain::catalogDisplayName("engine") + "'s eight pads are full for " + std::to_string(withLeftOut.size()) + " track(s):");
        for (const auto *plan : withLeftOut) {
            const auto &named = plan->match.trackA.format == "engine" ? plan->match.trackB : plan->match.trackA;
            Console::info("  \"" + named.filename + "\": " + seabass::domain::describeCuesLeftOut(plan->cuesLeftOut));
        }
    }

    // #516: Engine's loops beside its own hot cues, on a pad of their own
    // in rekordbox or OneLibrary, or left out there for want of one.
    std::vector<const SyncPlan *> withPadNote;
    for (const auto &plan : plans) {
        if (!plan.padNote.empty()) {
            withPadNote.push_back(&plan);
        }
    }
    if (!withPadNote.empty()) {
        Console::info("");
        Console::info("A player shows one cue per pad in rekordbox and OneLibrary, so " + std::to_string(withPadNote.size())
                      + " track(s) get their loop of " + seabass::domain::catalogDisplayName("engine")
                      + " on a pad of its own, or not at all:");
        for (const auto *plan : withPadNote) {
            const auto &named = plan->match.trackA.format == "engine" ? plan->match.trackB : plan->match.trackA;
            Console::info("  \"" + named.filename + "\" (" + named.format + "): " + plan->padNote);
        }
    }

    if (toEngine.empty() && toRekordbox.empty() && toOneLibrary.empty()) {
        // "Consistent" only when it is. Tracks waiting on a hot cue choice
        // are not consistent -- they were just listed as disagreeing -- and a
        // last line saying otherwise is what a reader, or a script, keeps.
        const std::size_t choices = hotCueChoices.size() + sourceConflicts.size();
        if (choices == 0 && leftAloneUnsure.empty()) {
            Console::info("  nothing to sync: matched tracks' cues are already consistent (or empty on both sides).");
        } else if (choices > 0) {
            Console::info("  nothing else to sync. " + std::to_string(choices)
                          + " track(s) above still disagree and need a choice in the app.");
        } else {
            Console::info("  nothing else to sync. " + std::to_string(leftAloneUnsure.size())
                          + " track(s) above are left alone.");
        }
        return 0;
    }

    if (!toEngine.empty()) {
        Console::info("");
        Console::info("Would copy cues to " + seabass::domain::catalogDisplayName("engine") + " for " + std::to_string(toEngine.size()) + " track(s):");
        for (const auto *plan : toEngine) {
            bool conflict = plan->kind == SyncPlan::Kind::Conflict;
            Console::info("  \"" + targetOf(*plan)->filename + "\": " + describeCues(seabass::domain::copiedCuesOf(*plan)) +
                           (conflict ? "  [differing cues merged; nothing overwritten]" : ""));
        }
    }

    if (!toRekordbox.empty()) {
        Console::info("");
        Console::info("Would copy cues to rekordbox for " + std::to_string(toRekordbox.size()) + " track(s):");
        for (const auto *plan : toRekordbox) {
            bool conflict = plan->kind == SyncPlan::Kind::Conflict;
            Console::info("  \"" + targetOf(*plan)->filename + "\": " + describeCues(seabass::domain::copiedCuesOf(*plan)) +
                           (conflict ? "  [differing cues merged; nothing overwritten]" : ""));
        }
        Console::warn("rekordbox writing is the least-proven part of Seabass: verify the result in rekordbox");
        Console::warn("and on real hardware before trusting it for a gig (see --help's Sync section).");
    }

    if (!toOneLibrary.empty()) {
        Console::info("");
        Console::info("Would copy cues to OneLibrary for " + std::to_string(toOneLibrary.size()) + " track(s):");
        for (const auto *plan : toOneLibrary) {
            bool conflict = plan->kind == SyncPlan::Kind::Conflict;
            Console::info("  \"" + targetOf(*plan)->filename + "\": " + describeCues(seabass::domain::copiedCuesOf(*plan)) +
                           (conflict ? "  [differing cues merged; nothing overwritten]" : ""));
        }
    }

    if (dryRun) {
        Console::info("");
        Console::info("--dry-run: no changes made.");
        return 0;
    }

    // --- Phase 2: single confirmation gate ---
    size_t totalChanges = toEngine.size() + toRekordbox.size() + toOneLibrary.size();
    bool apply = autoMode || Console::confirm("\nApply the " + std::to_string(totalChanges) + " change(s) above?");
    if (!apply) {
        Console::info("skipped: no changes made.");
        return 0;
    }
    if ((hasEngine && refuseIfLockedByGui(*resolved.enginePath, force))
        || (hasRekordbox && refuseIfLockedByGui(*resolved.rekordboxPath, force))) {
        return 1;
    }

    // --- Phase 3: apply ---
    std::string putBackSaid;
    try {
        // The same on-stick write locks the GUI's writes hold, for every
        // catalog present (one lock when they share a stick). OneLibrary
        // lives under the rekordbox root, so it needs no lock of its own.
        std::vector<std::string> lockDirs;
        if (hasEngine) {
            lockDirs.push_back(seabass::infrastructure::backup::backupDirForCatalogPath(*resolved.enginePath));
        }
        if (hasRekordbox) {
            lockDirs.push_back(seabass::infrastructure::backup::backupDirForCatalogPath(*resolved.rekordboxPath));
        }

        // A store and a log per stick root, created only where there is a
        // catalog to write. rekordbox and OneLibrary share both.
        const std::string engineRootDir =
            hasEngine ? seabass::pathToUtf8(seabass::pathFromUtf8(*resolved.enginePath).parent_path()) : std::string();
        const std::string rekordboxRootDir =
            hasRekordbox ? seabass::pathToUtf8(seabass::pathFromUtf8(*resolved.rekordboxPath).parent_path()) : std::string();

        std::optional<seabass::infrastructure::backup::FilesystemBackupStore> engineBackupStoreOpt;
        std::optional<seabass::infrastructure::logging::FileOperationLog> engineLogOpt;
        if (hasEngine) {
            engineBackupStoreOpt.emplace(seabass::pathToUtf8(seabass::infrastructure::paths::stickBackupsDir(seabass::pathFromUtf8(engineRootDir))), engineRootDir);
            engineLogOpt.emplace(seabass::pathToUtf8(seabass::infrastructure::paths::stickOperationLog(seabass::pathFromUtf8(engineRootDir))), engineRootDir);
            // The root is the folder the user named on the command line, not a stick found by Seabass (#308).
            engineBackupStoreOpt->holdRootAsGiven();
            engineLogOpt->holdRootAsGiven();
        }
        std::optional<seabass::infrastructure::backup::FilesystemBackupStore> rekordboxBackupStoreOpt;
        std::optional<seabass::infrastructure::logging::FileOperationLog> rekordboxLogOpt;
        if (hasRekordbox) {
            rekordboxBackupStoreOpt.emplace(seabass::pathToUtf8(seabass::infrastructure::paths::stickBackupsDir(seabass::pathFromUtf8(rekordboxRootDir))), rekordboxRootDir);
            rekordboxLogOpt.emplace(seabass::pathToUtf8(seabass::infrastructure::paths::stickOperationLog(seabass::pathFromUtf8(rekordboxRootDir))), rekordboxRootDir);
            rekordboxBackupStoreOpt->holdRootAsGiven();
            rekordboxLogOpt->holdRootAsGiven();
        }
        // The roots are held, then the folders are looked at, then the locks are made (#308): holding only reads,
        // and a pull after the check is refused by the holds.
        try {
            if (hasEngine) {
                requireLibraryFolderThere(*resolved.enginePath, engineAtRead);
            }
            if (hasRekordbox) {
                requireLibraryFolderThere(*resolved.rekordboxPath, rekordboxAtRead);
            }
        } catch (const std::exception &e) {
            Console::error(e.what());
            return 1;
        }
        auto stickLocks = seabass::infrastructure::backup::acquireStickLocks(lockDirs);

        // Tracks whose Engine row, on either side, has no sample rate to be
        // found: left out here, before anything is backed up or written.
        std::optional<EngineFileRates> engineFiles;
        size_t leftAloneWithoutRate = 0;
        if (hasEngine) {
            engineFiles.emplace(*resolved.enginePath);
            // Only asks: m.db from a copy when a read of the stick's own
            // would write beside it (#467); audio from the stick.
            const seabass::infrastructure::StickDatabaseRead askedRead =
                seabass::infrastructure::StickDatabaseRead::engine(*resolved.enginePath);
            seabass::infrastructure::engine::LibdjinteropEngineCueWriter asked(askedRead.rootUtf8());
            asked.setAudioRoot(*resolved.enginePath);
            asked.setSampleRateSource(engineFiles->source());
            for (auto *bucket : {&toEngine, &toRekordbox, &toOneLibrary}) {
                std::erase_if(*bucket, [&](const SyncPlan *plan) {
                    const auto *target = targetOf(*plan);
                    const auto &source = target == &plan->match.trackB ? plan->match.trackA : plan->match.trackB;
                    std::string why = engineCuesUnplaceable(asked, *target, true);
                    if (why.empty()) {
                        why = engineCuesUnplaceable(asked, source, false);
                    }
                    if (why.empty()) {
                        return false;
                    }
                    ++leftAloneWithoutRate;
                    Console::warn(why + ".");
                    engineLogOpt->record("sync: left " + target->format + " track id=" + target->sourceId + " alone: " + why);
                    return true;
                });
            }
        }

        // Where each target's cues were first (#192): its record's file,
        // backed up with the sync (noted absent when there is none yet, so
        // a restore takes the new one away). A folder in its place is not
        // backed up: the track's record is refused below, and the track
        // left alone.
        namespace origins = seabass::infrastructure::local;
        const auto addOriginsFile = [](std::vector<std::string> &files, const std::string &catalogPath,
                                       const seabass::domain::Track &target) {
            const std::string file = origins::cueOriginsFileOf(catalogPath, target);
            std::error_code ec;
            const auto type = file.empty() ? std::filesystem::file_type::none
                                           : std::filesystem::symlink_status(seabass::pathFromUtf8(file), ec).type();
            if (type == std::filesystem::file_type::regular || type == std::filesystem::file_type::not_found) {
                files.push_back(file);
            }
        };

        // A track's record of where its cues were first, written just
        // before its cues: a track whose record cannot be written (read,
        // damaged, a folder in its place) is left alone, nothing of it
        // written.
        size_t leftAloneForOrigins = 0;
        const auto recordOrLeaveAlone = [&](const std::string &catalogPath, const seabass::domain::Track &target,
                                            const std::vector<seabass::domain::CuePoint> &before,
                                            const std::vector<seabass::domain::CuePoint> &after,
                                            seabass::infrastructure::logging::FileOperationLog &log)
            -> std::optional<origins::CueOriginsWritten> {
            try {
                return origins::recordCueMovesNow(catalogPath, target, before, after, "sync");
            } catch (const std::exception &e) {
                ++leftAloneForOrigins;
                Console::warn("left \"" + target.filename + "\" alone: where its cue points were first could not be "
                              "recorded: " + e.what());
                log.record("sync: left " + target.format + " track id=" + target.sourceId
                           + " alone: its cue origins could not be recorded: " + e.what());
                return std::nullopt;
            }
        };
        // A track's cue write that failed after its record was written:
        // the row read again (`readAgain`), and the record put back as it
        // was when the row still holds `before`, so a continued line does
        // not say the cue is where it never got. A write that landed in
        // part (Engine's cue columns have no transaction over them) is
        // recorded as it landed instead; a row that cannot be read again
        // keeps the record as written.
        using CueList = std::vector<seabass::domain::CuePoint>;
        const auto settleRecord = [&](const origins::CueOriginsWritten &written, const std::string &catalogPath,
                                      const seabass::domain::Track &target, const CueList &before,
                                      const std::function<std::optional<CueList>()> &readAgain,
                                      seabass::infrastructure::logging::FileOperationLog &log) {
            try {
                if (const std::string kept =
                        origins::settleCueOriginsAfterFailedWrite(written, catalogPath, target, before, readAgain, "sync");
                    !kept.empty()) {
                    log.record("sync: kept the cue origins of track id=" + target.sourceId
                               + " as written after its failed write: " + kept);
                }
            } catch (const std::exception &e) {
                Console::warn("could not put back where the cue points of \"" + target.filename
                              + "\" were first: " + e.what());
                log.record("sync: could not put back the cue origins of track id=" + target.sourceId + ": " + e.what());
            }
        };
        // A row's cues as its library holds them now, read afresh. The
        // rekordbox and OneLibrary readers give a row whose analysis file
        // cannot be read no cues rather than an error, so the settle above
        // cannot tell that from a row with none. Harmless: the moves
        // recorded against "no cues" are none (a cue that is not there has
        // not moved), so the record goes back as it was.
        const auto cuesNowOf = [](std::unique_ptr<seabass::application::LibraryReader> reader,
                                  const std::string &sourceId) -> std::optional<CueList> {
            for (const auto &row : reader->readAll()) {
                if (row.sourceId == sourceId) {
                    return row.cues;
                }
            }
            return std::nullopt;
        };

        // A fault of one track is that track's alone (#160): it is left
        // whole, named with the reason, and the sync goes on. Told by where
        // it is met, as the app's SyncPlanChange has it: an analysis file
        // that reads but is none (0 bytes, cut off), asked before anything
        // of the track is written; or the Engine writer's own
        // DamagedEngineRowError, thrown before anything of the row is
        // written. Whatever else a write throws can be the stick or a
        // library, and puts everything back.
        size_t leftAloneDamagedFile = 0;
        size_t leftAloneDamagedRow = 0;
        const auto leaveAloneDamagedFile = [&](const seabass::domain::Track &target, const std::vector<std::string> &files) {
            namespace rb = seabass::infrastructure::rekordbox;
            if (rb::cueFilesState(files) != rb::CueFileState::Damaged) {
                return false;
            }
            ++leftAloneDamagedFile;
            Console::warn("left \"" + target.filename + "\" alone on " + seabass::domain::catalogDisplayName(target.format)
                          + ": its analysis file for cue points is damaged or empty, so its cue points were not written there");
            rekordboxLogOpt->record("sync: left " + target.format + " track id=" + target.sourceId
                                    + " alone: its analysis file for cues is damaged or empty");
            return true;
        };
        const auto leaveAloneDamagedRow = [&](const seabass::domain::Track &target,
                                              const seabass::infrastructure::engine::DamagedEngineRowError &e) {
            const auto *unknownRate = dynamic_cast<const seabass::infrastructure::engine::UnknownEngineRateError *>(&e);
            const std::string why = unknownRate ? unknownRate->reason() : e.what();
            ++(unknownRate ? leftAloneWithoutRate : leftAloneDamagedRow);
            Console::warn("left \"" + target.filename + "\" alone on " + seabass::domain::catalogDisplayName(target.format)
                          + ": " + why);
            engineLogOpt->record("sync: left engine track id=" + target.sourceId + " alone: " + why);
        };

        // Everything this sync will overwrite, resolved before a single
        // byte is written, and backed up as ONE record per stick rather
        // than one per file. The CLI used to call backup() inside the write
        // loop: a 939-track sync left 942 separate records, which Manage
        // Backups lists individually and Undo cannot revert as a unit.
        // Same shape as the GUI's save loop -- declare, back up once, write.
        // A file is named for each track that writes it, for the room check.
        std::vector<std::string> rekordboxFiles;
        std::map<std::string, std::vector<std::string>> analysisFilesOf;  // by the DeviceLibrary row's id
        for (const auto *plan : toRekordbox) {
            auto analyzePath = seabass::infrastructure::rekordbox::findAnlzPathForTrackId(
                *resolved.rekordboxPath, static_cast<uint32_t>(std::stoul(targetOf(*plan)->sourceId)));
            if (analyzePath) {
                for (const auto &file :
                     seabass::infrastructure::rekordbox::rekordboxCueFilesFor(*resolved.rekordboxPath, *analyzePath)) {
                    rekordboxFiles.push_back(file);
                    analysisFilesOf[targetOf(*plan)->sourceId].push_back(file);
                }
            }
        }
        if (hasOneLibrary && (!toOneLibrary.empty() || !toRekordbox.empty())) {
            rekordboxFiles.push_back(oneLibraryDbFile);  // written directly, or mirrored into
            // And the analysis files its rows name, which is where a
            // OneLibrary cue write lands first (#59). Usually the ones the
            // rekordbox targets above already put in the set.
            seabass::infrastructure::onelibrary::OneLibraryCueWriter files(*resolved.rekordboxPath);
            for (const auto *targets : {&toOneLibrary, &toRekordbox}) {
                for (const auto *plan : *targets) {
                    if (!targetOf(*plan)->filePath.empty()) {
                        for (auto &file : files.cueFilesForPath(targetOf(*plan)->filePath)) {
                            rekordboxFiles.push_back(std::move(file));
                        }
                    }
                }
            }
        }

        for (const auto *targets : {&toRekordbox, &toOneLibrary}) {
            for (const auto *plan : *targets) {
                addOriginsFile(rekordboxFiles, *resolved.rekordboxPath, *targetOf(*plan));
            }
        }
        std::vector<std::string> engineFilesWritten;
        if (!toEngine.empty()) {
            engineFilesWritten.push_back(engineDbFile);
            for (const auto *plan : toEngine) {
                addOriginsFile(engineFilesWritten, *resolved.enginePath, *targetOf(*plan));
            }
        }

        // One a stick, and all of them before the first write: a write that
        // fails, over more than its own track, puts back every library
        // (#472). The writers below are gone, and their databases closed,
        // before these go.
        const bool twoSticks = hasEngine && hasRekordbox
            && seabass::application::normalizedPathKey(engineRootDir)
                != seabass::application::normalizedPathKey(rekordboxRootDir);
        std::optional<seabass::cli::UndoableWrite> engineGuard;
        std::optional<seabass::cli::UndoableWrite> rekordboxGuard;
        const auto backUp = [&](std::optional<seabass::cli::UndoableWrite> &guard,
                                std::optional<seabass::infrastructure::backup::FilesystemBackupStore> &store,
                                std::optional<seabass::infrastructure::logging::FileOperationLog> &log,
                                const std::string &root, const std::vector<std::string> &files) {
            if (files.empty()) {
                return;
            }
            guard.emplace(*store, *log, root, "sync", force, putBackSaid,
                          seabass::cli::WrittenPlace{.library = {}, .stick = twoSticks ? root : std::string()});
            const auto record = guard->begin(files);
            Console::info("");
            Console::info("backed up " + std::to_string(record.filePaths.size()) + " file(s) to " + record.path);
        };
        if (hasEngine && hasRekordbox && !twoSticks) {
            rekordboxFiles.insert(rekordboxFiles.end(), engineFilesWritten.begin(), engineFilesWritten.end());
            engineFilesWritten.clear();
        }
        backUp(rekordboxGuard, rekordboxBackupStoreOpt, rekordboxLogOpt, rekordboxRootDir, rekordboxFiles);
        backUp(engineGuard, engineBackupStoreOpt, engineLogOpt, engineRootDir, engineFilesWritten);

        size_t engineCuesCopied = 0;
        size_t engineSynced = 0;
        int engineMemoryCuesInLeadIn = 0;
        int engineLoopsInLeadIn = 0;
        if (!toEngine.empty()) {
            seabass::infrastructure::engine::LibdjinteropEngineCueWriter writer(*resolved.enginePath);
            writer.setSampleRateSource(engineFiles->source());
            for (const auto *plan : toEngine) {
                const auto *target = targetOf(*plan);
                // The record holds Engine's cues as Engine stores them;
                // the writer takes the file's shift off what it is given.
                std::optional<CueList> stored;
                try {
                    stored = writer.storedCues(target->sourceId);
                } catch (const seabass::infrastructure::engine::DamagedEngineRowError &e) {
                    leaveAloneDamagedRow(*target, e);
                    continue;
                }
                if (!stored) {
                    ++leftAloneForOrigins;
                    Console::warn("left \"" + target->filename + "\" alone: its Engine row is not there");
                    engineLogOpt->record("sync: left engine track id=" + target->sourceId + " alone: no such row");
                    continue;
                }
                const auto recorded = recordOrLeaveAlone(
                    *resolved.enginePath, *target, *stored,
                    origins::onEngineTimeline(plan->cuesToApply, writer.cueTimelineShiftMs(target->sourceId)),
                    *engineLogOpt);
                if (!recorded) {
                    continue;
                }
                try {
                    writer.writeHotCues(target->sourceId, plan->cuesToApply);
                } catch (const seabass::infrastructure::engine::DamagedEngineRowError &e) {
                    // Nothing of the row was written: its record goes back,
                    // and when that fails, so does everything.
                    origins::putBackCueOrigins(*recorded);
                    leaveAloneDamagedRow(*target, e);
                    continue;
                } catch (...) {
                    settleRecord(*recorded, *resolved.enginePath, *target, *stored,
                                 [&] { return writer.storedCues(target->sourceId); }, *engineLogOpt);
                    throw;
                }
                ++engineSynced;
                engineCuesCopied += seabass::domain::copiedCuesOf(*plan).size();
                engineLogOpt->record("sync: copied cues (" + describeCues(seabass::domain::copiedCuesOf(*plan)) +
                                  ") from rekordbox track \"" + plan->match.trackA.title +
                                  "\" (id=" + plan->match.trackA.sourceId +
                                  ") to engine track id=" + plan->match.trackB.sourceId);
            }
            engineMemoryCuesInLeadIn = writer.memoryCuesDroppedByLeadInShift();
            if (engineMemoryCuesInLeadIn > 0) {
                engineLogOpt->record("sync: left out " + std::to_string(engineMemoryCuesInLeadIn)
                                     + " memory cue(s) inside an MP3's lead-in (Engine cannot hold them)");
            }
            engineLoopsInLeadIn = writer.loopsDroppedByLeadInShift();
            if (engineLoopsInLeadIn > 0) {
                engineLogOpt->record("sync: left out " + std::to_string(engineLoopsInLeadIn)
                                     + " loop(s) wholly inside an MP3's lead-in (nothing of them is left on Engine's timeline)");
            }
        }

        // The tracks cannotTell() left out above, and any it finds now,
        // just before the write: nothing written, and said.
        size_t leftAloneAsUnknown = leftAloneUnsure.size();
        for (const auto &[plan, why] : leftAloneUnsure) {
            rekordboxLogOpt->record("sync: left " + targetOf(*plan)->format + " track id=" + targetOf(*plan)->sourceId
                                    + " alone: " + why + "; sync cannot tell which OneLibrary row its cues belong to");
        }
        auto leaveAlone = [&](const seabass::domain::Track &target, const std::string &why) {
            ++leftAloneAsUnknown;
            Console::warn("left \"" + target.filename + "\" alone: " + why
                          + ", and sync cannot tell which OneLibrary row its cue points belong to");
            rekordboxLogOpt->record("sync: left " + target.format + " track id=" + target.sourceId + " alone: " + why
                                    + "; sync cannot tell which OneLibrary row its cues belong to");
        };

        size_t rekordboxCuesCopied = 0;
        size_t rekordboxSynced = 0;
        size_t mirrorUnchecked = 0;
        if (!toRekordbox.empty()) {
            seabass::infrastructure::rekordbox::RekordboxCueWriter writer(*resolved.rekordboxPath);
            // A pad the sync creates in rekordbox that rekordbox did not
            // have gets the source's cue name and colour with it; a pad
            // rekordbox already has keeps its own name (#335), as in the app.
            writer.setNamesNewCues(true);
            writer.setKeepsTypedNames(true);
            std::optional<seabass::infrastructure::onelibrary::OneLibraryCueWriter> mirror;
            if (hasOneLibrary) {
                mirror.emplace(*resolved.rekordboxPath);
                mirror->setKeepsTypedNames(true);
            }

            for (const auto *plan : toRekordbox) {
                const auto *target = targetOf(*plan);
                const auto &source =
                    plan->direction == SyncPlan::Direction::ToB ? plan->match.trackA : plan->match.trackB;
                // The OneLibrary rows the cues are mirrored into, asked
                // again before anything of the track is written.
                std::vector<int64_t> sharing;
                if (mirror) {
                    if (const std::string why = cannotTell(*mirror, *plan, &sharing); !why.empty()) {
                        leaveAlone(*target, why);
                        continue;
                    }
                }
                if (leaveAloneDamagedFile(*target, analysisFilesOf[target->sourceId])) {
                    continue;
                }
                const auto recorded =
                    recordOrLeaveAlone(*resolved.rekordboxPath, *target, target->cues, plan->cuesToApply, *rekordboxLogOpt);
                if (!recorded) {
                    continue;
                }
                try {
                    writer.writeHotCues(target->sourceId, plan->cuesToApply);
                } catch (...) {
                    settleRecord(*recorded, *resolved.rekordboxPath, *target, target->cues, [&] {
                        return cuesNowOf(std::make_unique<seabass::infrastructure::rekordbox::KaitaiRekordboxReader>(
                                             *resolved.rekordboxPath),
                                         target->sourceId);
                    }, *rekordboxLogOpt);
                    throw;
                }
                rekordboxCuesCopied += seabass::domain::copiedCuesOf(*plan).size();
                ++rekordboxSynced;
                rekordboxLogOpt->record("sync: copied cues (" + describeCues(seabass::domain::copiedCuesOf(*plan)) + ") from "
                                        + source.format + " track \"" + source.title + "\" (id="
                                        + source.sourceId + ") to rekordbox track id=" + target->sourceId);

                // export.pdb and exportLibrary.db are one library in two
                // formats, so a cue written to one belongs in the other.
                // This is why sync does not plan them as a pair. Only into
                // the rows naming the analysis files just written: a row
                // with files of its own left the track alone above.
                if (mirror && !target->filePath.empty()) {
                    try {
                        if (sharing.empty()) {
                            rekordboxLogOpt->record("sync: no OneLibrary row of track id=" + target->sourceId
                                                    + " names its analysis files; nothing mirrored");
                        } else {
                            const size_t readBacksBefore = mirror->unmadeReadBacks().size();
                            mirror->writeCuesForContents(sharing, plan->cuesToApply);
                            // A read-back that could not be made is "written,
                            // but not checked" (#161): warned about and counted
                            // separately, and still counted as a synced track
                            // above, since the rows were written.
                            mirrorUnchecked += seabass::cli::reportUncheckedReadBacks(
                                *mirror, target->filename, readBacksBefore, &*rekordboxLogOpt, "sync: ");
                            rekordboxLogOpt->record("sync: also wrote cues to the OneLibrary copy of track id="
                                                    + target->sourceId);
                        }
                    } catch (const std::exception &e) {
                        // One library in two formats: they are not left
                        // to differ, and everything is put back.
                        rekordboxLogOpt->record(std::string("sync: OneLibrary cue mirror failed: ") + e.what());
                        throw std::runtime_error("could not mirror the cues of \"" + target->filename
                                                 + "\" into OneLibrary: " + e.what());
                    }
                }
            }
        }

        size_t oneLibraryCuesCopied = 0;
        size_t oneLibrarySynced = 0;
        size_t oneLibraryUnchecked = 0;
        if (!toOneLibrary.empty()) {
            seabass::infrastructure::onelibrary::OneLibraryCueWriter writer(*resolved.rekordboxPath);
            // The same rule as the app's SyncPlanChange for a OneLibrary
            // target (#335): new pads get the source's name and colour.
            writer.setNamesNewCues(true);
            writer.setKeepsTypedNames(true);
            for (const auto *plan : toOneLibrary) {
                const auto *target = targetOf(*plan);
                const auto &source =
                    plan->direction == SyncPlan::Direction::ToB ? plan->match.trackA : plan->match.trackB;
                // The row planned (its sourceId is its content id) and the
                // rows of its file naming its analysis file.
                if (const std::string why = cannotTell(writer, *plan, nullptr); !why.empty()) {
                    leaveAlone(*target, why);
                    continue;
                }
                if (leaveAloneDamagedFile(*target, writer.cueFilesForContent(std::stoll(target->sourceId)))) {
                    continue;
                }
                const std::vector<int64_t> rows = writer.contentIdsWithAnalysisOf(std::stoll(target->sourceId));
                const auto recorded =
                    recordOrLeaveAlone(*resolved.rekordboxPath, *target, target->cues, plan->cuesToApply, *rekordboxLogOpt);
                if (!recorded) {
                    continue;
                }
                const size_t readBacksBefore = writer.unmadeReadBacks().size();
                try {
                    writer.writeCuesForContents(rows, plan->cuesToApply);
                } catch (const std::exception &e) {
                    settleRecord(*recorded, *resolved.rekordboxPath, *target, target->cues, [&] {
                        return cuesNowOf(std::make_unique<seabass::infrastructure::onelibrary::OneLibraryReader>(
                                             *resolved.rekordboxPath),
                                         target->sourceId);
                    }, *rekordboxLogOpt);
                    rekordboxLogOpt->record("sync: could not write cues to onelibrary track \"" + target->filename
                                            + "\" (id=" + target->sourceId + "): " + e.what());
                    throw std::runtime_error("could not write cues to OneLibrary for \"" + target->filename + "\": "
                                             + e.what());
                }
                // A read-back that could not be made is "written, but not
                // checked" (#161): warned about with the file and counted
                // separately, and still counted as a synced track below,
                // since the rows were written.
                oneLibraryUnchecked += seabass::cli::reportUncheckedReadBacks(
                    writer, target->filename, readBacksBefore, &*rekordboxLogOpt, "sync: ");
                oneLibraryCuesCopied += seabass::domain::copiedCuesOf(*plan).size();
                ++oneLibrarySynced;
                rekordboxLogOpt->record("sync: copied cues (" + describeCues(seabass::domain::copiedCuesOf(*plan)) + ") from "
                                        + source.format + " track \"" + source.title + "\" (id="
                                        + source.sourceId + ") to onelibrary track \"" + target->filename + "\"");
            }
        }

        for (auto *guard : {&engineGuard, &rekordboxGuard}) {
            if (*guard) {
                (*guard)->done();
            }
        }
        requireStickTookAll(putBackSaid);

        Console::info("");
        Console::heading("sync summary");
        if (!toEngine.empty()) {
            Console::info("  synced " + std::to_string(engineSynced) + " track(s) to Engine: copied " +
                           std::to_string(engineCuesCopied) + " cue(s) total");
            if (engineMemoryCuesInLeadIn > 0) {
                Console::warn("  left out " + std::to_string(engineMemoryCuesInLeadIn)
                              + " memory cue(s) inside an MP3's lead-in: on Engine's timeline they fall at"
                              + " or before the start, which Engine reads as no cue");
            }
            if (engineLoopsInLeadIn > 0) {
                Console::warn("  left out " + std::to_string(engineLoopsInLeadIn)
                              + " loop(s) wholly inside an MP3's lead-in: on Engine's timeline they end at"
                              + " or before the start");
            }
        }
        if (!toRekordbox.empty()) {
            Console::info("  synced " + std::to_string(rekordboxSynced) + " track(s) to rekordbox: copied " +
                           std::to_string(rekordboxCuesCopied) + " cue(s) total");
            if (mirrorUnchecked > 0) {
                Console::warn("  " + std::to_string(mirrorUnchecked)
                              + " of them written to OneLibrary but not checked");
            }
        }
        if (!toOneLibrary.empty()) {
            Console::info("  synced " + std::to_string(oneLibrarySynced) + " track(s) to OneLibrary: copied " +
                           std::to_string(oneLibraryCuesCopied) + " cue(s) total");
            if (oneLibraryUnchecked > 0) {
                Console::warn("  " + std::to_string(oneLibraryUnchecked) + " of them written but not checked");
            }
        }
        if (leftAloneAsUnknown > 0) {
            Console::warn("  left " + std::to_string(leftAloneAsUnknown) + " track(s) alone: sync cannot tell which "
                          "OneLibrary row their cue points belong to");
        }
        if (leftAloneWithoutRate > 0) {
            Console::warn("  left " + std::to_string(leftAloneWithoutRate) + " track(s) alone: where Engine has their cues "
                          "could not be told, see above");
        }
        if (leftAloneDamagedFile > 0) {
            Console::warn("  left " + std::to_string(leftAloneDamagedFile) + " track(s) alone: their analysis file for "
                          "cue points is damaged or empty. Analyse again in the Seabass app repairs it; then sync again");
        }
        if (leftAloneDamagedRow > 0) {
            Console::warn("  left " + std::to_string(leftAloneDamagedRow) + " track(s) alone: their row in Engine's "
                          "library is damaged, see above");
        }
        if (leftAloneForOrigins > 0) {
            Console::warn("  left " + std::to_string(leftAloneForOrigins) + " track(s) alone: where their cue points "
                          "were first could not be recorded");
        }
    } catch (const std::exception &e) {
        return failedWrite(e, putBackSaid);
    }

    return 0;
}

// copy-beatgrids' experimental half: rekordbox's waveforms too, and the
// tracks the player has not analysed completed from rekordbox's analysis.
struct AnalysisImportArgs
{
    bool waveforms = false;
    // With waveforms: also over the waveform the player drew.
    bool overwritePlayerWaveforms = false;
    // For testing on hardware: no overview file, zero loudness.
    bool skipOverviewFile = false;
    bool zeroLoudness = false;
    // rekordbox playlists by name, case ignored: the whole path
    // ("Folder/List") or its last part.
    std::vector<std::string> playlists;
    // The ways back instead of a copy.
    bool restoreEngineAnalysis = false;
    bool letPlayerAnalyse = false;
};

// The rows that failed as they were written, though the check before had
// found nothing wrong with them: named, and an exception, on which all goes
// back (#472). A row the check had failed too was never written.
static void requireNoNewFailures(const std::vector<seabass::application::BeatGridCopyFailure> &failures,
                                 const std::vector<seabass::application::BeatGridCopyFailure> &foundBefore)
{
    std::set<std::string> known;
    for (const auto &failure : foundBefore) {
        known.insert(failure.item.engineTrackId);
    }
    int failed = 0;
    for (const auto &failure : failures) {
        if (!known.contains(failure.item.engineTrackId)) {
            ++failed;
            Console::warn("  \"" + failure.item.title + "\" (Engine id " + failure.item.engineTrackId + "): "
                          + failure.message);
        }
    }
    if (failed > 0) {
        throw std::runtime_error(std::to_string(failed) + " track(s) could not be written, see above");
    }
}

// copy-beatgrids --restore-engine-analysis / --let-player-analyse: the
// player's kept analysis put back, or the rows marked for its analysis,
// over the plan's tracks. Checked first and printed, then (unless
// --dry-run) confirmed and written: Engine's m.db, the overview files a
// restore changes, the ledger and the kept entries backed up (those not
// there noted absent) before the first byte changes. The ledger lines of
// the tracks whose analysis is the player's again are taken out.
int runEngineAnalysisWayBack(const seabass::application::BeatGridCopyPlan &plan, const std::string &stickRoot,
                             const std::string &enginePath, const seabass::infrastructure::paths::FolderIdentity &engineAtRead,
                             bool restore, bool dryRun, bool autoMode, bool force,
                             bool overwrite, const seabass::infrastructure::local::BeatGridLedger &ledger,
                             const std::string &ledgerError)
{
    namespace app = seabass::application;
    namespace paths = seabass::infrastructure::paths;
    namespace local = seabass::infrastructure::local;
    const auto root = seabass::pathFromUtf8(stickRoot);
    const std::string engineDbFile = seabass::pathToUtf8(seabass::pathFromUtf8(enginePath) / "Database2" / "m.db");
    const auto overviewFileOf = [&enginePath](const std::string &relative) {
        return seabass::pathToUtf8(seabass::pathFromUtf8(enginePath) / seabass::pathFromUtf8(relative));
    };
    const std::string what = restore ? "restore-engine-analysis" : "let-player-analyse";

    struct Counts
    {
        app::EngineAnalysisRestoreCounts restore;
        app::LetPlayerAnalyseCounts mark;
    };
    const auto runAll = [&](seabass::infrastructure::engine::LibdjinteropEngineCueWriter &writer, bool preview) {
        seabass::cli::TerminalProgressReporter progress;
        Counts c;
        if (restore) {
            c.restore = app::restoreEngineAnalysis(plan, writer, {overwrite, preview}, app::CancellationToken::none(),
                                                   progress);
        } else {
            app::LetPlayerAnalyseOptions options;
            options.includeEditedGrids = overwrite;
            options.previewOnly = preview;
            c.mark = app::letPlayerAnalyseAgain(plan, writer, ledger, options, app::CancellationToken::none(), progress);
        }
        return c;
    };
    const auto line = [](const std::string &label, int count, bool always = false) {
        if (count > 0 || always) {
            Console::info("  " + label + std::string(label.size() < 32 ? 32 - label.size() : 1, ' ')
                          + std::to_string(count));
        }
    };
    const auto print = [&](const std::string &heading, const Counts &c, bool preview) {
        const auto &failures = restore ? c.restore.failures : c.mark.failures;
        for (const auto &failure : failures) {
            Console::warn("  \"" + failure.item.title + "\" (Engine id " + failure.item.engineTrackId + "): "
                          + failure.message);
        }
        for (const auto &refusal : restore ? c.restore.refusals : c.mark.refusals) {
            Console::info("  \"" + refusal.item.title + "\" (Engine id " + refusal.item.engineTrackId
                          + ") left alone: " + refusal.message);
        }
        Console::info("");
        Console::heading(heading);
        if (restore) {
            const auto &r = c.restore;
            line(preview ? "would be restored:" : "restored:", preview ? r.wouldRestore : r.restored, true);
            line("already Engine's own:", r.alreadyEngines);
            line("nothing kept:", r.nothingKept);
            line("kept analysis unreadable:", r.keptDamaged);
            line("kept for another row:", r.stale);
            line("changed on the player since:", r.changedSince);
            line("left alone, it would move the beat under cue points:", r.cuesOffBeat);
            line("left alone, cue points could not be compared:", r.cuesNotCompared);
            line("Engine library too old:", r.unsupportedLibrary);
            line("failed:", r.failed);
            line("not reached:", r.notReached);
            line("total:", r.total(), true);
        } else {
            const auto &m = c.mark;
            line(preview ? "would be marked for analysis:" : "marked for analysis:", preview ? m.wouldMark : m.marked,
                 true);
            line("not analysed:", m.notAnalysed);
            line("left alone, the row names another file now:", m.anotherFile);
            line("left alone, beat grid locked, moved or unreadable:", m.gridSetOnPlayer);
            line("left alone, analysis cannot be kept first:", m.cannotKeep);
            line("Engine library too old:", m.unsupportedLibrary);
            line("failed:", m.failed);
            line("not reached:", m.notReached);
            line("total:", m.total(), true);
            line("beat grid locked, moved or unreadable, included:", m.editedIncluded);
            line("of these, beat grid Seabass wrote, not kept:", m.seabassGridNotKept);
            line("of these, unreadable beat grid, not kept:", m.unreadableNotKept);
            if (m.seabassGridNotKept > 0) {
                Console::info("  A beat grid Seabass wrote is not kept, locked or not; an analysis kept before it was "
                              "written stays. To have");
                Console::info("  the beat grid back, copy it from rekordbox again, or use Analyse Again where Seabass "
                              "analysed the track itself.");
            }
            if (m.unreadableNotKept > 0) {
                Console::info("  Beat data that cannot be read is not kept where an analysis was kept before: that one "
                              "stays, and can be");
                Console::info("  put back until the player has analysed the track.");
            }
            if (m.gridSetOnPlayer > 0) {
                Console::info("  A beat grid locked or moved on the player is the DJ's own work, so those tracks stay as "
                              "they are, and so");
                Console::info("  do tracks whose beat grid cannot be read.");
                Console::info("  To include them, give --overwrite-engine-edits as well.");
            }
            if (m.cannotKeep > 0) {
                Console::info("  An analysis that cannot be kept on the stick first is not cleared, as it could not be "
                              "put back.");
                Console::info("  What to do is said at each track above.");
            }
        }
    };

    Console::info("");
    Console::info(restore ? "Puts back the player's own analysis, kept on the stick when a copy replaced it."
                          : "Marks the tracks the player has analysed for it to analyse again; the player's own "
                            "analysis is kept on the stick first.");
    local::StickKeptEngineAnalysisStore store(root);
    Counts preview;
    try {
        // m.db from a copy when a read of the stick's own would write
        // beside it (#110); audio and overview files from the stick.
        const seabass::infrastructure::StickDatabaseRead read =
            seabass::infrastructure::StickDatabaseRead::engine(enginePath);
        seabass::infrastructure::engine::LibdjinteropEngineCueWriter checker(read.rootUtf8());
        checker.setAudioRoot(enginePath);
        checker.setOverviewFileRoot(enginePath);
        checker.setKeptAnalysisStore(&store);
        preview = runAll(checker, true);
    } catch (const std::exception &e) {
        Console::error(e.what());
        return 1;
    }
    print("copy-beatgrids " + what + " preview", preview, true);
    const int previewFailed = restore ? preview.restore.failed : preview.mark.failed;
    if (dryRun) {
        Console::info("");
        Console::info("--dry-run: no changes made.");
        return previewFailed > 0 ? 1 : 0;
    }
    const int toDo = restore ? preview.restore.wouldRestore + preview.restore.alreadyEngines : preview.mark.wouldMark;
    if (toDo == 0) {
        Console::info("");
        Console::info("nothing would be changed: no changes made.");
        return previewFailed > 0 ? 1 : 0;
    }
    if (!autoMode
        && !Console::confirm(std::string(restore ? "\nPut Engine's analysis back for the "
                                                 : "\nMark for the player's analysis the ")
                             + std::to_string(toDo) + " track(s)"
                             + (!restore && preview.mark.editedIncluded > 0
                                    ? ", " + std::to_string(preview.mark.editedIncluded)
                                          + " of them with a beat grid locked, moved or unreadable"
                                          + (preview.mark.seabassGridNotKept > 0
                                                 ? " (" + std::to_string(preview.mark.seabassGridNotKept)
                                                       + " with one Seabass wrote, which is not kept)"
                                                 : std::string())
                                          + (preview.mark.unreadableNotKept > 0
                                                 ? " (" + std::to_string(preview.mark.unreadableNotKept)
                                                       + " that cannot be read, which is not kept)"
                                                 : std::string())
                                    : std::string())
                             + "?")) {
        Console::info("skipped: no changes made.");
        return 0;
    }
    if (refuseIfLockedByGui(enginePath, force)) {
        return 1;
    }

    Counts result;
    std::string putBackSaid;
    try {
        seabass::infrastructure::backup::FilesystemBackupStore backupStore(
            seabass::pathToUtf8(paths::stickBackupsDir(root)), seabass::pathToUtf8(root));
        seabass::infrastructure::logging::FileOperationLog log(seabass::pathToUtf8(paths::stickOperationLog(root)), seabass::pathToUtf8(root));
        backupStore.holdRootAsGiven();  // the root the user named on the command line (#308)
        log.holdRootAsGiven();
        const auto rootHeld = seabass::infrastructure::paths::folderIdentityOf(root);
        requireLibraryFolderThere(enginePath, engineAtRead);
        auto stickLocks = seabass::infrastructure::backup::acquireStickLocks(
            {seabass::infrastructure::backup::backupDirForCatalogPath(enginePath)});
        // Should the run's backup record turn out to end in a torn append
        // when coverLate() adds to it, the stick's log says so.
        backupStore.setArchiveRepairLog([&log](const std::string &note) { log.record("copy-beatgrids: " + note); });

        // What the run may change, backed up once before its first byte:
        // m.db, the overview files the check named and the ledger, which
        // gets a line for each track. What is not there is noted absent, so
        // that restoring the backup takes away what the run made. A kept
        // entry, or another file, is added to the same backup before it is
        // first changed (coverLate() below): only the entries the run
        // touches, not every ticked track's.
        seabass::cli::UndoableWrite guard(backupStore, log, stickRoot, "copy-beatgrids", force, putBackSaid);
        std::vector<std::string> files{engineDbFile};
        for (const std::string &relative : preview.restore.overviewFiles) {
            files.push_back(overviewFileOf(relative));
        }
        files.insert(files.end(), static_cast<std::size_t>(toDo), seabass::pathToUtf8(paths::stickBeatGridLedger(root)));
        Console::info("backed up Engine to " + guard.begin(files).path);
        seabass::infrastructure::engine::LibdjinteropEngineCueWriter writer(enginePath);
        writer.setKeptAnalysisStore(&store);
        store.setBeforeChange([&guard](const std::string &file) { guard.coverLate(file); });
        writer.setOverviewFileSink([&](const std::string &relative, const std::string &bytes) {
            const std::string file = overviewFileOf(relative);
            guard.coverLate(file);
            makeOverviewFolder(file, root, rootHeld);
            if (!seabass::infrastructure::writeFileDurablyAtomic(file, bytes)) {
                throw std::runtime_error("could not write the overview file " + file);
            }
        });
        writer.setOverviewFileRemover([&](const std::string &relative) {
            const std::string file = overviewFileOf(relative);
            guard.coverLate(file);
            std::string failure;
            if (!seabass::infrastructure::removeEntry(seabass::pathFromUtf8(file), failure)) {
                throw std::runtime_error("could not remove the overview file " + file + ": " + failure);
            }
        });

        result = runAll(writer, false);
        requireNoNewFailures(restore ? result.restore.failures : result.mark.failures,
                             restore ? preview.restore.failures : preview.mark.failures);
        const auto &drop = restore ? result.restore.ledgerKeysToDrop : result.mark.ledgerKeysToDrop;
        local::BeatGridLedger next = ledger;
        for (const std::string &key : drop) {
            next.erase(key);
        }
        if (next != ledger || (!ledgerError.empty() && !drop.empty())) {
            std::string error;
            if (!local::writeBeatGridLedger(root, next, &error)) {
                throw std::runtime_error("the record of the beat grids Seabass wrote could not be changed: " + error);
            }
        }
        guard.done();
        requireStickTookAll(putBackSaid);
        if (restore && (result.restore.restored + result.restore.alreadyEngines) > 0) {
            log.record("copy-beatgrids: put Engine's own analysis back for "
                       + std::to_string(result.restore.restored + result.restore.alreadyEngines) + " track(s)");
        }
        if (!restore && result.mark.marked > 0) {
            log.record("copy-beatgrids: marked " + std::to_string(result.mark.marked)
                       + " track(s) for the player's analysis");
        }
    } catch (const std::exception &e) {
        return failedWrite(e, putBackSaid);
    }
    print("copy-beatgrids " + what + " summary", result, false);
    const int failed = restore ? result.restore.failed : result.mark.failed;
    return failed > 0 ? 1 : 0;
}

// "copy-beatgrids": rekordbox's beat grid onto the matching Engine rows
// of one stick, into each row's adjusted grid (Engine's own analysis, the
// default grid, stays). The same two phases as sync: plan and print, then
// confirm before writing. Rows the player has not analysed, rows whose
// grid is locked and rows whose grid was moved on the player are left
// alone unless told otherwise; a grid Seabass wrote itself on an earlier
// run is recognised by the ledger on the stick (Seabass/beat-grids.tsv)
// and is not taken for an edit on the player.
//
// With --waveforms (an experiment) the whole analysis goes through
// importAnalysis(): rekordbox's waveform goes where the player drew none
// (over the player's with --overwrite-player-waveforms), and a row
// the player has not analysed is completed when everything it needs is
// there, so the player need not analyse it.
int runCopyBeatGridsCommand(const std::optional<std::string> &rekordboxPathArg,
                            const std::optional<std::string> &enginePathArg, bool autoMode, bool dryRun, bool force,
                            seabass::application::UnanalysedRowGrid unanalysed, bool overwriteEngineEdits,
                            const std::optional<std::string> &trackFilter, const AnalysisImportArgs &analysisArgs)
{
    namespace app = seabass::application;
    namespace paths = seabass::infrastructure::paths;
    bool wantRekordbox = true;
    bool wantEngine = true;
    auto resolved = resolveLibraryPaths(wantRekordbox, wantEngine, rekordboxPathArg, enginePathArg);
    if (!resolved.ok || !resolved.rekordboxPath || !resolved.enginePath) {
        Console::error("copy-beatgrids needs a rekordbox export and an Engine library on one stick");
        return 1;
    }
    const std::string &rekordboxPath = *resolved.rekordboxPath;
    const std::string &enginePath = *resolved.enginePath;
    // The ledger and the backups live on one stick, and a track is keyed
    // by its path from that stick's root: two sticks have no such root.
    const std::string stickRoot = paths::normalStickRootForCatalogPath(rekordboxPath);
    if (stickRoot != paths::normalStickRootForCatalogPath(enginePath)) {
        Console::error("copy-beatgrids needs the rekordbox export and the Engine library on one stick, got "
                       + stickRoot + " and " + paths::normalStickRootForCatalogPath(enginePath));
        return 1;
    }
    const bool waveforms = analysisArgs.waveforms;

    std::vector<Track> rekordboxTracks;
    std::vector<Track> engineTracks;
    const std::string engineDbFile = seabass::pathToUtf8(seabass::pathFromUtf8(enginePath) / "Database2" / "m.db");
    // Before the reading: a stick exchanged while it is read is another one, too (#626).
    const auto engineAtRead = libraryAtRead(enginePath);
    try {
        rekordboxTracks = scanPath(std::make_unique<seabass::infrastructure::rekordbox::KaitaiRekordboxReader>(rekordboxPath),
                                   rekordboxPath);
        engineTracks = scanEnginePath(enginePath);
    } catch (const std::exception &e) {
        Console::error(e.what());
        return 1;
    }
    // Streaming tracks (TIDAL) have no file on the stick, as in sync.
    const auto streaming = std::remove_if(engineTracks.begin(), engineTracks.end(),
                                          [](const Track &t) { return !t.streamingSource.empty(); });
    const auto streamingCount = static_cast<std::size_t>(std::distance(streaming, engineTracks.end()));
    engineTracks.erase(streaming, engineTracks.end());

    app::BeatGridCopyPlan plan =
        app::planBeatGridCopy(rekordboxTracks, engineTracks, stickRoot, &app::SyncLibraries::stickFiles());
    const std::size_t matched = plan.items.size();
    const int filteredOut = trackFilter ? app::keepBeatGridItemsMatching(plan, *trackFilter) : 0;

    // --playlist: the rekordbox tracks of the playlists named. A name no
    // playlist has is an error, not an empty selection: a typo would
    // otherwise read as "nothing to do".
    int playlistLeftOut = 0;
    if (!analysisArgs.playlists.empty()) {
        std::set<std::string> ids;
        for (const std::string &name : analysisArgs.playlists) {
            bool found = false;
            for (const Track &track : rekordboxTracks) {
                for (const auto &membership : track.playlists) {
                    if (app::playlistNamed(membership, name)) {
                        ids.insert(track.sourceId);
                        found = true;
                    }
                }
            }
            if (!found) {
                Console::error("no rekordbox playlist named \"" + name + "\" holds a track");
                return 1;
            }
        }
        playlistLeftOut = app::keepBeatGridItemsWithIds(plan, ids);
    }

    Console::info("");
    Console::heading("copy-beatgrids analysis");
    Console::info("  rekordbox tracks:  " + std::to_string(rekordboxTracks.size()));
    Console::info("  engine tracks:     " + std::to_string(engineTracks.size())
                  + (streamingCount > 0 ? " (" + std::to_string(streamingCount) + " streaming, left out)" : ""));
    Console::info("  matched tracks:    " + std::to_string(matched));
    Console::info("  rekordbox only:    " + std::to_string(plan.rekordboxOnly));
    if (plan.ambiguous > 0) {
        Console::info("  left out:          " + std::to_string(plan.ambiguous)
                      + " (more than one rekordbox track for one Engine track or file)");
    }
    if (trackFilter) {
        Console::info("  --track \"" + *trackFilter + "\": " + std::to_string(matched - filteredOut) + " matched track(s) kept, "
                      + std::to_string(filteredOut) + " left out");
    }
    if (!analysisArgs.playlists.empty()) {
        Console::info("  --playlist: " + std::to_string(plan.items.size()) + " track(s) kept, "
                      + std::to_string(playlistLeftOut) + " left out");
    }

    std::string ledgerError;
    const seabass::infrastructure::local::BeatGridLedger ledger =
        seabass::infrastructure::local::readBeatGridLedger(seabass::pathFromUtf8(stickRoot), &ledgerError);
    if (!ledgerError.empty()) {
        Console::warn("the record of the beat grids Seabass wrote cannot be used: " + ledgerError);
        Console::warn("every grid Seabass wrote before is taken for one set on the player, and left alone.");
    }

    if (matched == 0) {
        Console::info("  nothing to copy: no rekordbox track has an Engine track to copy its beat grid to.");
        return 0;
    }
    if (plan.items.empty()) {
        if (trackFilter && static_cast<std::size_t>(filteredOut) == matched) {
            Console::info("  nothing to copy: no matched track has \"" + *trackFilter
                          + "\" in its title or its \"artist - title\".");
        } else {
            Console::info("  nothing to copy: no matched track is in the playlist(s) named.");
        }
        return 0;
    }
    if (analysisArgs.restoreEngineAnalysis || analysisArgs.letPlayerAnalyse) {
        return runEngineAnalysisWayBack(plan, stickRoot, enginePath, engineAtRead, analysisArgs.restoreEngineAnalysis, dryRun, autoMode,
                                        force, overwriteEngineEdits, ledger, ledgerError);
    }
    Console::info("");
    Console::info("Copies rekordbox's beat grid into the grid the player plays by; Engine's own analysis is kept.");
    if (waveforms) {
        Console::info(std::string("  waveforms: rekordbox's where the player has drawn none (an experiment); "
                                  "waveforms the player drew: ")
                      + (analysisArgs.overwritePlayerWaveforms ? "written over" : "left alone"));
        Console::info("  tracks the player has not analysed: completed from rekordbox's analysis where it has all of it"
                      " (an experiment)");
        if (analysisArgs.skipOverviewFile) {
            Console::info("  overview files: left out (for testing on hardware)");
        }
        if (analysisArgs.zeroLoudness) {
            Console::info("  loudness of completed tracks: written as zero (for testing on hardware)");
        }
    } else {
        Console::info(std::string("  tracks the player has not analysed: ")
                      + (unanalysed == app::UnanalysedRowGrid::Skip
                             ? "left alone"
                             : unanalysed == app::UnanalysedRowGrid::Fill ? "given the grid (for testing on hardware)"
                                                                          : "given the grid, locked (for testing on hardware)"));
    }
    Console::info(std::string("  grids locked or moved on the player: ")
                  + (overwriteEngineEdits ? "written over" : "left alone"));

    // What the check and the copy both read: rekordbox's grid for a row,
    // and the file's rate and length for a row the player has not
    // analysed. The rates are probed into memory only: as in
    // scanEnginePath, the stick's metadata cache is the app's to keep.
    // Which analysis file is a track's, from one pass over export.pdb rather
    // than one per track.
    std::optional<seabass::infrastructure::rekordbox::AnlzPathIndex> anlzIndex;
    try {
        anlzIndex.emplace(rekordboxPath);
    } catch (const std::exception &) {
        // Each track then finds its file the slow way.
    }
    const app::BeatGridSource source = [&](const app::BeatGridCopyItem &item) {
        return seabass::infrastructure::rekordbox::readTrackAnalysis(rekordboxPath, item.rekordboxTrackId, nullptr,
                                                                     anlzIndex ? &*anlzIndex : nullptr)
            .beats;
    };
#ifdef SEABASS_HAVE_TAGLIB
    seabass::infrastructure::audio::TagLibMetadataProbe probe;
#else
    seabass::application::NullTrackMetadataProbe probe;
#endif
    seabass::infrastructure::local::CachedSampleRates rates(stickRoot, probe);
    const app::BeatGridFileFactsSource facts = [&rates](const app::BeatGridCopyItem &item) {
        app::BeatGridFileFacts f;
        if (!item.filePath.empty()) {
            f.sampleRateHz = rates.rateOf(item.filePath);
        }
        if (item.durationMs > 0.0) {
            f.durationMs = item.durationMs;
        }
        return f;
    };
    // The whole analysis, with --waveforms, as the page reads it: the key as
    // rekordbox spells it (a note name, or Camelot), in Engine's numbering.
    const app::AnalysisSource analysisSource = [&](const app::BeatGridCopyItem &item) {
        return seabass::infrastructure::local::rekordboxAnalysisOf(rekordboxPath, item,
                                                                   anlzIndex ? &*anlzIndex : nullptr);
    };
    const app::AnalysisFileFactsSource analysisFacts = [&rates](const app::BeatGridCopyItem &item) {
        return seabass::infrastructure::local::analysisFileFactsOf(item, rates);
    };
    // Where the player's own analysis of a row is kept before a copy
    // replaces it; the check only reads it.
    seabass::infrastructure::local::StickKeptEngineAnalysisStore keptStore(seabass::pathFromUtf8(stickRoot));
    app::BeatGridCopyOptions options;
    options.unanalysed = unanalysed;
    options.overwriteEngineEdits = overwriteEngineEdits;

    // One run of either kind, its grid half in `grids` either way.
    const auto runAll = [&](seabass::infrastructure::engine::LibdjinteropEngineCueWriter &writer, bool previewOnly) {
        seabass::cli::TerminalProgressReporter progress;
        app::AnalysisCopyResult r;
        if (waveforms) {
            app::AnalysisCopyOptions o;
            o.overwriteEngineEdits = overwriteEngineEdits;
            o.overwritePlayerWaveforms = analysisArgs.overwritePlayerWaveforms;
            o.previewOnly = previewOnly;
            o.keepGridsUnderCues = true;
            o.skipOverviewFile = analysisArgs.skipOverviewFile;
            o.zeroLoudness = analysisArgs.zeroLoudness;
            r = app::copyRekordboxAnalysis(plan, analysisSource, writer, ledger, o, analysisFacts,
                                           app::CancellationToken::none(), progress);
        } else {
            options.previewOnly = previewOnly;
            r.grids = app::copyBeatGrids(plan, source, writer, ledger, options, facts, app::CancellationToken::none(),
                                         progress);
        }
        return r;
    };

    const auto printOutcomes = [&](const std::string &heading, const app::AnalysisCopyResult &all, bool preview) {
        const app::BeatGridCopyResult &r = all.grids;
        for (const auto &failure : r.failures) {
            Console::warn("  \"" + failure.item.title + "\" (Engine id " + failure.item.engineTrackId
                          + "): " + failure.message);
        }
        Console::info("");
        Console::heading(heading);
        const auto line = [](const std::string &what, int count, bool always = false) {
            if (count > 0 || always) {
                Console::info("  " + what + std::string(what.size() < 32 ? 32 - what.size() : 1, ' ')
                              + std::to_string(count));
            }
        };
        if (preview) {
            line("would be written:", r.wouldWrite, true);
        } else {
            line("written:", r.written, true);
        }
        line("already the same:", r.alreadySame);
        line("no rekordbox beat grid:", r.noRekordboxGrid);
        line("not analysed by the player yet:", r.notAnalysed);
        line("marked analysed by Engine with nothing stored, left as it is:", r.analysedNothingStored);
        line("locked on Engine:", r.lockedOnEngine);
        line("edited on Engine:", r.editedOnEngine);
        line("no sample rate for the file:", r.noSampleRate);
        line("Engine library too old:", r.unsupportedLibrary);
        line("Engine's analysis cannot be kept:", r.cannotKeep);
        line("analysed or not cannot be read:", r.rowUnreadable);
        line("left out, cues off its beats:", static_cast<int>(r.cuesOffBeat.size()));
        line("left out, cues not comparable:", static_cast<int>(r.cuesNotCompared.size()));
        line("failed:", r.failed);
        line("not reached:", r.notReached);
        line("total:", r.total(), true);
        const auto keptGrids = [](const std::vector<app::BeatGridCopyItem> &items, const std::string &why,
                                  const std::string &next = {}) {
            if (items.empty()) {
                return;
            }
            std::string message = why;
            for (const app::BeatGridCopyItem &item : items) {
                message += "\n    \"" + item.title + "\" (Engine id " + item.engineTrackId + ")";
            }
            if (!next.empty()) {
                message += "\n" + next;
            }
            Console::info("");
            Console::warn(message);
        };
        std::string syncFirst;
        if (r.cueSyncHelps > 0) {
            if (r.cueSyncHelps < static_cast<int>(r.cuesOffBeat.size())) {
                syncFirst = "For " + std::to_string(r.cueSyncHelps) + " of them, if";
            } else {
                syncFirst = "If";
            }
            syncFirst += " rekordbox's cue points are the right ones, sync the cue points first, then copy the beat "
                         "grid again.";
        }
        keptGrids(r.cuesOffBeat,
                  "Beat grid left out, as Engine's cue points would be off its beats. Engine keeps its beat grid for:",
                  syncFirst);
        keptGrids(r.cuesNotCompared,
                  "Beat grid left out, as it could not be compared with Engine's at its cue points. Engine keeps its "
                  "beat grid for:");
        if (trackFilter) {
            line("left out by --track:", filteredOut, true);
        }
        if (!analysisArgs.playlists.empty()) {
            line("left out by --playlist:", playlistLeftOut, true);
        }
        if (waveforms) {
            const app::WaveformCopyCounts &w = all.waveforms;
            if (preview) {
                line("waveforms that would be written:", w.wouldWrite, true);
            } else {
                line("waveforms written:", w.written, true);
            }
            line("waveforms already the same:", w.alreadySame);
            line("no rekordbox waveform:", w.noRekordboxWaveform);
            line("waveform, track not completed:", w.notAnalysed);
            line("no length for the file:", w.noSampleCount);
            line("waveform, Engine too old:", w.unsupportedLibrary);
            line("waveform, cannot be kept:", w.cannotKeep);
            line("waveform, row unreadable:", w.rowUnreadable);
            line("player's waveform, left alone:", w.playersWaveform);
            line("waveforms failed:", w.failed);
            line("waveforms not reached:", w.notReached);
            line("waveforms total:", w.total(), true);
            if (preview) {
                line("rows that would be completed:", all.wouldCompleteRows, true);
            } else {
                line("rows completed:", all.completedRows, true);
                line("Engine's own analysis kept:", all.keptEngineAnalyses);
            }
        }
        if (r.cannotKeep > 0 || all.waveforms.cannotKeep > 0) {
            Console::info("  An analysis that cannot be kept on the stick first is not replaced: the file is not on this "
                          "stick, what was");
            Console::info("  kept of it before cannot be read, or the beat grid moved on the player does not fit what was "
                          "kept.");
            Console::info("  To see which it is, and what to do, run copy-beatgrids --let-player-analyse "
                          "--overwrite-engine-edits --dry-run.");
        }
        if (r.barBreaks > 0) {
            Console::info("  " + std::to_string(r.barBreaks)
                          + " place(s) where rekordbox restarts the bar count: Engine counts bars in fours from the"
                            " first downbeat, so the bars after them are numbered from there.");
        }
        if (r.notRecorded > 0) {
            Console::warn("  " + std::to_string(r.notRecorded)
                          + " grid(s) not recorded (the file is not under the stick root): the next run leaves them"
                            " alone.");
        }
    };

    // The check: every row through the writer as the copy would take it,
    // with nothing written (previewOnly). It takes no stick lock and
    // writes no backup, ledger or log line, so the dry run and the
    // question before a copy name what the copy would actually do.
    app::AnalysisCopyResult preview;
    try {
        // m.db from a copy when a read of the stick's own would write
        // beside it (#110); audio and overview files from the stick.
        const seabass::infrastructure::StickDatabaseRead read =
            seabass::infrastructure::StickDatabaseRead::engine(enginePath);
        seabass::infrastructure::engine::LibdjinteropEngineCueWriter checker(read.rootUtf8());
        checker.setAudioRoot(enginePath);
        checker.setOverviewFileRoot(enginePath);
        checker.setKeptAnalysisStore(&keptStore);
        preview = runAll(checker, true);
    } catch (const std::exception &e) {
        Console::error(e.what());
        return 1;
    }
    printOutcomes("copy-beatgrids preview", preview, true);

    if (dryRun) {
        Console::info("");
        Console::info("--dry-run: no changes made.");
        return preview.grids.failed > 0 ? 1 : 0;
    }
    // Rows with anything to write: the grid alone, or either part.
    const int rowsToWrite = waveforms ? preview.rowsWouldWrite : preview.grids.wouldWrite;
    if (rowsToWrite == 0) {
        Console::info("");
        Console::info("nothing would be written: no changes made.");
        return preview.grids.failed > 0 ? 1 : 0;
    }

    const bool apply = autoMode
                       || Console::confirm(std::string(waveforms ? "\nCopy rekordbox's analysis to the "
                                                                 : "\nCopy rekordbox's beat grid to the ")
                                           + std::to_string(rowsToWrite) + " track(s) that would be written?");
    if (!apply) {
        Console::info("skipped: no changes made.");
        return 0;
    }
    if (refuseIfLockedByGui(enginePath, force)) {
        return 1;
    }

    app::AnalysisCopyResult result;
    std::string putBackSaid;
    try {
        seabass::infrastructure::backup::FilesystemBackupStore backupStore(
            seabass::pathToUtf8(paths::stickBackupsDir(seabass::pathFromUtf8(stickRoot))), stickRoot);
        seabass::infrastructure::logging::FileOperationLog log(
            seabass::pathToUtf8(paths::stickOperationLog(seabass::pathFromUtf8(stickRoot))), stickRoot);
        backupStore.holdRootAsGiven();  // the root the user named on the command line (#308)
        log.holdRootAsGiven();
        const auto rootHeld = seabass::infrastructure::paths::folderIdentityOf(seabass::pathFromUtf8(stickRoot));
        requireLibraryFolderThere(enginePath, engineAtRead);
        auto stickLocks = seabass::infrastructure::backup::acquireStickLocks(
            {seabass::infrastructure::backup::backupDirForCatalogPath(enginePath)});
        // Should the run's backup record turn out to end in a torn append
        // when coverLate() adds to it, the stick's log says so.
        backupStore.setArchiveRepairLog([&log](const std::string &note) { log.record("copy-beatgrids: " + note); });

        const auto overviewFileOf = [&enginePath](const std::string &relative) {
            return seabass::pathToUtf8(seabass::pathFromUtf8(enginePath) / seabass::pathFromUtf8(relative));
        };
        // Backed up before the first byte changes: m.db, the overview files
        // the check found would be written, and the ledger, which gets a
        // line for each row. One that is not there yet is noted absent, so
        // that restoring the backup takes it away again.
        seabass::cli::UndoableWrite guard(backupStore, log, stickRoot, "copy-beatgrids", force, putBackSaid);
        std::vector<std::string> files{engineDbFile};
        for (const std::string &relative : preview.overviewFiles) {
            files.push_back(overviewFileOf(relative));
        }
        files.insert(files.end(), static_cast<std::size_t>(rowsToWrite),
                     seabass::pathToUtf8(paths::stickBeatGridLedger(seabass::pathFromUtf8(stickRoot))));
        Console::info("backed up Engine to " + guard.begin(files).path);

        // The writer as sync builds it: the rows' files resolve against
        // the library folder and their lead-in is read from the file, so
        // a grid moves onto Engine's timeline by the shift its cues get.
        seabass::infrastructure::engine::LibdjinteropEngineCueWriter writer(enginePath);
        // The player's own analysis of a row, kept before the row changes,
        // goes into the same backup first, or is noted absent there; one
        // that cannot be looked at is not changed.
        writer.setKeptAnalysisStore(&keptStore);
        keptStore.setBeforeChange([&guard](const std::string &file) { guard.coverLate(file); });
        // Each overview file durably, as the writer would itself; one the
        // check did not foresee is covered first.
        writer.setOverviewFileSink([&](const std::string &relative, const std::string &bytes) {
            const std::string file = overviewFileOf(relative);
            guard.coverLate(file);
            makeOverviewFolder(file, seabass::pathFromUtf8(stickRoot), rootHeld);
            if (!seabass::infrastructure::writeFileDurablyAtomic(file, bytes)) {
                throw std::runtime_error("could not write the overview file " + file);
            }
        });

        result = runAll(writer, false);
        requireNoNewFailures(result.grids.failures, preview.grids.failures);

        // What the ledger says from now on: what it said, with this run's
        // grids. Written only when that changes, so a run that changed no
        // grid leaves the stick as it was.
        seabass::infrastructure::local::BeatGridLedger next = ledger;
        for (const auto &[key, fingerprint] : result.grids.ledgerEntries) {
            next[key] = fingerprint;
        }
        if (next != ledger || (!ledgerError.empty() && !next.empty())) {
            std::string error;
            if (!seabass::infrastructure::local::writeBeatGridLedger(seabass::pathFromUtf8(stickRoot), next, &error)) {
                // Without it the next copy would take these grids for ones
                // set on the player, and leave them.
                throw std::runtime_error("the record of the beat grids written could not be made: " + error);
            }
        }
        guard.done();
        requireStickTookAll(putBackSaid);
        const app::BeatGridCopyResult &grids = result.grids;
        if (grids.written > 0) {
            log.record("copy-beatgrids: wrote " + std::to_string(grids.written) + " beat grid(s) from rekordbox to Engine, "
                       + std::to_string(grids.alreadySame) + " already the same, "
                       + std::to_string(grids.total() - grids.written - grids.alreadySame) + " left alone");
        }
        if (waveforms && (result.waveforms.written > 0 || result.completedRows > 0)) {
            log.record("copy-beatgrids: wrote " + std::to_string(result.waveforms.written)
                       + " waveform(s) from rekordbox to Engine and completed " + std::to_string(result.completedRows)
                       + " track(s) the player had not analysed or Engine had marked analysed with nothing stored, " + std::to_string(result.overviewFiles.size())
                       + " overview file(s) written");
        }
    } catch (const std::exception &e) {
        return failedWrite(e, putBackSaid);
    }

    printOutcomes("copy-beatgrids summary", result, false);
    return result.grids.failed > 0 ? 1 : 0;
}

// "anonymize": produces a de-identified, structurally-real copy of one
// or both libraries at --out DIR, for the maintainer's own committed
// test fixtures or for a user who wants to submit their library to help
// test against hardware/library shapes the maintainer doesn't have --
// see AnonymizeLibrary's own doc comment for exactly what's kept vs.
// replaced vs. removed. Never sends anything anywhere itself; only ever
// writes to DIR.
// "export-xml": the one door into rekordbox on a computer.
//
// Every other format here describes a USB stick, and rekordbox imports
// none of them into its own library. So a library assembled from sticks --
// with the Engine cues merged in, which is the entire point -- reaches the
// desktop as a collection XML or not at all.
//
// Read-only: it opens catalogs and writes one file, the one named by --out.
int runExportXmlCommand(bool wantRekordbox, bool wantEngine, const std::optional<std::string> &rekordboxPath,
                         const std::optional<std::string> &enginePath, const std::optional<std::string> &outFile,
                         const std::vector<std::string> &excludeExtensions,
                         const std::map<std::string, std::string> &pathPrefixMap, bool preferEngine,
                         bool keepJunkCues)
{
    if (!outFile) {
        Console::error("export-xml requires --out FILE");
        return 1;
    }

    auto resolved = resolveLibraryPaths(wantRekordbox, wantEngine, rekordboxPath, enginePath);
    if (!resolved.rekordboxPath && !resolved.enginePath) {
        return 1;
    }

    std::vector<Track> rekordboxRows;
    std::vector<Track> engineRows;
    try {
        if (resolved.rekordboxPath) {
            rekordboxRows = scanPath(
                std::make_unique<seabass::infrastructure::rekordbox::KaitaiRekordboxReader>(*resolved.rekordboxPath),
                *resolved.rekordboxPath);
        }
        if (resolved.enginePath) {
            std::string playlistsUnread;
            engineRows = scanEnginePath(*resolved.enginePath, &playlistsUnread);
            if (!playlistsUnread.empty()) {
                throw std::runtime_error(enginePlaylistsUnreadText(
                    playlistsUnread, "no XML was written: its playlists would have been missing from it"));
            }
        }
    } catch (const std::exception &e) {
        Console::error(e.what());
        return 1;
    }

    // Catalog order is not cosmetic: where two catalogs claim the same hot
    // cue slot at different positions, the first one listed wins it and
    // the other position is dropped. A DJ who cues on Denon gear wants
    // --prefer engine.
    std::vector<Track> rows;
    rows.reserve(rekordboxRows.size() + engineRows.size());
    if (preferEngine) {
        rows.insert(rows.end(), engineRows.begin(), engineRows.end());
        rows.insert(rows.end(), rekordboxRows.begin(), rekordboxRows.end());
    } else {
        rows.insert(rows.end(), rekordboxRows.begin(), rekordboxRows.end());
        rows.insert(rows.end(), engineRows.begin(), engineRows.end());
    }

    seabass::application::ExportRekordboxXmlOptions options;
    options.excludeExtensions = excludeExtensions;
    options.pathPrefixMap = pathPrefixMap;
    options.dropJunkMemoryCues = !keepJunkCues;
    options.reportUnresolved = true;

    seabass::application::ExportRekordboxXml useCase;
    const auto result = useCase.execute(rows, options);

    std::ofstream out(seabass::pathFromUtf8(*outFile), std::ios::binary);
    if (!out) {
        Console::error("could not open " + *outFile + " for writing");
        return 1;
    }
    out << result.xml;
    out.close();
    if (!out) {
        Console::error("could not write " + *outFile);
        return 1;
    }

    Console::info("");
    Console::heading("rekordbox XML written to " + *outFile);
    Console::info("  tracks:    " + std::to_string(result.tracksWritten) + " (from " + std::to_string(rows.size()) +
                   " catalog row(s))");
    Console::info("  playlists: " + std::to_string(result.playlistsWritten));
    Console::info("  cues:      " + std::to_string(result.cuesWritten) + ", of which " +
                   std::to_string(result.cuesFromOtherCatalogs) + " were not in rekordbox's own catalog");
    if (result.junkMemoryCuesDropped > 0) {
        Console::info("  dropped:   " + std::to_string(result.junkMemoryCuesDropped) +
                       " junk memory cue(s) at 0:00");
    }
    if (result.tracksExcludedByExtension > 0) {
        Console::info("  excluded:  " + std::to_string(result.tracksExcludedByExtension) +
                       " track(s) by file extension");
    }
    if (result.tracksStreaming > 0) {
        Console::info("  skipped:   " + std::to_string(result.tracksStreaming) +
                       " streaming track(s): they have no local file");
    }
    if (result.tracksWithoutPath > 0) {
        Console::info("  skipped:   " + std::to_string(result.tracksWithoutPath) +
                       " track(s) whose file path no catalog resolved");
    }
    if (!result.conflicts.empty()) {
        Console::info("");
        Console::info(std::to_string(result.conflicts.size()) +
                       " cue(s) disagreed across catalogs; the first catalog listed won the slot:");
        size_t shown = 0;
        for (const auto &conflict : result.conflicts) {
            if (shown++ >= 20) {
                Console::info("  ... and " + std::to_string(result.conflicts.size() - shown + 1) + " more");
                break;
            }
            Console::info("  " + conflict.artist + " - " + conflict.title + " " + conflict.slot + ": " +
                           conflict.formatA + " @ " + std::to_string(static_cast<long long>(conflict.positionMsA)) +
                           "ms vs " + conflict.formatB + " @ " +
                           std::to_string(static_cast<long long>(conflict.positionMsB)) + "ms");
        }
    }
    Console::info("");
    Console::info("Import it in rekordbox: Preferences -> View -> Layout -> show \"rekordbox xml\",");
    Console::info("set the file there, then drag the playlists into your collection.");
    return 0;
}

int runAnonymizeCommand(bool wantRekordbox, bool wantEngine, const std::optional<std::string> &rekordboxPath,
                         const std::optional<std::string> &enginePath, const std::optional<std::string> &outDir,
                         bool slim, bool keepWaveforms, const std::string &hardware,
                         const std::string &notes)
{
    if (!outDir) {
        Console::error("anonymize requires --out DIR");
        return 1;
    }

    auto resolved = resolveLibraryPaths(wantRekordbox, wantEngine, rekordboxPath, enginePath);
    if (!resolved.rekordboxPath && !resolved.enginePath) {
        return 1;
    }

    AnonymizationOptions options;
    options.slimForTesting = slim;
    options.keepWaveforms = keepWaveforms;
    options.hardware = hardware;
    options.notes = notes;

    seabass::cli::TerminalProgressReporter progress;
    AnonymizeLibrary useCase;
    auto summary = useCase.execute(resolved.rekordboxPath, resolved.enginePath, *outDir, options, progress);

    if (!summary.outputError.empty()) {
        Console::error(summary.outputError);
    }
    if (summary.rekordboxAttempted && !summary.rekordboxError.empty()) {
        Console::error("rekordbox: " + summary.rekordboxError);
    }
    if (summary.engineAttempted && !summary.engineError.empty()) {
        Console::error("engine: " + summary.engineError);
    }
    if (const std::string refused = summary.refusalReason(); !refused.empty()) {
        Console::error(refused);
    }
    if (summary.verificationFailed) {
        // The export was built, checked against the promise its own
        // manifest makes, found to still hold real data, and thrown away.
        // Saying so plainly matters more than usual here: the whole point
        // of the check is that nobody ships a leaking export believing it
        // is clean.
        Console::error("");
        Console::error("This export still held real data, so it was NOT written.");
        // A folder that could not be removed is in outputError, said above.
        Console::error(std::string(summary.outputError.empty() ? "Nothing was left on disk. " : "")
                       + "Please report this with the detail below.");
        Console::error("");
        Console::error(summary.verificationReport);
        return 1;
    }
    if (!summary.succeeded()) {
        return 1;
    }

    Console::info("");
    Console::heading("Anonymized library written to " + summary.outputZipPath);
    if (summary.rekordboxAttempted) {
        std::string line = "  rekordbox: anonymized " + std::to_string(summary.rekordboxTracksAnonymized) + " track(s)";
        line += "; renamed " + std::to_string(summary.rekordboxArtistsRenamed) + " artist(s), " +
                std::to_string(summary.rekordboxPlaylistsRenamed) + " playlist(s)/folder(s)";
        Console::info(line);
    }
    if (summary.engineAttempted) {
        std::string line = "  engine: anonymized " + std::to_string(summary.engineTracksAnonymized) + " track(s)";
        line += "; renamed " + std::to_string(summary.enginePlaylistsRenamed) + " playlist(s)/folder(s)";
        Console::info(line);
    }
    Console::info("  " + humanSize(static_cast<std::uint64_t>(summary.finalZipBytes)) + " zipped, " +
                   std::to_string(summary.filesWritten) + " file(s) (" +
                   humanSize(static_cast<std::uint64_t>(summary.outputSizeBytes)) + " before compression)");
    Console::info("");
    Console::info("MANIFEST.txt (inside the zip) documents exactly what's included and excluded:");
    Console::info("");
    Console::info(summary.manifestText);
    Console::heading("Nothing has been sent anywhere");
    Console::info("This only wrote " + summary.outputZipPath +
                   ". Review its contents, then attach it to an");
    Console::info("email to sebas@kde.org if you'd like to help test against your hardware/library.");
    Console::info("This dataset may be published as part of the project's test suite. If there's");
    Console::info("anything in --hardware/--notes you'd rather not have published, leave it out and");
    Console::info("mention it directly in your email instead.");

    return 0;
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::infrastructure::logging::setWriterCommit(seabass::version::buildCommit());
#ifdef SEABASS_HAVE_QT_AUDIO
    // QtMultimediaDurationProbe runs a nested QEventLoop, which needs an
    // application object to exist. QCoreApplication specifically -- no
    // GUI, no QGuiApplication, no QPA platform plugin (verified headless
    // with DISPLAY and WAYLAND_DISPLAY unset), so this stays a console
    // program.
    QCoreApplication app(argc, argv);
#endif
    std::vector<std::string> args(argv + 1, argv + argc);

    bool verbose = false;
    bool help = false;
    bool autoMode = false;
    bool dryRun = false;
    bool clean = false;
    bool reset = false;
    bool force = false;
    bool wantRekordbox = false;
    bool wantEngine = false;
    bool needsCues = false;
    size_t keepCount = DefaultKeepBackups;
    size_t needsCuesLimit = DefaultNeedsCuesLimit;
    std::optional<std::string> rekordboxPath;
    std::optional<std::string> enginePath;
    std::optional<std::string> trackFilter;
    std::optional<std::string> outDir;
    std::vector<std::string> excludeExtensions;
    std::map<std::string, std::string> pathPrefixMap;
    bool preferEngine = false;
    bool keepJunkCues = false;
    bool slim = false;
    bool keepWaveforms = false;
    std::string hardware;
    std::string notes;
    std::vector<std::string> commands;
    bool yesReallyDestroy = false;
    std::string damageDevice;
    seabass::application::UnanalysedRowGrid unanalysed = seabass::application::UnanalysedRowGrid::Skip;
    bool unanalysedGiven = false;
    bool overwriteEngineEdits = false;
    AnalysisImportArgs analysisArgs;

    auto looksLikeFlag = [](const std::string &s) { return s.size() >= 2 && s[0] == '-' && s[1] == '-'; };

    for (size_t i = 0; i < args.size(); ++i) {
        const std::string &arg = args[i];
        if (arg == "--help" || arg == "-h") {
            help = true;
        } else if (arg == "--yes-really-destroy") {
            // Spelled out in full, and never inferred: damage-filesystem
            // refuses to look at a device without it. See issue #37.
            yesReallyDestroy = true;
        } else if (arg == "--verbose") {
            verbose = true;
        } else if (arg == "--auto") {
            autoMode = true;
        } else if (arg == "--force") {
            force = true;
        } else if (arg == "--dry-run") {
            dryRun = true;
        } else if (arg == "--clean") {
            clean = true;
        } else if (arg == "--reset") {
            reset = true;
        } else if (arg == "--keep") {
            if (i + 1 >= args.size()) {
                Console::error("--keep requires a number");
                return 1;
            }
            ++i;
            try {
                keepCount = std::stoul(args[i]);
            } catch (const std::exception &) {
                Console::error("--keep requires a number, got \"" + args[i] + "\"");
                return 1;
            }
        } else if (arg == "--track") {
            if (i + 1 >= args.size()) {
                Console::error("--track requires a name to search for");
                return 1;
            }
            trackFilter = args[++i];
        } else if (arg == "--needs-cues") {
            needsCues = true;
            if (i + 1 < args.size() && !looksLikeFlag(args[i + 1])) {
                try {
                    needsCuesLimit = std::stoul(args[i + 1]);
                    ++i;
                } catch (const std::exception &) {
                    // Not a number -- leave it for the next flag/command to consume.
                }
            }
        } else if (arg == "--rekordbox") {
            wantRekordbox = true;
            if (i + 1 < args.size() && !looksLikeFlag(args[i + 1])) {
                rekordboxPath = args[++i];
            }
        } else if (arg == "--engine") {
            wantEngine = true;
            if (i + 1 < args.size() && !looksLikeFlag(args[i + 1])) {
                enginePath = args[++i];
            }
        } else if (arg == "--out") {
            if (i + 1 >= args.size()) {
                Console::error("--out requires a directory");
                return 1;
            }
            outDir = args[++i];
        } else if (arg == "--exclude-ext") {
            if (i + 1 >= args.size()) {
                Console::error("--exclude-ext requires an extension, e.g. flac");
                return 1;
            }
            std::string ext = args[++i];
            if (!ext.empty() && ext.front() == '.') {
                ext.erase(ext.begin());
            }
            std::transform(ext.begin(), ext.end(), ext.begin(),
                            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            excludeExtensions.push_back(ext);
        } else if (arg == "--map") {
            if (i + 1 >= args.size()) {
                Console::error("--map requires FROM=TO");
                return 1;
            }
            const std::string mapping = args[++i];
            const auto equals = mapping.find('=');
            if (equals == std::string::npos || equals == 0 || equals + 1 >= mapping.size()) {
                Console::error("--map needs FROM=TO, got \"" + mapping + "\"");
                return 1;
            }
            pathPrefixMap[mapping.substr(0, equals)] = mapping.substr(equals + 1);
        } else if (arg == "--prefer") {
            if (i + 1 >= args.size()) {
                Console::error("--prefer requires rekordbox or engine");
                return 1;
            }
            const std::string which = args[++i];
            if (which == "engine") {
                preferEngine = true;
            } else if (which == "rekordbox") {
                preferEngine = false;
            } else {
                Console::error("--prefer takes rekordbox or engine, got \"" + which + "\"");
                return 1;
            }
        } else if (arg == "--unanalysed") {
            if (i + 1 >= args.size()) {
                Console::error("--unanalysed requires skip, fill or fill-lock");
                return 1;
            }
            const std::string which = args[++i];
            unanalysedGiven = true;
            if (which == "skip") {
                unanalysed = seabass::application::UnanalysedRowGrid::Skip;
            } else if (which == "fill") {
                unanalysed = seabass::application::UnanalysedRowGrid::Fill;
            } else if (which == "fill-lock") {
                unanalysed = seabass::application::UnanalysedRowGrid::FillAndLock;
            } else {
                Console::error("--unanalysed takes skip, fill or fill-lock, got \"" + which + "\"");
                return 1;
            }
        } else if (arg == "--overwrite-engine-edits") {
            overwriteEngineEdits = true;
        } else if (arg == "--waveforms") {
            analysisArgs.waveforms = true;
        } else if (arg == "--overwrite-player-waveforms") {
            analysisArgs.overwritePlayerWaveforms = true;
        } else if (arg == "--restore-engine-analysis") {
            analysisArgs.restoreEngineAnalysis = true;
        } else if (arg == "--let-player-analyse") {
            analysisArgs.letPlayerAnalyse = true;
        } else if (arg == "--no-overview-file") {
            analysisArgs.skipOverviewFile = true;
        } else if (arg == "--zero-loudness") {
            analysisArgs.zeroLoudness = true;
        } else if (arg == "--playlist") {
            if (i + 1 >= args.size()) {
                Console::error("--playlist requires a rekordbox playlist name");
                return 1;
            }
            analysisArgs.playlists.push_back(args[++i]);
        } else if (arg == "--keep-junk-cues") {
            keepJunkCues = true;
        } else if (arg == "--slim") {
            slim = true;
        } else if (arg == "--keep-waveforms") {
            keepWaveforms = true;
        } else if (arg == "--hardware") {
            if (i + 1 >= args.size()) {
                Console::error("--hardware requires a description");
                return 1;
            }
            hardware = args[++i];
        } else if (arg == "--notes") {
            if (i + 1 >= args.size()) {
                Console::error("--notes requires text");
                return 1;
            }
            notes = args[++i];
        } else if (looksLikeFlag(arg)) {
            Console::error("unknown option: " + arg);
            printUsage();
            return 1;
        } else {
            if (arg.rfind("/dev/", 0) == 0) {
                damageDevice = arg;
            } else {
                commands.push_back(arg);
            }
        }
    }

    Console::setVerbose(verbose);

    if (help || commands.empty()) {
        printUsage();
        return help ? 0 : 1;
    }
    if (commands.size() != 1 ||
        (commands[0] != "scan" && commands[0] != "backups" && commands[0] != "sync" && commands[0] != "anonymize" &&
         commands[0] != "sync-after-export" && commands[0] != "copy-beatgrids" &&
         commands[0] != "export-xml" && commands[0] != "digest" && commands[0] != "analysis-ledger"
         && commands[0] != "kept-analysis"
         && commands[0] != "damage-filesystem")) {
        Console::error("unknown command: " + commands[0]);
        printUsage();
        return 1;
    }

    if (commands[0] == "backups") {
        return runBackupsCommand(wantRekordbox, wantEngine, rekordboxPath, enginePath, clean, keepCount, force);
    }

    if (commands[0] == "kept-analysis") {
        return runKeptAnalysisCommand(wantRekordbox, wantEngine, rekordboxPath, enginePath);
    }

    if (commands[0] == "analysis-ledger") {
        return runAnalysisLedgerCommand(wantRekordbox, wantEngine, rekordboxPath, enginePath, reset, force);
    }

    if (commands[0] == "sync") {
        return runSyncCommand(wantRekordbox, wantEngine, rekordboxPath, enginePath, autoMode, dryRun, force);
    }

    if (commands[0] == "copy-beatgrids") {
        if (analysisArgs.waveforms && unanalysedGiven && unanalysed != seabass::application::UnanalysedRowGrid::Skip) {
            Console::error("--waveforms completes the tracks the player has not analysed itself; it does not go with"
                           " --unanalysed fill or fill-lock");
            return 1;
        }
        if (analysisArgs.restoreEngineAnalysis && analysisArgs.letPlayerAnalyse) {
            Console::error("--restore-engine-analysis and --let-player-analyse are two different ways back: one at a"
                           " time");
            return 1;
        }
        if ((analysisArgs.restoreEngineAnalysis || analysisArgs.letPlayerAnalyse)
            && (analysisArgs.waveforms || unanalysedGiven)) {
            Console::error("--restore-engine-analysis and --let-player-analyse copy nothing: they do not go with"
                           " --waveforms or --unanalysed");
            return 1;
        }
        if (!analysisArgs.waveforms && (analysisArgs.skipOverviewFile || analysisArgs.zeroLoudness)) {
            Console::error("--no-overview-file and --zero-loudness only go with --waveforms");
            return 1;
        }
        if (!analysisArgs.waveforms && analysisArgs.overwritePlayerWaveforms) {
            Console::error("--overwrite-player-waveforms only goes with --waveforms");
            return 1;
        }
        return runCopyBeatGridsCommand(rekordboxPath, enginePath, autoMode, dryRun, force, unanalysed,
                                       overwriteEngineEdits, trackFilter, analysisArgs);
    }

    if (commands[0] == "sync-after-export") {
        return runSyncAfterExportCommand(rekordboxPath, enginePath);
    }

    if (commands[0] == "export-xml") {
        return runExportXmlCommand(wantRekordbox, wantEngine, rekordboxPath, enginePath, outDir, excludeExtensions,
                                    pathPrefixMap, preferEngine, keepJunkCues);
    }

    if (commands[0] == "damage-filesystem") {
        // Deliberately absent from printUsage(): this exists for the
        // release rig and for reproducing a bug report, and a person
        // reading --help has no business finding it. See issue #37 and
        // cli/damage_filesystem.hpp for what it refuses to do.
        return seabass::cli::runDamageFilesystemCommand(damageDevice, yesReallyDestroy);
    }

    if (commands[0] == "digest") {
        return runDigestCommand(wantRekordbox, wantEngine, rekordboxPath, enginePath);
    }

    if (commands[0] == "anonymize") {
        return runAnonymizeCommand(wantRekordbox, wantEngine, rekordboxPath, enginePath, outDir, slim,
                                    keepWaveforms, hardware, notes);
    }

    // commands[0] == "scan". Every detected stick carrying a requested
    // format gets scanned -- reading is never destructive, so unlike
    // "backups" there's no reason to force picking just one when several
    // sticks are plugged in.
    bool ok = true;
    auto scanTargets = resolveScanTargets(wantRekordbox, wantEngine, rekordboxPath, enginePath, ok);
    ReportOptions reportOptions{.trackFilter = trackFilter, .needsCues = needsCues, .needsCuesLimit = needsCuesLimit};
    std::string putBackSaid;
    const auto rootOf = [](const std::string &libraryPath) {
        return seabass::pathToUtf8(seabass::pathFromUtf8(libraryPath).parent_path());
    };
    std::set<std::string> roots;
    for (const auto *targets : {&scanTargets.rekordboxTargets, &scanTargets.engineTargets}) {
        for (const auto &target : *targets) {
            roots.insert(seabass::application::normalizedPathKey(rootOf(target.path)));
        }
    }
    const auto placeOf = [&](const std::string &library, const std::string &libraryPath) {
        return seabass::cli::WrittenPlace{.library = library,
                                          .stick = roots.size() > 1 ? rootOf(libraryPath) : std::string()};
    };
    // Where the copies have their cues. Each library is written and kept by
    // itself: what fails after it does not take it back.
    std::vector<std::string> finished;
    // Names the library only once another one is finished.
    const auto placeNext = [&](const std::string &library, const std::string &libraryPath) {
        return placeOf(finished.empty() ? std::string() : library, libraryPath);
    };
    try {
        bool multipleRekordbox = scanTargets.rekordboxTargets.size() > 1;
        for (const auto &target : scanTargets.rekordboxTargets) {
            std::string heading = multipleRekordbox ? "rekordbox (" + target.label + ")" : "rekordbox";
            // Before the reading: a stick exchanged while it is read is another one, too (#626).
            const auto atRead = libraryAtRead(target.path);
            auto tracks = scanPath(
                std::make_unique<seabass::infrastructure::rekordbox::KaitaiRekordboxReader>(target.path),
                target.path);
            printReport(heading, tracks, reportOptions);
            if (refuseIfLockedByGui(target.path, force)) {
                continue;  // the report is out; only the consolidation offer is skipped
            }
            const auto place = placeNext("rekordbox", target.path);
            auto takeLocks = [path = target.path, atRead, in = place.in()]() {
                requireLibraryFolderThere(path, atRead, in);
                return seabass::infrastructure::backup::acquireStickLocks(
                    {seabass::infrastructure::backup::backupDirForCatalogPath(path)});
            };

            fs::path stickRoot = seabass::pathFromUtf8(target.path).parent_path();
            seabass::infrastructure::backup::FilesystemBackupStore backupStore(
                seabass::pathToUtf8(seabass::infrastructure::paths::stickBackupsDir(stickRoot)), seabass::pathToUtf8(stickRoot));
            seabass::infrastructure::logging::FileOperationLog log(seabass::pathToUtf8(seabass::infrastructure::paths::stickOperationLog(stickRoot)), seabass::pathToUtf8(stickRoot));
            backupStore.holdRootAsGiven();  // the root the user named on the command line (#308)
            log.holdRootAsGiven();
            seabass::cli::UndoableWrite guard(backupStore, log, seabass::pathToUtf8(stickRoot), "duplicate-cue-consolidation",
                                           force, putBackSaid, place);
            seabass::infrastructure::rekordbox::RekordboxCueWriter writer(target.path);
            std::string pioneerRoot = target.path;
            // export.pdb and exportLibrary.db are one library in two formats,
            // so a cue copied in one belongs in the other, as in sync and in
            // the app's Copy Cues. One writer for the run, made at the first
            // write: most scans have nothing to consolidate.
            using seabass::infrastructure::onelibrary::OneLibraryCueWriter;
            const bool hasOneLibrary = OneLibraryCueWriter::existsFor(pioneerRoot);
            std::unique_ptr<OneLibraryCueWriter> oneLibrary;
            bool mirrored = false;
            // #161: OneLibrary writes whose read-back could not be made are
            // counted here, so the section can say "N written but not
            // checked" instead of counting them as plain successes. The file
            // name the writer's handler warns with: the copy being mirrored.
            size_t oneLibraryUnchecked = 0;
            std::string mirrorFileName;
            auto oneLibraryWriter = [&]() -> OneLibraryCueWriter & {
                if (!oneLibrary) {
                    oneLibrary = std::make_unique<OneLibraryCueWriter>(pioneerRoot);
                    // The writer hears an unchecked write from the moment it
                    // is made (#161): the handler warns with the file, records
                    // the detail in the log, and counts it. The warning is
                    // indented like the other lines of this section ("  also
                    // wrote them to the OneLibrary copy" below).
                    oneLibrary->setUnmadeReadBackHandler([&](const std::string &detail) {
                        seabass::cli::uncheckedReadBackHandler(
                            mirrorFileName, detail, &log, "rekordbox: ", oneLibraryUnchecked, "  ");
                    });
                }
                return *oneLibrary;
            };
            auto filesToBackUpFor = [&](const std::string &trackSourceId) -> std::vector<std::string> {
                std::vector<std::string> files;
                auto analyzePath = seabass::infrastructure::rekordbox::findAnlzPathForTrackId(
                    pioneerRoot, static_cast<uint32_t>(std::stoul(trackSourceId)));
                if (analyzePath) {
                    files = seabass::infrastructure::rekordbox::rekordboxCueFilesFor(pioneerRoot, *analyzePath);
                }
                if (hasOneLibrary) {
                    files.push_back(OneLibraryCueWriter::dbPathFor(pioneerRoot));
                    // And the analysis files its rows name, where a
                    // OneLibrary cue write lands first (#59).
                    for (const Track &track : tracks) {
                        if (track.sourceId == trackSourceId && !track.filePath.empty()) {
                            for (auto &file : oneLibraryWriter().cueFilesForPath(track.filePath)) {
                                files.push_back(std::move(file));
                            }
                        }
                    }
                }
                // Each file once: a row of both formats names the same
                // analysis files, and the backup should hold them once.
                std::set<std::string> seen;
                files.erase(std::remove_if(files.begin(), files.end(),
                                           [&seen](const std::string &file) { return !seen.insert(file).second; }),
                            files.end());
                return files;
            };
            auto mirrorCopy = [&](const Track &copy, const std::vector<seabass::domain::CuePoint> &cues) {
                if (!hasOneLibrary || copy.filePath.empty()) {
                    return;
                }
                try {
                    // Only into the OneLibrary rows naming the analysis files
                    // the copy's write wrote: a row of the file naming files of
                    // its own holds cues of its own, and is left as it is, with
                    // a warning. The rule of the app's changes (Copy Cues, its
                    // counterpart), not Sync's, which leaves the whole track
                    // alone: this copies onto a copy that has no cues, decided
                    // from DeviceLibrary's rows alone, and loses nothing of the
                    // row it leaves. Sync's plan assumed that row was reached
                    // by its mirror; this one never read it.
                    std::vector<std::string> written;
                    if (auto analyzePath = seabass::infrastructure::rekordbox::findAnlzPathForTrackId(
                            pioneerRoot, static_cast<uint32_t>(std::stoul(copy.sourceId)))) {
                        written = seabass::infrastructure::rekordbox::rekordboxCueFilesFor(pioneerRoot, *analyzePath);
                    }
                    std::vector<int64_t> ofTheirOwn;
                    const std::vector<int64_t> sharing =
                        oneLibraryWriter().contentIdsSharingFiles(copy.filePath, written, &ofTheirOwn);
                    if (!sharing.empty()) {
                        // The writer's handler reports a read-back that could
                        // not be made from the moment it is made (#161); it
                        // takes the file name from here, so each event is
                        // reported once.
                        mirrorFileName = copy.filename;
                        oneLibraryWriter().writeCuesForContents(sharing, cues);
                        mirrored = true;
                        Console::info("  also wrote them to the OneLibrary copy");
                        log.record("rekordbox: also wrote cues to the OneLibrary copy of track id=" + copy.sourceId);
                    }
                    if (!ofTheirOwn.empty()) {
                        Console::warn("  not written to " + std::to_string(ofTheirOwn.size())
                                      + " OneLibrary row(s) of the file with analysis files of their own");
                        log.record("rekordbox: left " + std::to_string(ofTheirOwn.size())
                                   + " OneLibrary row(s) with analysis files of their own of track id=" + copy.sourceId
                                   + " as they were");
                    }
                } catch (const std::exception &e) {
                    // One library in two formats: they are not left to
                    // differ, and everything is put back.
                    log.record(std::string("rekordbox: OneLibrary cue mirror failed: ") + e.what());
                    throw std::runtime_error(std::string("could not mirror into OneLibrary: ") + e.what());
                }
            };
            // A copy whose analysis file is damaged leaves its group alone,
            // as the app's Copy Cues has it. Asked before the first write:
            // one that fails can be the stick, and puts everything back.
            const auto damagedCopy = [&](const Track &copy, bool into) -> std::string {
                namespace rb = seabass::infrastructure::rekordbox;
                if (!into) {
                    return {};
                }
                const auto analyzePath =
                    rb::findAnlzPathForTrackId(pioneerRoot, static_cast<uint32_t>(std::stoul(copy.sourceId)));
                if (!analyzePath
                    || rb::cueFilesState(rb::rekordboxCueFilesFor(pioneerRoot, *analyzePath)) != rb::CueFileState::Damaged) {
                    return {};
                }
                return "\"" + copy.filename + "\" id=" + copy.sourceId
                    + " has a damaged or empty analysis file for cue points, so the copies of this song were left alone. "
                      "Analyse again in the Seabass app repairs it; then run the command again";
            };
            const bool copied = handleDuplicates(heading, seabass::pathToUtf8(stickRoot), tracks, &writer, guard, &log,
                                                 filesToBackUpFor, autoMode, takeLocks, verbose, mirrorCopy, damagedCopy);
            // First: of a library the stick did not take, it is not said that its cues stay.
            requireStickTookAll(putBackSaid);
            if (copied) {
                finished.push_back(placeOf(mirrored ? "rekordbox and OneLibrary" : "rekordbox", target.path).in());
            }
            if (oneLibraryUnchecked > 0) {
                Console::warn(std::to_string(oneLibraryUnchecked) + " written but not checked (to OneLibrary)");
                log.record("rekordbox: " + std::to_string(oneLibraryUnchecked)
                           + " OneLibrary write(s) landed but could not be read back to check");
            }
        }

        bool multipleEngine = scanTargets.engineTargets.size() > 1;
        for (const auto &target : scanTargets.engineTargets) {
            std::string heading = multipleEngine ? "engine (" + target.label + ")" : "engine";
            // Before the reading: a stick exchanged while it is read is another one, too (#626).
            const auto atRead = libraryAtRead(target.path);
            auto tracks = scanEnginePath(target.path);
            printReport(heading, tracks, reportOptions);
            if (refuseIfLockedByGui(target.path, force)) {
                continue;
            }
            const auto place = placeNext("Engine DJ", target.path);
            auto takeLocks = [path = target.path, atRead, in = place.in()]() {
                requireLibraryFolderThere(path, atRead, in);
                return seabass::infrastructure::backup::acquireStickLocks(
                    {seabass::infrastructure::backup::backupDirForCatalogPath(path)});
            };

            fs::path stickRoot = seabass::pathFromUtf8(target.path).parent_path();
            seabass::infrastructure::backup::FilesystemBackupStore backupStore(
                seabass::pathToUtf8(seabass::infrastructure::paths::stickBackupsDir(stickRoot)), seabass::pathToUtf8(stickRoot));
            seabass::infrastructure::logging::FileOperationLog log(seabass::pathToUtf8(seabass::infrastructure::paths::stickOperationLog(stickRoot)), seabass::pathToUtf8(stickRoot));
            backupStore.holdRootAsGiven();  // the root the user named on the command line (#308)
            log.holdRootAsGiven();
            seabass::cli::UndoableWrite guard(backupStore, log, seabass::pathToUtf8(stickRoot), "duplicate-cue-consolidation",
                                           force, putBackSaid, place);
            seabass::infrastructure::engine::LibdjinteropEngineCueWriter writer(target.path);
            std::string engineDbFile = seabass::pathToUtf8(seabass::pathFromUtf8(target.path) / "Database2" / "m.db");
            auto filesToBackUpFor = [engineDbFile](const std::string &) -> std::vector<std::string> {
                return {engineDbFile};
            };
            EngineFileRates files(target.path);
            writer.setSampleRateSource(files.source());
            const bool copied = handleDuplicates(heading, seabass::pathToUtf8(stickRoot), tracks, &writer, guard, &log,
                                                 filesToBackUpFor, autoMode, takeLocks, verbose, {},
                                                 [&writer](const Track &track, bool into) { return engineCuesUnplaceable(writer, track, into); });
            // First: of a library the stick did not take, it is not said that its cues stay.
            requireStickTookAll(putBackSaid);
            if (copied) {
                finished.push_back(placeOf("Engine DJ", target.path).in());
            }
        }
    } catch (const std::exception &e) {
        if (!finished.empty()) {
            std::string stays = "The cues copied";
            for (std::size_t i = 0; i < finished.size(); ++i) {
                stays += (i == 0 ? "" : " and") + finished[i];
            }
            putBackSaid += (putBackSaid.empty() ? "" : "\n") + stays + " before that stay.";
        }
        return failedWrite(e, putBackSaid);
    }

    return ok ? 0 : 1;
}
