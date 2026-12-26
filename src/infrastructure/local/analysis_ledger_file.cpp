// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/path_key.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <vector>

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/local/beat_grid_ledger_file.hpp"
#include "infrastructure/local/gzip_text.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/utc_timestamp.hpp"

namespace seabass::infrastructure::local
{

namespace
{

namespace fs = std::filesystem;
using stick_backup::escapeManifestField;
using stick_backup::unescapeManifestField;

constexpr std::string_view Magic = "seabass-analysis";
constexpr std::string_view TrailerPrefix = "#sha256\t";
constexpr std::size_t TrackFieldCount = 21;
// The version before, its lines without analyserSettings: read, and
// written where no entry needs the field.
constexpr int PreviousFormatVersion = 2;

// A ledger of ten thousand tracks is a few megabytes of text; this only
// stops a damaged file from taking the machine's memory with it.
constexpr std::size_t MaxInflatedBytes = 64u * 1024u * 1024u;

std::vector<std::string_view> splitTabs(std::string_view line)
{
    std::vector<std::string_view> fields;
    std::size_t start = 0;
    while (true) {
        const std::size_t tab = line.find('\t', start);
        if (tab == std::string_view::npos) {
            fields.push_back(line.substr(start));
            return fields;
        }
        fields.push_back(line.substr(start, tab - start));
        start = tab + 1;
    }
}

// Plain decimal only: no sign where none is allowed, no spaces, nothing
// after the digits.
template<std::integral T>
bool parseInteger(std::string_view text, T &out)
{
    if (text.empty() || text.front() == '+') {
        return false;
    }
    const auto result = std::from_chars(text.data(), text.data() + text.size(), out);
    return result.ec == std::errc() && result.ptr == text.data() + text.size();
}

bool parseRevision(std::string_view text, int &out)
{
    return parseInteger(text, out) && out >= 0;
}

// "70.00": digits, a point, exactly two digits.
bool isTempoText(std::string_view text)
{
    const std::size_t point = text.find('.');
    if (point == std::string_view::npos || point == 0 || text.size() - point != 3) {
        return false;
    }
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (i != point && (text[i] < '0' || text[i] > '9')) {
            return false;
        }
    }
    return true;
}

// Digits, a point, exactly `decimals` digits: "0.875" for 3, "4.20" for
// 2.
bool isDecimalText(std::string_view text, std::size_t decimals)
{
    const std::size_t point = text.find('.');
    if (point == std::string_view::npos || point == 0 || text.size() - point != decimals + 1) {
        return false;
    }
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (i != point && (text[i] < '0' || text[i] > '9')) {
            return false;
        }
    }
    return true;
}

// A grid's confidence as written: "0.000" to "1.000".
bool isGridConfidenceText(std::string_view text)
{
    return isDecimalText(text, 3) && (text[0] == '0' || text == "1.000") && text.find('.') == 1;
}

// `value` with exactly `decimals` decimals, built from an integer so no
// locale and no rounding mode of a stream decides the text. Empty for a
// value that is not a finite number from 0 to `max`.
std::string formatDecimal(double value, int decimals, double max)
{
    if (!std::isfinite(value) || value < 0.0 || value > max) {
        return {};
    }
    long long scale = 1;
    for (int i = 0; i < decimals; ++i) {
        scale *= 10;
    }
    const long long scaled = std::llround(value * static_cast<double>(scale));
    char text[48];
    std::snprintf(text, sizeof text, "%lld.%0*lld", scaled / scale, decimals, scaled % scale);
    return text;
}

// "-", or the text as written; "-" reads as empty.
bool parseOptionalText(std::string_view text, bool (*valid)(std::string_view), std::string &out)
{
    if (text == "-") {
        out.clear();
        return true;
    }
    if (!valid(text)) {
        return false;
    }
    out = std::string(text);
    return true;
}

bool isFollowsTempoText(std::string_view text)
{
    return text == "0" || text == "1";
}

bool isKeyMarginText(std::string_view text)
{
    return isDecimalText(text, 2);
}

// A time in ms as damagedAudio writes it: digits, no sign, no leading
// zero but for "0" itself. A minus is refused before it is parsed, since
// "-0" parses as 0.
std::optional<std::int64_t> parseMs(std::string_view text)
{
    std::int64_t ms = 0;
    if (text.empty() || text.front() == '-' || !parseInteger(text, ms) || ms < 0
        || (text.size() > 1 && text.front() == '0')) {
        return std::nullopt;
    }
    return ms;
}

// "?", or what formatLedgerDamagedAudio() writes.
bool isDamagedAudioText(std::string_view text)
{
    return text == "?" || parseLedgerDamagedAudio(text).has_value();
}

// "?", or what formatAnalyserSettings() writes.
bool isAnalyserSettingsText(std::string_view text)
{
    return text == "?" || text == "-" || text == "w" || text == "s" || text == "ws";
}

// "-" or 64 lowercase hex digits; "-" reads as empty.
bool parseFingerprint(std::string_view text, std::string &out)
{
    if (text == "-") {
        out.clear();
        return true;
    }
    if (!isSha256Hex(text)) {
        return false;
    }
    out = std::string(text);
    return true;
}

// Why `entry`, filed under `key`, cannot be written; empty when it can.
std::string unwritable(const std::string &key, const AnalysisLedgerEntry &entry)
{
    if (key.empty()) {
        return "an entry has no key";
    }
    if (entry.pathKey != key) {
        return "the entry filed under " + key + " is for " + entry.pathKey;
    }
    if (entry.inputRevision < 0 || entry.gridRevision < 0 || entry.keyRevision < 0 || entry.waveformRevision < 0) {
        return "the entry for " + key + " has a negative revision";
    }
    if (!isTempoText(entry.tempoMin) || !isTempoText(entry.tempoMax)) {
        return "the entry for " + key + " has a tempo range not written as formatTempoBpm() writes one";
    }
    for (const std::string *fingerprint : {&entry.rekordboxGrid, &entry.engineGrid}) {
        if (!fingerprint->empty() && !isSha256Hex(*fingerprint)) {
            return "the entry for " + key + " has a grid fingerprint that is not 64 lowercase hex digits";
        }
    }
    if (entry.keyWritten && entry.key.empty()) {
        return "the entry for " + key + " says a key was written and names none";
    }
    if (entry.key == "-") {
        return "the entry for " + key + " has \"-\" for a key, which reads back as none";
    }
    if (!entry.gridConfidence.empty() && !isGridConfidenceText(entry.gridConfidence)) {
        return "the entry for " + key + " has a grid confidence not written as formatGridConfidence() writes one";
    }
    if (!entry.gridFollowsTempo.empty() && !isFollowsTempoText(entry.gridFollowsTempo)) {
        return "the entry for " + key + " says the grid follows the tempo with neither 0 nor 1";
    }
    if (entry.gridConfidence.empty() != entry.gridFollowsTempo.empty()) {
        return "the entry for " + key + " has one of the grid's confidence and its following the tempo, not both";
    }
    if (!entry.keyMargin.empty() && !isKeyMarginText(entry.keyMargin)) {
        return "the entry for " + key + " has a key margin not written as formatKeyMargin() writes one";
    }
    if (!isDamagedAudioText(entry.damagedAudio)) {
        return "the entry for " + key + " says of its audio what formatLedgerDamagedAudio() does not write";
    }
    if (!isAnalyserSettingsText(entry.analyserSettings)) {
        return "the entry for " + key + " has analyser settings not written as formatAnalyserSettings() writes them";
    }
    return {};
}

// An incomplete-since time: what moveAnalysisLedgerAside() names a file
// by, or "unknown"; letters, digits and '-' only.
bool isStampText(std::string_view text)
{
    if (text.empty() || text.size() > 40) {
        return false;
    }
    for (const char c : text) {
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-')) {
            return false;
        }
    }
    return true;
}

std::optional<AnalysisLedger> parseText(std::string_view text, std::string *problem, std::string *incompleteSince)
{
    if (text.empty() || text.back() != '\n') {
        *problem = "it does not end with a newline (truncated)";
        return std::nullopt;
    }
    std::size_t trailerStart = text.size() >= 2 ? text.rfind('\n', text.size() - 2) : std::string_view::npos;
    trailerStart = trailerStart == std::string_view::npos ? 0 : trailerStart + 1;
    const std::string_view trailer = text.substr(trailerStart, text.size() - 1 - trailerStart);
    if (trailer.substr(0, TrailerPrefix.size()) != TrailerPrefix) {
        *problem = "it has no #sha256 line (truncated)";
        return std::nullopt;
    }
    const std::string_view claimed = trailer.substr(TrailerPrefix.size());
    if (!isSha256Hex(claimed)) {
        *problem = "its #sha256 line is malformed";
        return std::nullopt;
    }
    const std::string_view body = text.substr(0, trailerStart);
    if (hashing::toHex(hashing::Sha256::of(body)) != claimed) {
        *problem = "its contents do not match its #sha256 line";
        return std::nullopt;
    }

    AnalysisLedger ledger;
    std::size_t fieldCount = TrackFieldCount;
    std::optional<std::string> previousKey;
    std::size_t lineStart = 0;
    std::size_t lineNumber = 0;
    const auto fail = [&](const std::string &what) {
        *problem = "line " + std::to_string(lineNumber) + ": " + what;
        return std::nullopt;
    };
    while (lineStart < body.size()) {
        const std::size_t lineEnd = body.find('\n', lineStart);
        const std::string_view line = body.substr(lineStart, lineEnd - lineStart);
        lineStart = lineEnd + 1;
        ++lineNumber;
        const std::vector<std::string_view> f = splitTabs(line);
        if (lineNumber == 1) {
            if (f[0] != Magic) {
                return fail("it is not a Seabass analysis ledger");
            }
            if (f.size() != 2 && !(f.size() == 4 && f[2] == "incomplete-since" && isStampText(f[3]))) {
                return fail("its header has " + std::to_string(f.size()) + " fields, not 2 (or 4 with incomplete-since)");
            }
            incompleteSince->assign(f.size() == 4 ? std::string(f[3]) : std::string());
            int version = 0;
            if (!parseInteger(f[1], version) || (version != AnalysisLedgerFormatVersion && version != PreviousFormatVersion)) {
                return fail("it is format version " + escapeManifestField(f[1]) + ", this Seabass reads versions "
                            + std::to_string(PreviousFormatVersion) + " and " + std::to_string(AnalysisLedgerFormatVersion)
                            + " only");
            }
            if (version == PreviousFormatVersion) {
                fieldCount = TrackFieldCount - 1;
            }
            continue;
        }
        if (f[0] != "t") {
            return fail("unknown line kind \"" + escapeManifestField(f[0]) + "\"");
        }
        if (f.size() != fieldCount) {
            return fail("a track line of " + std::to_string(f.size()) + " fields, not "
                        + std::to_string(fieldCount));
        }
        AnalysisLedgerEntry e;
        std::optional<std::string> key = unescapeManifestField(f[1]);
        if (!key || key->empty()) {
            return fail("no key, or a key with a bad escape");
        }
        std::optional<std::string> version = unescapeManifestField(f[8]);
        std::optional<std::string> heard = f[13] == "-" ? std::optional<std::string>(std::string())
                                                         : unescapeManifestField(f[13]);
        if (!parseInteger(f[2], e.fileSize) || !parseInteger(f[3], e.fileMtimeUnix)) {
            return fail("the file's size or time is not a decimal number");
        }
        if (!parseRevision(f[4], e.inputRevision) || !parseRevision(f[5], e.gridRevision)
            || !parseRevision(f[6], e.keyRevision) || !parseRevision(f[7], e.waveformRevision)) {
            return fail("a revision is not a decimal number from 0");
        }
        if (!version) {
            return fail("the library version has a bad escape");
        }
        if (!isTempoText(f[9]) || !isTempoText(f[10])) {
            return fail("the tempo range is not two numbers with two decimals each");
        }
        if (!parseFingerprint(f[11], e.rekordboxGrid) || !parseFingerprint(f[12], e.engineGrid)) {
            return fail("a grid fingerprint is neither \"-\" nor 64 lowercase hex digits");
        }
        if (!heard || (f[13] != "-" && heard->empty())) {
            return fail("the key is empty or has a bad escape");
        }
        if ((f[14] != "0" && f[14] != "1") || (f[14] == "1" && heard->empty())) {
            return fail("keyWritten is not 0 or 1, or is 1 beside no key");
        }
        if (!parseInteger(f[15], e.analysedAtUnix)) {
            return fail("the time of the analysis is not a decimal number");
        }
        if (!parseOptionalText(f[16], isGridConfidenceText, e.gridConfidence)) {
            return fail("the grid's confidence is neither \"-\" nor a number from 0.000 to 1.000 with three decimals");
        }
        if (!parseOptionalText(f[17], isFollowsTempoText, e.gridFollowsTempo)) {
            return fail("gridFollowsTempo is neither \"-\" nor 0 or 1");
        }
        if (e.gridConfidence.empty() != e.gridFollowsTempo.empty()) {
            return fail("the grid's confidence and gridFollowsTempo are not both \"-\" or both given");
        }
        if (!parseOptionalText(f[18], isKeyMarginText, e.keyMargin)) {
            return fail("the key margin is neither \"-\" nor a number with two decimals");
        }
        if (!isDamagedAudioText(f[19])) {
            return fail("damagedAudio is none of \"?\", \"-\", d<ms>, u<ms> or d<ms>,u<ms>");
        }
        e.damagedAudio = std::string(f[19]);
        if (fieldCount == TrackFieldCount) {
            if (!isAnalyserSettingsText(f[20])) {
                return fail("analyserSettings is none of \"?\", \"-\", w, s or ws");
            }
            e.analyserSettings = std::string(f[20]);
        }
        if (previousKey && !(*previousKey < *key)) {
            return fail(*previousKey == *key ? "a key listed twice" : "keys out of order");
        }
        previousKey = *key;
        e.pathKey = *key;
        e.libraryVersion = std::move(*version);
        e.tempoMin = std::string(f[9]);
        e.tempoMax = std::string(f[10]);
        e.key = std::move(*heard);
        e.keyWritten = f[14] == "1";
        ledger.emplace(std::move(*key), std::move(e));
    }
    if (lineNumber == 0) {
        *problem = "it has no header";
        return std::nullopt;
    }
    // A key stored before 2fc51b528 composed Korean names (#487).
    ledger = application::refoldedPathKeys(std::move(ledger));
    for (auto &[pathKey, entry] : ledger) {
        entry.pathKey = pathKey;
    }
    return ledger;
}

std::function<void(std::string &)> &afterLedgerRead()
{
    static std::function<void(std::string &)> hook;
    return hook;
}

}  // namespace

void setAfterAnalysisLedgerReadForTesting(std::function<void(std::string &bytes)> hook)
{
    afterLedgerRead() = std::move(hook);
}

std::string formatTempoBpm(double bpm)
{
    if (!std::isfinite(bpm) || bpm < 0.0 || bpm > 1000.0) {
        return {};
    }
    // Hundredths as an integer, so no locale and no rounding mode of a
    // stream decides the text.
    const long long hundredths = std::llround(bpm * 100.0);
    char text[32];
    std::snprintf(text, sizeof text, "%lld.%02lld", hundredths / 100, hundredths % 100);
    return text;
}

std::string formatAnalyserSettings(bool preferWholeBpm, bool staticGridsOnly)
{
    const std::string text = std::string(preferWholeBpm ? "w" : "") + (staticGridsOnly ? "s" : "");
    return text.empty() ? std::string("-") : text;
}

std::string formatGridConfidence(double confidence)
{
    return formatDecimal(confidence, 3, 1.0);
}

std::string formatKeyMargin(double margin)
{
    // Far above any score difference the key detector gives; it only
    // keeps the integer the text is built from in range.
    return formatDecimal(margin, 2, 1e12);
}

std::string formatLedgerDamagedAudio(const LedgerDamagedAudio &damage)
{
    std::string text;
    if (damage.damagedAtMs) {
        text = "d" + std::to_string(std::max<std::int64_t>(*damage.damagedAtMs, 0));
    }
    if (damage.unreadableFromMs) {
        text += (text.empty() ? "u" : ",u") + std::to_string(std::max<std::int64_t>(*damage.unreadableFromMs, 0));
    }
    return text.empty() ? std::string("-") : text;
}

std::optional<LedgerDamagedAudio> parseLedgerDamagedAudio(std::string_view text)
{
    if (text == "-") {
        return LedgerDamagedAudio{};
    }
    LedgerDamagedAudio damage;
    std::string_view rest = text;
    if (!rest.empty() && rest.front() == 'd') {
        const std::size_t comma = rest.find(',');
        damage.damagedAtMs = parseMs(rest.substr(1, comma == std::string_view::npos ? std::string_view::npos : comma - 1));
        if (!damage.damagedAtMs) {
            return std::nullopt;
        }
        rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
        if (comma != std::string_view::npos && rest.empty()) {
            return std::nullopt;
        }
    }
    if (!rest.empty()) {
        if (rest.front() != 'u') {
            return std::nullopt;
        }
        damage.unreadableFromMs = parseMs(rest.substr(1));
        if (!damage.unreadableFromMs) {
            return std::nullopt;
        }
    }
    if (!damage.damagedAtMs && !damage.unreadableFromMs) {
        return std::nullopt;
    }
    return damage;
}

std::string analysisLedgerEntryProblem(const std::string &key, const AnalysisLedgerEntry &entry)
{
    return unwritable(key, entry);
}

AnalysisLedger writableAnalysisLedger(const AnalysisLedger &ledger, std::vector<std::string> *dropped)
{
    AnalysisLedger out;
    for (const auto &[key, entry] : ledger) {
        if (std::string why = unwritable(key, entry); !why.empty()) {
            if (dropped != nullptr) {
                dropped->push_back(std::move(why));
            }
            continue;
        }
        out.emplace(key, entry);
    }
    return out;
}

std::optional<std::string> serializeAnalysisLedger(const AnalysisLedger &ledger, std::string *problem,
                                                   const std::string &incompleteSince)
{
    if (!incompleteSince.empty() && !isStampText(incompleteSince)) {
        *problem = "the time the ledger is incomplete since is not one it can hold";
        return std::nullopt;
    }
    const bool settingsOn = std::any_of(ledger.begin(), ledger.end(), [](const auto &item) {
        return item.second.analyserSettings != "-" && item.second.analyserSettings != "?";
    });
    std::string out;
    out += Magic;
    out += '\t' + std::to_string(settingsOn ? AnalysisLedgerFormatVersion : PreviousFormatVersion);
    if (!incompleteSince.empty()) {
        out += "\tincomplete-since\t" + incompleteSince;
    }
    out += '\n';
    for (const auto &[key, e] : ledger) {
        if (const std::string why = unwritable(key, e); !why.empty()) {
            *problem = why;
            return std::nullopt;
        }
        out += "t\t" + escapeManifestField(key);
        out += '\t' + std::to_string(e.fileSize);
        out += '\t' + std::to_string(e.fileMtimeUnix);
        out += '\t' + std::to_string(e.inputRevision);
        out += '\t' + std::to_string(e.gridRevision);
        out += '\t' + std::to_string(e.keyRevision);
        out += '\t' + std::to_string(e.waveformRevision);
        out += '\t' + escapeManifestField(e.libraryVersion);
        out += '\t' + e.tempoMin;
        out += '\t' + e.tempoMax;
        out += '\t' + (e.rekordboxGrid.empty() ? std::string("-") : e.rekordboxGrid);
        out += '\t' + (e.engineGrid.empty() ? std::string("-") : e.engineGrid);
        out += '\t' + (e.key.empty() ? std::string("-") : escapeManifestField(e.key));
        out += std::string("\t") + (e.keyWritten ? "1" : "0");
        out += '\t' + std::to_string(e.analysedAtUnix);
        out += '\t' + (e.gridConfidence.empty() ? std::string("-") : e.gridConfidence);
        out += '\t' + (e.gridFollowsTempo.empty() ? std::string("-") : e.gridFollowsTempo);
        out += '\t' + (e.keyMargin.empty() ? std::string("-") : e.keyMargin);
        out += '\t' + e.damagedAudio;
        if (settingsOn) {
            out += '\t' + e.analyserSettings;
        }
        out += '\n';
    }
    const std::string digest = hashing::toHex(hashing::Sha256::of(out));
    out += TrailerPrefix;
    out += digest;
    out += '\n';
    return out;
}

namespace
{

// The time of the first ledger moved aside beside `file`, "unknown" where
// its name has none; empty when none was.
std::string movedAsideSince(const fs::path &file)
{
    const std::string prefix = pathToUtf8(file.filename()) + ".";
    std::string first;
    std::error_code ec;
    for (fs::directory_iterator it(file.parent_path(), ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        const std::string name = pathToUtf8(it->path().filename());
        for (const std::string why : {"damaged-", "unreadable-"}) {
            if (name.rfind(prefix + why, 0) == 0) {
                std::string stamp = name.substr(prefix.size() + why.size(), 16);
                if (!isStampText(stamp)) {
                    stamp = "unknown";
                }
                if (first.empty() || (stamp != "unknown" && (first == "unknown" || stamp < first))) {
                    first = stamp;
                }
            }
        }
    }
    return first;
}

}  // namespace

AnalysisLedger readAnalysisLedger(const fs::path &stickRoot, std::string *error, AnalysisLedgerFault *fault,
                                  std::string *incompleteSince)
{
    if (error == nullptr) {
        throw std::invalid_argument("readAnalysisLedger: the error out-parameter is required");
    }
    error->clear();
    if (fault != nullptr) {
        *fault = AnalysisLedgerFault::None;
    }
    std::string since;
    if (incompleteSince == nullptr) {
        incompleteSince = &since;
    }
    incompleteSince->clear();
    const fs::path file = paths::stickAnalysisLedger(stickRoot);
    const std::string name = pathToUtf8(file);
    const auto refuse = [&](AnalysisLedgerFault kind, const std::string &why) {
        *error = name + ": " + why;
        if (fault != nullptr) {
            *fault = kind;
        }
        incompleteSince->clear();
        return AnalysisLedger{};
    };

    std::error_code ec;
    const fs::file_status status = fs::status(file, ec);
    if (status.type() == fs::file_type::not_found) {
        // None, but one moved aside: what this stick's ledger knew is not
        // here, and the one the next save starts knows only from then.
        *incompleteSince = movedAsideSince(file);
        return {};
    }
    if (ec) {
        return refuse(AnalysisLedgerFault::Unreadable, "cannot look at it (" + ec.message() + ")");
    }
    if (status.type() != fs::file_type::regular) {
        return refuse(AnalysisLedgerFault::Unreadable, "it is not a regular file");
    }
    // Read whole before it is looked into, so a file that could not be
    // read is told from one that was read and is damaged. Gzip never makes
    // text larger by more than a little, so a file larger than the cap on
    // its text is damaged without reading it.
    const std::uintmax_t size = fs::file_size(file, ec);
    if (ec) {
        return refuse(AnalysisLedgerFault::Unreadable, "cannot look at it (" + ec.message() + ")");
    }
    if (size > MaxInflatedBytes + MaxInflatedBytes / 64) {
        return refuse(AnalysisLedgerFault::Damaged, "it is " + std::to_string(size) + " bytes, more than a ledger can be");
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return refuse(AnalysisLedgerFault::Unreadable, "cannot open it");
    }
    // As many bytes as the file has. A read that fails part way looks like
    // the end of the file to a stream on some standard libraries (libc++,
    // MSVC's), and the gzip would then look cut short: a ledger that was
    // not read would be called damaged and replaced, its history lost. So
    // fewer bytes than the file's size is a file that could not be read.
    std::string bytes(static_cast<std::size_t>(size), '\0');
    in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    bytes.resize(static_cast<std::size_t>(std::max<std::streamsize>(in.gcount(), 0)));
    if (afterLedgerRead()) {
        afterLedgerRead()(bytes);
    }
    if (bytes.size() != size) {
        return refuse(AnalysisLedgerFault::Unreadable, "reading it stopped after " + std::to_string(bytes.size())
                                                           + " of its " + std::to_string(size) + " bytes");
    }
    std::istringstream compressed(bytes);
    std::string text;
    std::string problem;
    if (!gunzip(compressed, false, MaxInflatedBytes, &text, &problem)) {
        return refuse(AnalysisLedgerFault::Damaged, problem);
    }
    std::optional<AnalysisLedger> ledger = parseText(text, &problem, incompleteSince);
    if (!ledger) {
        return refuse(AnalysisLedgerFault::Damaged, problem);
    }
    return std::move(*ledger);
}

bool writeAnalysisLedger(const fs::path &stickRoot, const AnalysisLedger &ledger,
                         const std::function<void(const std::string &)> &beforeWrite, std::string *error,
                         const std::string &incompleteSince)
{
    if (error == nullptr) {
        throw std::invalid_argument("writeAnalysisLedger: the error out-parameter is required");
    }
    if (!beforeWrite) {
        throw std::invalid_argument("writeAnalysisLedger: the beforeWrite hook is required");
    }
    error->clear();
    const fs::path file = paths::stickAnalysisLedger(stickRoot);
    const std::string fileText = pathToUtf8(file);

    std::string problem;
    const std::optional<std::string> text = serializeAnalysisLedger(ledger, &problem, incompleteSince);
    if (!text) {
        *error = fileText + ": not written: " + problem;
        return false;
    }
    const std::optional<std::string> compressed = gzipBytes(*text, &problem);
    if (!compressed) {
        *error = fileText + ": not written: " + problem;
        return false;
    }

    // Never create a stick root: a path whose stick has gone away would
    // otherwise grow a Seabass directory on whatever is mounted there now.
    std::error_code ec;
    if (!fs::is_directory(stickRoot, ec)) {
        *error = fileText + ": not written: the stick root " + pathToUtf8(stickRoot) + " is not a directory";
        return false;
    }

    beforeWrite(fileText);

    fs::create_directories(paths::stickDir(stickRoot), ec);
    if (ec) {
        *error = fileText + ": not written: cannot create its directory (" + ec.message() + ")";
        return false;
    }
    if (!writeFileDurablyAtomic(fileText, *compressed)) {
        *error = fileText + ": the write failed; the previous file, if any, is unchanged";
        return false;
    }
    return true;
}

std::optional<fs::path> moveAnalysisLedgerAside(const fs::path &stickRoot, std::chrono::system_clock::time_point now,
                                                std::string *error)
{
    return moveAnalysisLedgerAside(stickRoot, now, error, "unreadable");
}

std::optional<fs::path> moveAnalysisLedgerAside(const fs::path &stickRoot, std::chrono::system_clock::time_point now,
                                                std::string *error, const std::string &why)
{
    if (error == nullptr) {
        throw std::invalid_argument("moveAnalysisLedgerAside: the error out-parameter is required");
    }
    error->clear();
    const fs::path file = paths::stickAnalysisLedger(stickRoot);
    std::error_code ec;
    const fs::file_status status = fs::symlink_status(file, ec);
    if (status.type() == fs::file_type::not_found) {
        *error = pathToUtf8(file) + ": there is none to move aside";
        return std::nullopt;
    }
    if (ec) {
        *error = pathToUtf8(file) + ": cannot look at it (" + ec.message() + ")";
        return std::nullopt;
    }
    // Basic ISO 8601, without the colons FAT and Windows refuse in a name.
    const std::string stamp = utcTimestamp(now, "%Y%m%dT%H%M%SZ");
    if (stamp.empty()) {
        *error = pathToUtf8(file) + ": the computer's clock gives no time to name the moved file by";
        return std::nullopt;
    }
    const std::string base = pathToUtf8(file.filename()) + "." + why + "-" + stamp;
    // Two in one second keep each other: the second is numbered.
    fs::path aside = file.parent_path() / pathFromUtf8(base);
    for (int n = 2; fs::exists(fs::symlink_status(aside, ec)); ++n) {
        if (n > 1000) {
            *error = pathToUtf8(file) + ": too many moved ledgers named " + base + " already";
            return std::nullopt;
        }
        aside = file.parent_path() / pathFromUtf8(base + "-" + std::to_string(n));
    }
    fs::rename(file, aside, ec);
    if (ec) {
        *error = pathToUtf8(file) + ": cannot move it to " + pathToUtf8(aside) + " (" + ec.message() + ")";
        return std::nullopt;
    }
    return aside;
}

}  // namespace seabass::infrastructure::local
