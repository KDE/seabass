// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// The analyses Seabass wrote to the stick, on the stick:
// <stick>/Seabass/analysis.tsv.gz (paths::stickAnalysisLedger). For each
// track whose analysis by Seabass's own analyser (lib/musicanalyze) a save
// wrote into the stick's libraries, by the track import or by Analyse
// again: which revisions of the analyser made it, from which file, with
// which tempo range, and the beat grid each library was left with. From it
// a later Seabass can tell a track an older analyser analysed, which a
// newer one could improve, from a track whose grid was changed since by
// hand or on a player, which is never to be analysed over
// (analysis_ledger_status.hpp).
//
// Format version 3: gzip (so `zcat` reads it) around tab-separated text:
//
//   seabass-analysis<TAB>3[<TAB>incomplete-since<TAB>UTC time]
//   t<TAB>pathKey<TAB>fileSize<TAB>fileMtimeUnix<TAB>inputRev<TAB>gridRev<TAB>keyRev<TAB>waveformRev<TAB>libraryVersion<TAB>tempoMin<TAB>tempoMax<TAB>rekordboxGrid|-<TAB>engineGrid|-<TAB>key|-<TAB>keyWritten(0|1)<TAB>analysedAtUnix<TAB>gridConfidence|-<TAB>gridFollowsTempo(0|1)|-<TAB>keyMargin|-<TAB>damagedAudio<TAB>analyserSettings
//   #sha256<TAB>hex-of-everything-above
//
// Format version 2 is the same without the last field, which is then read
// as "?". It is what is written while no entry has a setting on: a Seabass
// from before version 3 takes version 3 for damaged and moves it aside, and
// one stick may be used with both. "-" and "?" mean the same to
// settingsCouldChangeGrid(), so nothing is lost by it. Version 1
// (development builds only) is refused like any other, as below.
//
// - incomplete-since: written into a ledger started after an earlier one
//   was moved aside (damaged, or reset from the command line), with the
//   time it was started ("20261127T140300Z"), and carried into every
//   ledger written after it. Such a ledger lists only what was recorded
//   since: a track it has no entry for may still hold Seabass's analysis.
// - pathKey: the audio file's stick-relative path through
//   application::normalizedPathKey, never a row id (a library hands a
//   deleted row's id to the next track it adds). One line per key, the
//   lines sorted by key.
// - fileSize, fileMtimeUnix: the audio file on the stick when it was
//   analysed, in bytes and in seconds since 1970 (UTC).
// - inputRev: AnalysisInputRevision (infrastructure/audio/
//   qt_multimedia_pcm_source.hpp), what samples the analyser was given.
//   gridRev, keyRev, waveformRev: musicanalyze::Revisions of the result.
//   libraryVersion: musicanalyze::version(), for a person reading the
//   file; nothing compares it.
// - tempoMin, tempoMax: the tempo range the analysis ran with, in BPM
//   with exactly two decimals (formatTempoBpm()). Compared as the text,
//   never as numbers read back.
// - rekordboxGrid: the fingerprint of the beat grid Seabass left in the
//   rekordbox analysis file (rekordbox::pqtzGridFingerprint()).
//   engineGrid: the fingerprint of the grid it left on Engine's row
//   (BeatGridWriteResult::gridFingerprint, the beat grid ledger's).
//   Each 64 lowercase hex digits, or "-": no such library on the stick,
//   the analysis gave no grid, or the library kept a grid of its own.
//   "-" says nothing about later changes, either way.
// - key: the key the analyser heard, as rekordbox spells it, "-" for
//   none; keyWritten: 1 when it went into a library row (only a row that
//   named no key takes it), 0 otherwise. Never 1 beside "-".
// - analysedAtUnix: when the save that wrote the analysis recorded it.
// - gridConfidence: the analyser's confidence in its grid
//   (musicanalyze::BeatGridAnalysis::confidence), 0 to 1 with exactly three
//   decimals ("0.875", formatGridConfidence()); gridFollowsTempo: 1 for a
//   grid whose spacing follows a moving tempo
//   (musicanalyze::GridShape::FollowTempo), 0 for one tempo. Both "-" where the
//   analysis made no grid; never one without the other.
// - keyMargin: how far the key heard scored above the next
//   (musicanalyze::KeyAnalysis::margin), 0 or more with exactly two
//   decimals ("4.20", formatKeyMargin()); "-" where no key was heard.
//   These three are stored only: nothing reads a threshold or a class
//   from them. Each is built from an integer, so no locale changes the
//   text, and is kept as the text, never read back as a number.
// - damagedAudio: what Seabass said of the audio file the analysis was
//   made from (gui/edit/damaged_audio.hpp), shown with the track's
//   details: "?" not known (the decoder could not tell), "-" nothing to
//   say, "d<ms>" damaged at that place in the
//   decoded audio with sound after it (the grid after it may be off),
//   "u<ms>" unreadable from there (analysed up to there), "d<ms>,u<ms>"
//   both. ms as a plain decimal integer, no sign and no leading zero.
//   It is the verdict of the rule when the analysis was made, not the
//   decoder's counts. Restore original analysis leaves it as it is where
//   a library keeps Seabass's grid, and takes the entry away, the field
//   with it, where none does.
// - analyserSettings: the two choices in Preferences the analysis ran
//   with (formatAnalyserSettings()): "w" prefer a whole BPM
//   (GridShape::PreferWholeBpm), "s" only static grids (StraightOnly),
//   "ws" both, "-" neither, "?" not recorded (an entry read
//   from version 2).
//
// Text fields (the key, libraryVersion, the pathKey) escape tab, newline
// and backslash as \t \n \\, BackupManifest's rule and helpers. Every
// line ends with a newline, the last one too.
//
// A reader that meets a version other than 2 and 3 refuses the file.
namespace seabass::infrastructure::local
{

inline constexpr int AnalysisLedgerFormatVersion = 3;

struct AnalysisLedgerEntry
{
    std::string pathKey;
    std::uint64_t fileSize = 0;
    std::int64_t fileMtimeUnix = 0;
    int inputRevision = 0;
    int gridRevision = 0;
    int keyRevision = 0;
    int waveformRevision = 0;
    std::string libraryVersion;
    // As written: formatTempoBpm() of the range's ends.
    std::string tempoMin;
    std::string tempoMax;
    // 64 lowercase hex digits, or empty for "-".
    std::string rekordboxGrid;
    std::string engineGrid;
    // Empty for "-".
    std::string key;
    bool keyWritten = false;
    std::int64_t analysedAtUnix = 0;
    // As written (formatGridConfidence(), "0" or "1", formatKeyMargin()),
    // or empty for "-".
    std::string gridConfidence;
    std::string gridFollowsTempo;
    std::string keyMargin;
    // As written (formatLedgerDamagedAudio(), "-", or "?" for unknown).
    // Unknown unless the analysis said: an entry made elsewhere claims
    // nothing.
    std::string damagedAudio = "?";
    // As written (formatAnalyserSettings(), or "?" for not recorded).
    std::string analyserSettings = "?";

    bool operator==(const AnalysisLedgerEntry &other) const = default;
};

// What an entry's damagedAudio says, in ms of the decoded audio; neither
// set for "-".
struct LedgerDamagedAudio
{
    std::optional<std::int64_t> damagedAtMs;
    std::optional<std::int64_t> unreadableFromMs;

    bool operator==(const LedgerDamagedAudio &other) const = default;
};

// The field for `damage` as the ledger writes it: "-" for neither, else
// "d<ms>", "u<ms>" or "d<ms>,u<ms>". A negative time is written as 0.
std::string formatLedgerDamagedAudio(const LedgerDamagedAudio &damage);

// The field read back: nullopt for "?" (unknown) and for text that is not
// one formatLedgerDamagedAudio() writes.
std::optional<LedgerDamagedAudio> parseLedgerDamagedAudio(std::string_view text);

// pathKey to its entry; each entry's pathKey is its key here.
using AnalysisLedger = std::map<std::string, AnalysisLedgerEntry>;

// A tempo as the ledger writes it: exactly two decimals, a point, no
// sign and no exponent ("70.00", "175.00"). Empty for a tempo that is not
// a finite number from 0 to 1000.
std::string formatTempoBpm(double bpm);

// The analyser's two choices as the ledger writes them: "-", "w", "s" or
// "ws".
std::string formatAnalyserSettings(bool preferWholeBpm, bool staticGridsOnly);

// A grid's confidence as the ledger writes it: exactly three decimals, a
// point, no sign ("0.875", "1.000"). Empty for one that is not a finite
// number from 0 to 1.
std::string formatGridConfidence(double confidence);

// A key's margin as the ledger writes it: exactly two decimals, a point,
// no sign ("4.20"). Empty for one that is not a finite number from 0.
std::string formatKeyMargin(double margin);

// Why a ledger on the stick was not read.
enum class AnalysisLedgerFault {
    // It was read, or there is none.
    None,
    // The file is there and could not be opened or read (it is not a
    // regular file, the system refused it, an I/O error): what is in it
    // is not known, so it must not be replaced.
    Unreadable,
    // It was read and is not this format to the letter: nothing in it is
    // believed, and a save that records moves it aside before it starts a
    // new one (analysis_ledger_record.hpp): never overwritten in place.
    Damaged,
};

// The stick's ledger. A missing file is an empty ledger, `error` empty:
// a stick Seabass has written no analysis to. A file that exists and
// cannot be opened or read is ALSO an empty ledger, with `error` naming
// the file and why, and `fault` (when given) Unreadable; so is one of
// which fewer bytes were read than its size says, as a failed read can
// look like the end of the file. One that was read
// and is not this format to the letter (not gzip, cut short, a #sha256
// line missing or not matching, another version, an unknown line kind, a
// line with the wrong number of fields, a field that does not parse, keys
// out of order or repeated, no final newline) is an empty ledger with
// `error` saying so and `fault` Damaged: nothing in it is believed, and
// the caller reports it; a later write replaces the file.
//
// `error` is required; a null pointer throws std::invalid_argument.
//
// `incompleteSince` (when given) is set to the ledger's incomplete-since
// time, or emptied for a ledger that lists everything recorded. A ledger
// that is not there while one was moved aside beside it
// (analysis.tsv.gz.damaged-<time>, .unreadable-<time>) is incomplete
// too: that time, the first moved aside's, "unknown" where the name has
// none.
AnalysisLedger readAnalysisLedger(const std::filesystem::path &stickRoot, std::string *error,
                                  AnalysisLedgerFault *fault = nullptr, std::string *incompleteSince = nullptr);

// Why `entry`, filed under `key`, cannot be written as it is (below);
// empty when it can.
std::string analysisLedgerEntryProblem(const std::string &key, const AnalysisLedgerEntry &entry);

// `ledger` without the entries that cannot be written as they are, each
// left out named with its problem in `dropped` (when given), so one bad
// entry does not keep the others off the stick.
AnalysisLedger writableAnalysisLedger(const AnalysisLedger &ledger, std::vector<std::string> *dropped);

// The file's text for `ledger` before compression, as
// writeAnalysisLedger() writes it, #sha256 line included; nullopt with
// `problem` set when an entry cannot be written as it is (below).
// `incompleteSince` non-empty writes the header's incomplete-since field.
std::optional<std::string> serializeAnalysisLedger(const AnalysisLedger &ledger, std::string *problem,
                                                   const std::string &incompleteSince = {});

// For a test: called with the bytes readAnalysisLedger() read, before
// they are counted against the file's size, so a test can stand in for a
// read that stopped short. Empty: nothing is called.
void setAfterAnalysisLedgerReadForTesting(std::function<void(std::string &bytes)> hook);

// Serialises `ledger`, compresses it, calls `beforeWrite` with the file's
// path (UTF-8) before anything on the stick changes, so a save can back
// the old file up, creates the Seabass directory if absent, and replaces
// the file with writeFileDurablyAtomic: a reader sees the old file or
// the new one, never part of either.
//
// False with `error` set, the old file untouched, when an entry cannot be
// written as it is (an empty key, a key that is not its entry's pathKey,
// a tempo or a fingerprint not in the form above, a negative revision,
// keyWritten without a key), the stick root is not an existing directory,
// or the directory or the file cannot be written. `beforeWrite` and
// `error` are required; an empty function or a null pointer throws
// std::invalid_argument.
bool writeAnalysisLedger(const std::filesystem::path &stickRoot, const AnalysisLedger &ledger,
                         const std::function<void(const std::string &)> &beforeWrite, std::string *error,
                         const std::string &incompleteSince = {});

// The way out for a ledger that cannot be used (one that cannot be read
// stays so, and every save warns): the file, or whatever is in its place,
// renamed in its folder to analysis.tsv.gz.unreadable-<UTC time>
// ("analysis.tsv.gz.unreadable-20261126T140300Z", a number added when
// that name is taken), never deleted. The next save that writes an
// analysis starts a new ledger. Returns the new path; nullopt with
// `error` set when there is no ledger or it cannot be moved. `error` is
// required; a null pointer throws std::invalid_argument.
std::optional<std::filesystem::path> moveAnalysisLedgerAside(const std::filesystem::path &stickRoot,
                                                             std::chrono::system_clock::time_point now,
                                                             std::string *error);
// The same, the moved file named for `why` in place of "unreadable"
// (a save moves a damaged ledger aside as analysis.tsv.gz.damaged-<UTC>).
std::optional<std::filesystem::path> moveAnalysisLedgerAside(const std::filesystem::path &stickRoot,
                                                             std::chrono::system_clock::time_point now,
                                                             std::string *error, const std::string &why);

}  // namespace seabass::infrastructure::local
