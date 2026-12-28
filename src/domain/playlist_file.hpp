// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

// Reading playlist files (m3u, m3u8, pls) and finding the files they name
// (#461). Pure: bytes in, text out, with every fact about the disk handed
// in by the caller, so nothing here touches a filesystem, Qt or a stick.
//
// The parser never trusts a file. A playlist is something a person copied
// from another computer, another program, sometimes another decade, so
// each limit below turns a broken or hostile file into a plain refusal
// text instead of a crash or an hour of work.
namespace seabass::domain {

enum class PlaylistFormat { M3u, M3u8, Pls, Xspf };

// The format a file name says it is, by extension in any case. Empty for
// every other file.
std::optional<PlaylistFormat> playlistFormatOf(std::string_view path);

// True for the four playlist extensions. An entry that names such a file
// is a playlist inside a playlist and is never followed.
bool isPlaylistFileExtension(std::string_view path);

enum class TextEncoding { Utf8, Utf8Bom, Utf16Le, Utf16Be, Windows1252 };

struct DecodedText {
    std::string utf8;
    TextEncoding encoding = TextEncoding::Utf8;
    // True when the bytes were not valid UTF-8 although the format says
    // they should be (an .m3u8 or .xspf written in a legacy code page).
    bool guessed = false;
    // True when the bytes look like UTF-16 text without a byte order mark.
    // The text is not usable then; the parsers refuse with a hint.
    bool looksLikeUtf16 = false;
};

// Bytes to UTF-8. A byte order mark wins, but UTF-8 after a mark is still
// checked: invalid bytes there are read as Windows-1252. Without a mark,
// .m3u8 and .xspf are UTF-8; .m3u and .pls are UTF-8 when the bytes are valid
// UTF-8 and Windows-1252 otherwise. A NUL ends the text.
DecodedText decodePlaylistText(std::string_view bytes, PlaylistFormat format);

struct PlaylistEntryText {
    std::string location;       // as written in the file, decoded to UTF-8
    std::string displayTitle;   // #EXTINF / TitleN text, for the "not found" list
    int line = 0;               // 1-based line in the decoded text (pls: the FileN line)
    int durationSeconds = -1;   // #EXTINF / LengthN, -1 when absent or unreadable
};

inline constexpr std::size_t MaxPlaylistFileBytes = 16u * 1024 * 1024;
inline constexpr std::size_t MaxPlaylistLineBytes = 32u * 1024;
inline constexpr std::size_t MaxPlaylistEntries = 100000;

// Why a whole file is refused, for a page with words of its own.
enum class RefusalReason { Damaged, TooLarge, Stream, NoEntries, NotReadable };

struct ParsedPlaylist {
    PlaylistFormat format = PlaylistFormat::M3u;
    TextEncoding encoding = TextEncoding::Utf8;
    bool encodingGuessed = false;
    std::string titleTag;                    // #PLAYLIST or xspf <title>, display only
    std::vector<PlaylistEntryText> entries;  // file order (pls: by N)
    // Items the file lists that name no file at all (an xspf track without
    // a location). They are not entries; the count lets the import say so.
    std::size_t entriesWithoutFile = 0;
    // Non-empty: the whole file is refused, with a sentence a person can
    // read (too large, a line too long, too many entries, an internet
    // stream, no entries). Entries are empty then.
    std::string refusal;
    RefusalReason refusalReason = RefusalReason::Damaged;
};

ParsedPlaylist parseM3u(std::string_view bytes, PlaylistFormat format);  // M3u or M3u8
ParsedPlaylist parsePls(std::string_view bytes);
// By format. Xspf is not parsed here (it needs an XML reader, which the
// infrastructure file reader has): asking for it gives a refusal that says so.
ParsedPlaylist parsePlaylistBytes(std::string_view bytes, PlaylistFormat format);

enum class LocationKind { Relative, PosixAbsolute, WindowsDrive, Unc, FileUrl, Stream, Empty };

struct Location {
    LocationKind kind = LocationKind::Empty;
    // '/' separators; percent-decoded for file: URLs only. A file: URL is
    // reported as what its path is (PosixAbsolute, WindowsDrive, Unc, or
    // Relative for "file:a/b.mp3"); FileUrl itself is never returned.
    std::string path;
};
Location classifyLocation(std::string_view raw);

// "%20" to " ". An invalid or truncated %xx is kept as written.
std::string percentDecode(std::string_view text);

// '/' paths: folder + relative, "." and ".." collapsed lexically and never
// above the root ("/", "C:/", "//server/share").
std::string lexicallyJoined(std::string_view folder, std::string_view relative);

enum class EntryMatch {
    Exact,
    Folded,
    ViaLink,
    Rebased,
    Outside,
    Missing,
    Unsure,
    Stream,
    Duplicate,
    NestedPlaylist,  // names another playlist file: never followed, always counted
};

struct ResolvedEntry {
    PlaylistEntryText entry;
    EntryMatch match = EntryMatch::Missing;
    // The candidate (Exact..Rebased), the disk path (Outside), the file
    // the first occurrence resolved to (Duplicate); otherwise empty.
    std::string sourceFile;
    std::uint64_t sizeBytes = 0;        // Outside only
    std::vector<std::string> unsureOf;  // Unsure: the candidates that fit
};

// Ordinary: found in the import's own files by name alone (Exact, Folded).
// Needs a check: found, but not by name alone, or not in the import at all
// (Rebased, ViaLink, Outside, Unsure). A dialog marks those, and never
// offers them as ordinary entries.
bool entryIsOrdinary(EntryMatch match);
bool entryNeedsCheck(EntryMatch match);

struct ResolveFacts {
    std::vector<std::string> candidates;  // the import's files, absolute, '/' separators
    std::vector<std::string> roots;       // offered folders (rebase targets)
    std::function<std::string(const std::string &)> pathKey;      // normalizedPathKey; required
    std::function<bool(const std::string &)> exists;              // may be empty: nothing exists outside
    std::function<std::string(const std::string &)> canonical;    // may be empty: no link step
    std::function<std::uint64_t(const std::string &)> sizeOf;     // for Outside; may be empty (0)
};

struct ResolvedPlaylist {
    std::string playlistFile;
    std::string name;                     // file stem, ';' -> ','
    std::vector<ResolvedEntry> entries;   // file order, one per entry text: nothing is dropped
    // sourceFile of the ordinary entries (Exact, Folded), first occurrences only, in order.
    std::vector<std::string> members() const;
    // sourceFile of the ViaLink and Rebased entries (files of the import that
    // need a check), first occurrences only, in order, none already in members().
    std::vector<std::string> checkMembers() const;
    // How many entries ended as this. Over every EntryMatch the counts add
    // up to entries.size(), which is the parsed entry total.
    std::size_t count(EntryMatch match) const;
};

// Resolution order, each step exact before folded: relative joins the
// playlist's folder; stream and nested playlist are set aside; exact; folded
// by pathKey (two fits: Unsure); through a link; outside the import; rebased
// from another computer's prefix; missing. The same file twice: the second
// is Duplicate.
// Throws std::invalid_argument without pathKey or with a relative playlistFile.
ResolvedPlaylist resolvePlaylist(const std::string &playlistFile, const ParsedPlaylist &parsed,
                                 const ResolveFacts &facts);

// "Name", "Name (2)", ...: the first not in takenKeys, compared by pathKey.
std::string uniquePlaylistName(const std::string &wanted, const std::set<std::string> &takenKeys,
                               const std::function<std::string(const std::string &)> &pathKey);

}  // namespace seabass::domain
