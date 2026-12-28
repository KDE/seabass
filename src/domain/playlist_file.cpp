// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/playlist_file.hpp"

#include <algorithm>
#include <map>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace seabass::domain {

namespace {

std::string lowerAscii(std::string_view text)
{
    std::string out(text);
    for (char &c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

bool isAsciiLetter(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool isDigit(char c)
{
    return c >= '0' && c <= '9';
}

void appendUtf8(std::string &out, std::uint32_t cp)
{
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

// Strict UTF-8 check: no overlong forms, no surrogates, nothing above U+10FFFF.
bool isValidUtf8(std::string_view s)
{
    std::size_t i = 0;
    while (i < s.size()) {
        const auto c = static_cast<unsigned char>(s[i]);
        std::size_t extra = 0;
        std::uint32_t cp = 0;
        std::uint32_t minimum = 0;
        if (c < 0x80) {
            ++i;
            continue;
        } else if (c >= 0xC2 && c <= 0xDF) {
            extra = 1;
            cp = c & 0x1F;
            minimum = 0x80;
        } else if (c >= 0xE0 && c <= 0xEF) {
            extra = 2;
            cp = c & 0x0F;
            minimum = 0x800;
        } else if (c >= 0xF0 && c <= 0xF4) {
            extra = 3;
            cp = c & 0x07;
            minimum = 0x10000;
        } else {
            return false;
        }
        if (i + extra >= s.size()) {
            return false;
        }
        for (std::size_t k = 1; k <= extra; ++k) {
            const auto cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0) != 0x80) {
                return false;
            }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (cp < minimum || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            return false;
        }
        i += extra + 1;
    }
    return true;
}

constexpr std::uint32_t Cp1252High[32] = {
    0x20AC, 0xFFFD, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160,
    0x2039, 0x0152, 0xFFFD, 0x017D, 0xFFFD, 0xFFFD, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
    0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0xFFFD, 0x017E, 0x0178,
};

std::string decodeWindows1252(std::string_view bytes)
{
    std::string out;
    out.reserve(bytes.size() + bytes.size() / 4);
    for (const char ch : bytes) {
        const auto b = static_cast<unsigned char>(ch);
        if (b >= 0x80 && b <= 0x9F) {
            appendUtf8(out, Cp1252High[b - 0x80]);
        } else {
            appendUtf8(out, b);  // 0x00-0x7F and 0xA0-0xFF equal Latin-1
        }
    }
    return out;
}

std::string decodeUtf16(std::string_view bytes, bool littleEndian)
{
    std::string out;
    const std::size_t units = bytes.size() / 2;  // a trailing odd byte is dropped
    auto unitAt = [&](std::size_t n) -> std::uint32_t {
        const auto a = static_cast<unsigned char>(bytes[n * 2]);
        const auto b = static_cast<unsigned char>(bytes[n * 2 + 1]);
        return littleEndian ? static_cast<std::uint32_t>(a | (b << 8)) : static_cast<std::uint32_t>((a << 8) | b);
    };
    for (std::size_t n = 0; n < units; ++n) {
        std::uint32_t u = unitAt(n);
        if (u >= 0xD800 && u <= 0xDBFF && n + 1 < units) {
            const std::uint32_t low = unitAt(n + 1);
            if (low >= 0xDC00 && low <= 0xDFFF) {
                u = 0x10000 + ((u - 0xD800) << 10) + (low - 0xDC00);
                ++n;
            } else {
                u = 0xFFFD;
            }
        } else if (u >= 0xD800 && u <= 0xDFFF) {
            u = 0xFFFD;
        }
        appendUtf8(out, u);
    }
    return out;
}

std::string_view trimTrailing(std::string_view s)
{
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
        s.remove_suffix(1);
    }
    return s;
}

std::string_view trimBoth(std::string_view s)
{
    s = trimTrailing(s);
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
    }
    return s;
}

struct Line {
    std::string_view text;
    int number = 0;
};

// CRLF, LF and a lone CR each end a line. Blank lines are skipped. Returns false when a line is longer
// than MaxPlaylistLineBytes.
bool splitLines(std::string_view text, std::vector<Line> &lines)
{
    int number = 1;
    std::size_t start = 0;
    std::size_t i = 0;
    while (i <= text.size()) {
        if (i == text.size() || text[i] == '\n' || text[i] == '\r') {
            const std::string_view piece = text.substr(start, i - start);
            if (piece.size() > MaxPlaylistLineBytes) {
                return false;
            }
            // Blank lines are not stored (a file of newlines stays cheap), but
            // they are counted: line numbers are the ones in the file.
            if (!trimBoth(piece).empty()) {
                lines.push_back({piece, number});
            }
            ++number;
            if (i < text.size() && text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') {
                ++i;
            }
            start = i + 1;
        }
        ++i;
    }
    return true;
}

bool startsWithNoCase(std::string_view s, std::string_view prefix)
{
    if (s.size() < prefix.size()) {
        return false;
    }
    return lowerAscii(s.substr(0, prefix.size())) == lowerAscii(prefix);
}

ParsedPlaylist refused(PlaylistFormat format, std::string text, RefusalReason reason = RefusalReason::Damaged)
{
    ParsedPlaylist out;
    out.format = format;
    out.refusal = std::move(text);
    out.refusalReason = reason;
    return out;
}

// How many trailing components of an entry path a rebase compares.
constexpr std::size_t MaxRebaseTail = 8;

const char *const TooBigText = "This playlist file is larger than 16 MiB, so it was not read. Export the playlist again, or pick another file.";
const char *const LineTooLongText = "This playlist file has a line longer than 32 KiB, so it was not read. Export the playlist again, or pick another file.";
const char *const TooManyText = "This playlist file lists more than 100000 entries, so it was not read. Split it into smaller playlists, or pick another file.";
const char *const NoEntriesText = "This playlist file has no entries. Pick another file, or export the playlist again.";
const char *const Utf16Text =
    "This file looks like UTF-16 text without a byte order mark, which Seabass cannot read. Save the playlist as UTF-8 and pick it again.";
const char *const StreamText = "This playlist points to an internet stream, not to music files. Pick a playlist of files on disk.";

std::string fileStem(std::string_view path)
{
    const std::size_t slash = path.find_last_of("/\\");
    std::string_view name = slash == std::string_view::npos ? path : path.substr(slash + 1);
    const std::size_t dot = name.find_last_of('.');
    if (dot != std::string_view::npos && dot > 0) {
        name = name.substr(0, dot);
    }
    std::string out(name);
    std::replace(out.begin(), out.end(), ';', ',');
    return out;
}

bool isDriveStart(std::string_view s)
{
    return s.size() >= 2 && isAsciiLetter(s[0]) && s[1] == ':';
}

std::vector<std::string> splitSlash(std::string_view s)
{
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= s.size()) {
        std::size_t end = s.find('/', start);  // path-ok: file path on disk, not a playlist path
        if (end == std::string_view::npos) {
            end = s.size();
        }
        if (end > start) {
            out.emplace_back(s.substr(start, end - start));
        }
        start = end + 1;
    }
    return out;
}

// Splits a normalised '/' path into its root text ("/", "C:/", "//srv/share" or
// "") and the components below the root.
struct SplitPath {
    std::string root;
    std::vector<std::string> comps;
};

SplitPath splitRoot(std::string_view path)
{
    SplitPath out;
    std::string_view rest = path;
    if (path.size() >= 3 && path[0] == '/' && path[1] == '/' && path[2] != '/') {  // path-ok: file path on disk, not a playlist path
        std::vector<std::string> all = splitSlash(path);
        out.root = "//";
        std::size_t used = 0;
        if (!all.empty()) {
            out.root += all[0];
            used = 1;
        }
        if (all.size() > 1) {
            out.root += "/" + all[1];
            used = 2;
        }
        out.comps.assign(all.begin() + static_cast<std::ptrdiff_t>(used), all.end());
        return out;
    }
    if (isDriveStart(path)) {
        out.root = std::string(path.substr(0, 2)) + "/";
        rest = path.substr(2);
    } else if (!path.empty() && path[0] == '/') {  // path-ok: file path on disk, not a playlist path
        out.root = "/";
    }
    out.comps = splitSlash(rest);
    return out;
}

std::string joinPath(const std::string &root, const std::vector<std::string> &comps, std::size_t from, std::size_t to)
{
    std::string out = root;
    for (std::size_t i = from; i < to; ++i) {
        if (!out.empty() && out.back() != '/') {
            out += '/';
        }
        out += comps[i];
    }
    return out;
}

std::string normalizedAbsolute(std::string_view path)
{
    return lexicallyJoined(path, "");
}

bool isAbsoluteFile(std::string_view path)
{
    return (!path.empty() && path[0] == '/') || isDriveStart(path);  // path-ok: file path on disk, not a playlist path
}

}  // namespace

std::optional<PlaylistFormat> playlistFormatOf(std::string_view path)
{
    const std::size_t dot = path.find_last_of('.');
    if (dot == std::string_view::npos) {
        return std::nullopt;
    }
    const std::string ext = lowerAscii(path.substr(dot + 1));
    if (ext == "m3u") {
        return PlaylistFormat::M3u;
    }
    if (ext == "m3u8") {
        return PlaylistFormat::M3u8;
    }
    if (ext == "pls") {
        return PlaylistFormat::Pls;
    }
    if (ext == "xspf") {
        return PlaylistFormat::Xspf;
    }
    return std::nullopt;
}

bool isPlaylistFileExtension(std::string_view path)
{
    return playlistFormatOf(path).has_value();
}

DecodedText decodePlaylistText(std::string_view bytes, PlaylistFormat format)
{
    DecodedText out;
    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF && static_cast<unsigned char>(bytes[1]) == 0xBB
        && static_cast<unsigned char>(bytes[2]) == 0xBF) {
        const std::string_view rest = bytes.substr(3);
        if (isValidUtf8(rest)) {
            out.utf8 = std::string(rest);
            out.encoding = TextEncoding::Utf8Bom;
        } else {
            out.utf8 = decodeWindows1252(rest);
            out.encoding = TextEncoding::Windows1252;
            out.guessed = true;
        }
    } else if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFF && static_cast<unsigned char>(bytes[1]) == 0xFE) {
        out.utf8 = decodeUtf16(bytes.substr(2), true);
        out.encoding = TextEncoding::Utf16Le;
    } else if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFE && static_cast<unsigned char>(bytes[1]) == 0xFF) {
        out.utf8 = decodeUtf16(bytes.substr(2), false);
        out.encoding = TextEncoding::Utf16Be;
    } else if (isValidUtf8(bytes)) {
        out.utf8 = std::string(bytes);
        out.encoding = TextEncoding::Utf8;
    } else {
        out.utf8 = decodeWindows1252(bytes);
        out.encoding = TextEncoding::Windows1252;
        // .m3u8 and .xspf promise UTF-8, so a legacy code page there is a guess.
        out.guessed = format == PlaylistFormat::M3u8 || format == PlaylistFormat::Xspf;
    }
    // UTF-16 text without a mark starts with a character and a NUL (or the
    // reverse). Cut at the first NUL it would read as an empty file.
    if (out.encoding != TextEncoding::Utf16Le && out.encoding != TextEncoding::Utf16Be && bytes.size() >= 4
        && ((bytes[0] != '\0' && bytes[1] == '\0' && bytes[2] != '\0') || (bytes[0] == '\0' && bytes[1] != '\0' && bytes[2] == '\0'))) {
        out.looksLikeUtf16 = true;
    }
    // A NUL ends the text (a file padded or truncated by a careless tool).
    const std::size_t nul = out.utf8.find('\0');
    if (nul != std::string::npos) {
        out.utf8.resize(nul);
    }
    return out;
}

ParsedPlaylist parseM3u(std::string_view bytes, PlaylistFormat format)
{
    if (bytes.size() > MaxPlaylistFileBytes) {
        return refused(format, TooBigText, RefusalReason::TooLarge);
    }
    const DecodedText text = decodePlaylistText(bytes, format);
    if (text.looksLikeUtf16) {
        return refused(format, Utf16Text);
    }
    ParsedPlaylist out;
    out.format = format;
    out.encoding = text.encoding;
    out.encodingGuessed = text.guessed;

    std::vector<Line> lines;
    if (!splitLines(text.utf8, lines)) {
        return refused(format, LineTooLongText, RefusalReason::TooLarge);
    }

    std::string pendingTitle;
    int pendingDuration = -1;
    for (const Line &line : lines) {
        const std::string_view body = trimTrailing(line.text);
        if (body.empty()) {
            continue;
        }
        if (body[0] == '#') {
            if (startsWithNoCase(body, "#EXT-X-")) {
                return refused(format, StreamText, RefusalReason::Stream);
            }
            if (startsWithNoCase(body, "#EXTINF:")) {
                const std::string_view rest = body.substr(8);
                const std::size_t comma = rest.find(',');
                const std::string_view secs = trimBoth(rest.substr(0, comma));
                pendingDuration = -1;
                if (!secs.empty() && secs.size() < 9 && std::all_of(secs.begin(), secs.end(), isDigit)) {
                    pendingDuration = std::stoi(std::string(secs));
                }
                pendingTitle = comma == std::string_view::npos ? std::string() : std::string(trimBoth(rest.substr(comma + 1)));
            } else if (startsWithNoCase(body, "#PLAYLIST:")) {
                out.titleTag = std::string(trimBoth(body.substr(10)));
            }
            continue;
        }
        if (out.entries.size() >= MaxPlaylistEntries) {
            return refused(format, TooManyText, RefusalReason::TooLarge);
        }
        PlaylistEntryText entry;
        entry.location = std::string(body);
        entry.displayTitle = std::move(pendingTitle);
        entry.durationSeconds = pendingDuration;
        entry.line = line.number;
        out.entries.push_back(std::move(entry));
        pendingTitle.clear();
        pendingDuration = -1;
    }
    if (out.entries.empty()) {
        out.refusal = NoEntriesText;
        out.refusalReason = RefusalReason::NoEntries;
    }
    return out;
}

ParsedPlaylist parsePls(std::string_view bytes)
{
    if (bytes.size() > MaxPlaylistFileBytes) {
        return refused(PlaylistFormat::Pls, TooBigText, RefusalReason::TooLarge);
    }
    const DecodedText text = decodePlaylistText(bytes, PlaylistFormat::Pls);
    if (text.looksLikeUtf16) {
        return refused(PlaylistFormat::Pls, Utf16Text);
    }
    ParsedPlaylist out;
    out.format = PlaylistFormat::Pls;
    out.encoding = text.encoding;
    out.encodingGuessed = text.guessed;

    std::vector<Line> lines;
    if (!splitLines(text.utf8, lines)) {
        return refused(PlaylistFormat::Pls, LineTooLongText, RefusalReason::TooLarge);
    }

    struct Raw {
        std::string file;
        std::string title;
        int length = -1;
        int line = 0;
        bool hasFile = false;
    };
    std::map<long, Raw> byNumber;
    bool sawHeader = false;
    bool inPlaylist = false;
    bool tooMany = false;
    for (const Line &line : lines) {
        const std::string_view body = trimBoth(line.text);
        if (body.empty() || body[0] == ';' || body[0] == '#') {
            continue;
        }
        if (body[0] == '[') {
            const std::size_t close = body.find(']');
            const std::string name = lowerAscii(trimBoth(body.substr(1, close == std::string_view::npos ? std::string_view::npos : close - 1)));
            inPlaylist = name == "playlist";
            sawHeader = sawHeader || inPlaylist;
            continue;
        }
        if (!inPlaylist) {
            continue;
        }
        const std::size_t eq = body.find('=');
        if (eq == std::string_view::npos) {
            continue;
        }
        const std::string key = lowerAscii(trimBoth(body.substr(0, eq)));
        const std::string_view value = trimBoth(body.substr(eq + 1));
        auto numberAfter = [&](std::string_view prefix) -> long {
            if (key.size() <= prefix.size() || key.compare(0, prefix.size(), prefix) != 0) {
                return -1;
            }
            const std::string digits = key.substr(prefix.size());
            if (digits.size() > 9 || !std::all_of(digits.begin(), digits.end(), isDigit)) {
                return -1;
            }
            return std::stol(digits);
        };
        // Every new number takes a slot, so the cap is met while reading.
        auto slot = [&](long number) -> Raw * {
            if (byNumber.size() >= MaxPlaylistEntries && byNumber.find(number) == byNumber.end()) {
                tooMany = true;
                return nullptr;
            }
            return &byNumber[number];
        };
        if (const long n = numberAfter("file"); n >= 0) {
            if (Raw *raw = slot(n)) {
                raw->file = std::string(value);
                raw->line = line.number;
                raw->hasFile = true;
            }
        } else if (const long t = numberAfter("title"); t >= 0) {
            if (Raw *raw = slot(t)) {
                raw->title = std::string(value);
            }
        } else if (const long l = numberAfter("length"); l >= 0) {
            const bool digits = !value.empty() && value.size() < 9 && std::all_of(value.begin(), value.end(), isDigit);
            if (Raw *raw = slot(l)) {
                raw->length = digits ? std::stoi(std::string(value)) : -1;
            }
        }
        if (tooMany) {
            return refused(PlaylistFormat::Pls, TooManyText, RefusalReason::TooLarge);
        }
    }
    if (!sawHeader) {
        out.refusal = "This file has no [playlist] section, so it is not a playlist. Pick another file.";
        return out;
    }
    for (auto &[number, raw] : byNumber) {
        (void)number;
        if (!raw.hasFile) {
            continue;
        }
        if (out.entries.size() >= MaxPlaylistEntries) {
            return refused(PlaylistFormat::Pls, TooManyText, RefusalReason::TooLarge);
        }
        PlaylistEntryText entry;
        entry.location = std::move(raw.file);
        entry.displayTitle = std::move(raw.title);
        entry.durationSeconds = raw.length;
        entry.line = raw.line;
        out.entries.push_back(std::move(entry));
    }
    if (out.entries.empty()) {
        out.refusal = NoEntriesText;
        out.refusalReason = RefusalReason::NoEntries;
    }
    return out;
}

ParsedPlaylist parsePlaylistBytes(std::string_view bytes, PlaylistFormat format)
{
    if (bytes.size() > MaxPlaylistFileBytes) {
        return refused(format, TooBigText, RefusalReason::TooLarge);
    }
    switch (format) {
    case PlaylistFormat::M3u:
    case PlaylistFormat::M3u8:
        return parseM3u(bytes, format);
    case PlaylistFormat::Pls:
        return parsePls(bytes);
    case PlaylistFormat::Xspf:
        break;
    }
    return refused(format, "This XSPF playlist is read by the file reader, not by the text parser.");
}

std::string percentDecode(std::string_view text)
{
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }
        if (c >= 'A' && c <= 'F') {
            return c - 'A' + 10;
        }
        return -1;
    };
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size() && hex(text[i + 1]) >= 0 && hex(text[i + 2]) >= 0) {
            out += static_cast<char>(hex(text[i + 1]) * 16 + hex(text[i + 2]));
            i += 2;
        } else {
            out += text[i];
        }
    }
    return out;
}

std::string lexicallyJoined(std::string_view folder, std::string_view relative)
{
    std::string combined(folder);
    std::replace(combined.begin(), combined.end(), '\\', '/');
    std::string rel(relative);
    std::replace(rel.begin(), rel.end(), '\\', '/');
    if (!rel.empty()) {
        combined += '/';
        combined += rel;
    }
    const SplitPath split = splitRoot(combined);
    std::vector<std::string> kept;
    for (const std::string &comp : split.comps) {
        if (comp == ".") {
            continue;
        }
        if (comp == "..") {
            if (!kept.empty()) {
                kept.pop_back();
            }  // else: never above the root
            continue;
        }
        kept.push_back(comp);
    }
    return joinPath(split.root, kept, 0, kept.size());
}

namespace {
bool isSlashlessScheme(const std::string &lower)
{
    static const char *const known[] = {"file", "http", "https", "rtsp", "rtmp", "mms", "mmsh", "ftp", "ftps", "sftp",
                                        "spotify", "tidal", "deezer", "soundcloud", "qobuz", "icy", "udp", "tcp"};
    for (const char *k : known) {
        if (lower == k) {
            return true;
        }
    }
    return false;
}
}  // namespace

Location classifyLocation(std::string_view raw)
{
    Location out;
    if (raw.empty()) {
        out.kind = LocationKind::Empty;
        return out;
    }
    // A scheme is two or more characters then ':' (a single letter is a drive).
    // A space right after the colon means "Artist: Title/x.mp3", a folder name.
    std::size_t schemeEnd = 0;
    if (isAsciiLetter(raw[0])) {
        std::size_t i = 1;
        while (i < raw.size() && (isAsciiLetter(raw[i]) || isDigit(raw[i]) || raw[i] == '+' || raw[i] == '-' || raw[i] == '.')) {
            ++i;
        }
        if (i >= 2 && i < raw.size() && raw[i] == ':' && !(i + 1 < raw.size() && (raw[i + 1] == ' ' || raw[i + 1] == '\t'))) {
            // Only "file" and the well known stream schemes may omit the slashes
            // ("http:/x", "spotify:track:..."); "AC:DC/x.mp3" is a folder name.
            const bool slashes = raw.substr(i + 1, 2) == "//";
            if (slashes || isSlashlessScheme(lowerAscii(raw.substr(0, i)))) {
                schemeEnd = i;
            }
        }
    }
    std::string path;
    if (schemeEnd != 0) {
        if (lowerAscii(raw.substr(0, schemeEnd)) != "file") {
            out.kind = LocationKind::Stream;
            out.path = std::string(raw);
            return out;
        }
        std::string rest(raw.substr(schemeEnd + 1));
        std::replace(rest.begin(), rest.end(), '\\', '/');
        if (rest.size() >= 2 && rest[0] == '/' && rest[1] == '/') {  // path-ok: file path on disk, not a playlist path
            const std::size_t slash = rest.find('/', 2);  // path-ok: file path on disk, not a playlist path
            const std::string authority = rest.substr(2, slash == std::string::npos ? std::string::npos : slash - 2);
            const std::string tail = slash == std::string::npos ? std::string() : rest.substr(slash);
            if (authority.empty() || lowerAscii(authority) == "localhost") {
                path = percentDecode(tail);
            } else {
                path = "//" + percentDecode(authority) + percentDecode(tail);
            }
        } else {
            path = percentDecode(rest);
        }
        // "/C:/x.mp3" is a drive path.
        if (path.size() >= 3 && path[0] == '/' && isDriveStart(std::string_view(path).substr(1)) && (path.size() == 3 || path[3] == '/')) {  // path-ok: file path on disk, not a playlist path
            path.erase(0, 1);
        }
    } else {
        path = std::string(raw);
        std::replace(path.begin(), path.end(), '\\', '/');
    }
    // %00 decodes to a NUL, which no path can hold.
    if (path.empty() || path.find('\0') != std::string::npos) {
        out.kind = LocationKind::Empty;
        return out;
    }
    if (path.size() >= 3 && path[0] == '/' && path[1] == '/' && path[2] != '/') {  // path-ok: file path on disk, not a playlist path
        out.kind = LocationKind::Unc;
    } else if (path[0] == '/') {  // path-ok: file path on disk, not a playlist path
        out.kind = LocationKind::PosixAbsolute;
    } else if (isDriveStart(path)) {
        out.kind = LocationKind::WindowsDrive;
        if (path.size() > 2 && path[2] != '/') {  // path-ok: file path on disk, not a playlist path
            path.insert(2, "/");
        }
    } else {
        out.kind = LocationKind::Relative;
    }
    out.path = std::move(path);
    return out;
}

std::vector<std::string> ResolvedPlaylist::members() const
{
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    for (const ResolvedEntry &e : entries) {
        switch (e.match) {
        case EntryMatch::Exact:
        case EntryMatch::Folded:
            if (seen.insert(e.sourceFile).second) {
                out.push_back(e.sourceFile);
            }
            break;
        default:
            break;
        }
    }
    return out;
}

std::vector<std::string> ResolvedPlaylist::checkMembers() const
{
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    for (const std::string &m : members()) {
        seen.insert(m);
    }
    for (const ResolvedEntry &e : entries) {
        if ((e.match == EntryMatch::ViaLink || e.match == EntryMatch::Rebased) && seen.insert(e.sourceFile).second) {
            out.push_back(e.sourceFile);
        }
    }
    return out;
}

bool entryIsOrdinary(EntryMatch match)
{
    return match == EntryMatch::Exact || match == EntryMatch::Folded;
}

bool entryNeedsCheck(EntryMatch match)
{
    return match == EntryMatch::Rebased || match == EntryMatch::ViaLink || match == EntryMatch::Outside || match == EntryMatch::Unsure;
}

std::size_t ResolvedPlaylist::count(EntryMatch match) const
{
    return static_cast<std::size_t>(std::count_if(entries.begin(), entries.end(), [match](const ResolvedEntry &e) { return e.match == match; }));
}

namespace {

class Resolver {
public:
    explicit Resolver(const ResolveFacts &facts)
        : m_facts(facts)
    {
        for (const std::string &c : facts.candidates) {
            m_exact.insert(c);
            m_folded[facts.pathKey(c)].push_back(c);
        }
    }

    // Exact, then folded. Returns false when nothing fits.
    bool lookup(const std::string &path, ResolvedEntry &out) const
    {
        if (m_exact.count(path) != 0) {
            out.match = EntryMatch::Exact;
            out.sourceFile = path;
            return true;
        }
        const auto it = m_folded.find(m_facts.pathKey(path));
        if (it == m_folded.end()) {
            return false;
        }
        if (it->second.size() == 1) {
            out.match = EntryMatch::Folded;
            out.sourceFile = it->second.front();
        } else {
            out.match = EntryMatch::Unsure;
            out.unsureOf = it->second;
        }
        return true;
    }

    // A single candidate for a rebased guess: exact, or folded and unique.
    const std::string *uniqueCandidate(const std::string &path) const
    {
        const auto ex = m_exact.find(path);
        if (ex != m_exact.end()) {
            return &*ex;
        }
        const auto it = m_folded.find(m_facts.pathKey(path));
        if (it != m_folded.end() && it->second.size() == 1) {
            return &it->second.front();
        }
        return nullptr;
    }

    bool viaLink(const std::string &path, ResolvedEntry &out)
    {
        if (!m_facts.canonical || !m_facts.exists || !m_facts.exists(path)) {
            return false;
        }
        if (!m_canonBuilt) {
            for (const std::string &c : m_facts.candidates) {
                if (c.rfind("//", 0) == 0) {  // path-ok: file path on disk, not a playlist path
                    continue;                 // a network share is never asked about
                }
                m_canon.emplace(m_facts.canonical(c), c);  // first candidate wins
            }
            m_canonBuilt = true;
        }
        const auto it = m_canon.find(m_facts.canonical(path));
        if (it == m_canon.end()) {
            return false;
        }
        out.match = EntryMatch::ViaLink;
        out.sourceFile = it->second;
        return true;
    }

private:
    const ResolveFacts &m_facts;
    std::unordered_set<std::string> m_exact;
    std::unordered_map<std::string, std::vector<std::string>> m_folded;
    std::unordered_map<std::string, std::string> m_canon;
    bool m_canonBuilt = false;
};

}  // namespace

ResolvedPlaylist resolvePlaylist(const std::string &playlistFile, const ParsedPlaylist &parsed, const ResolveFacts &facts)
{
    if (!facts.pathKey) {
        throw std::invalid_argument("resolvePlaylist needs facts.pathKey");
    }
    if (!isAbsoluteFile(playlistFile) && !(playlistFile.size() >= 2 && playlistFile[0] == '\\' && playlistFile[1] == '\\')) {
        throw std::invalid_argument("resolvePlaylist needs an absolute playlist file");
    }
    ResolvedPlaylist result;
    result.playlistFile = playlistFile;
    result.name = fileStem(playlistFile);

    std::string folder;
    {
        std::string norm = playlistFile;
        std::replace(norm.begin(), norm.end(), '\\', '/');
        const std::size_t slash = norm.find_last_of('/');  // path-ok: file path on disk, not a playlist path
        folder = slash == std::string::npos ? norm : norm.substr(0, slash == 0 ? 1 : slash);
    }

    Resolver resolver(facts);
    result.entries.reserve(parsed.entries.size());
    std::vector<std::string> paths(parsed.entries.size());  // normalised path per entry
    std::vector<bool> absolute(parsed.entries.size(), false);
    std::vector<bool> unresolved(parsed.entries.size(), false);

    for (std::size_t i = 0; i < parsed.entries.size(); ++i) {
        ResolvedEntry re;
        re.entry = parsed.entries[i];
        const Location loc = classifyLocation(re.entry.location);
        if (loc.kind == LocationKind::Empty) {
            re.match = EntryMatch::Missing;
        } else if (loc.kind == LocationKind::Stream) {
            re.match = EntryMatch::Stream;
        } else if (isPlaylistFileExtension(loc.path)) {
            re.match = EntryMatch::NestedPlaylist;
        } else {
            const bool rel = loc.kind == LocationKind::Relative;
            // "\Music\a.mp3" in a playlist on D: is on D:, not on the drive
            // Seabass was started from.
            const bool ofItsDrive = loc.kind == LocationKind::PosixAbsolute && isDriveStart(folder);
            const std::string path = rel ? lexicallyJoined(folder, loc.path)
                : normalizedAbsolute(ofItsDrive ? folder.substr(0, 2) + loc.path : loc.path);
            paths[i] = path;
            absolute[i] = !rel;
            // A network path is matched against the offered files in memory only: asking the
            // disk about \\server can hang, or hand the person's login to that server.
            const bool network = loc.kind == LocationKind::Unc;
            if (!resolver.lookup(path, re) && (network || !resolver.viaLink(path, re))) {
                if (!network && facts.exists && facts.exists(path)) {
                    re.match = EntryMatch::Outside;
                    re.sourceFile = path;
                    re.sizeBytes = facts.sizeOf ? facts.sizeOf(path) : 0;
                } else {
                    re.match = EntryMatch::Missing;
                    unresolved[i] = true;
                }
            }
        }
        result.entries.push_back(std::move(re));
    }

    // Rebase: the entries came from another computer. Each unresolved absolute
    // entry votes for the foreign prefix its longest (two or more components)
    // tail implies under an offered folder; the winning prefix is applied to
    // every unresolved absolute entry.
    using Key = std::tuple<std::string, std::string, std::size_t>;  // prefix key, root, prefix components
    std::map<Key, std::size_t> votes;
    std::vector<SplitPath> split(parsed.entries.size());
    for (std::size_t i = 0; i < parsed.entries.size(); ++i) {
        if (!unresolved[i] || !absolute[i]) {
            continue;
        }
        split[i] = splitRoot(paths[i]);
        const std::vector<std::string> &comps = split[i].comps;
        for (const std::string &root : facts.roots) {
            const std::string r = normalizedAbsolute(root);
            // Only the last MaxRebaseTail components are compared: the cost
            // stays linear in the path depth.
            for (std::size_t k = std::min(comps.size(), MaxRebaseTail); k >= 2; --k) {
                const std::string target = joinPath(r, comps, comps.size() - k, comps.size());
                if (resolver.uniqueCandidate(target) != nullptr) {
                    const std::size_t pc = comps.size() - k;
                    ++votes[Key{facts.pathKey(joinPath(split[i].root, comps, 0, pc)), r, pc}];
                    break;
                }
            }
        }
    }
    // A tie at the top means the entries disagree about where they came from:
    // no rebase, the entries stay Missing.
    const Key *winner = nullptr;
    std::size_t best = 0;
    bool tie = false;
    for (const auto &[key, n] : votes) {
        if (n > best) {
            best = n;
            winner = &key;
            tie = false;
        } else if (n == best) {
            tie = true;
        }
    }
    const bool lone = parsed.entries.size() == 1;
    if (winner != nullptr && !tie && (best >= 2 || (lone && best >= 1))) {
        const auto &[prefixKey, root, pc] = *winner;
        for (std::size_t i = 0; i < parsed.entries.size(); ++i) {
            if (!unresolved[i] || !absolute[i] || split[i].comps.size() < pc) {
                continue;
            }
            if (facts.pathKey(joinPath(split[i].root, split[i].comps, 0, pc)) != prefixKey) {
                continue;
            }
            const std::string target = joinPath(root, split[i].comps, pc, split[i].comps.size());
            if (const std::string *hit = resolver.uniqueCandidate(target)) {
                result.entries[i].match = EntryMatch::Rebased;
                result.entries[i].sourceFile = *hit;
            }
        }
    }

    // The same file twice: the second is a Duplicate. Nothing is dropped.
    std::unordered_set<std::string> seen;
    for (ResolvedEntry &e : result.entries) {
        switch (e.match) {
        case EntryMatch::Exact:
        case EntryMatch::Folded:
        case EntryMatch::ViaLink:
        case EntryMatch::Rebased:
            if (!seen.insert(e.sourceFile).second) {
                e.match = EntryMatch::Duplicate;
            }
            break;
        default:
            break;
        }
    }
    return result;
}

std::string uniquePlaylistName(const std::string &wanted, const std::set<std::string> &takenKeys,
                               const std::function<std::string(const std::string &)> &pathKey)
{
    if (takenKeys.count(pathKey(wanted)) == 0) {
        return wanted;
    }
    for (int n = 2;; ++n) {
        const std::string name = wanted + " (" + std::to_string(n) + ")";
        if (takenKeys.count(pathKey(name)) == 0) {
            return name;
        }
    }
}

}  // namespace seabass::domain
