// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/playlist_file_reader.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>

#include <QByteArray>
#include <QString>
#include <QXmlStreamReader>

#include "application/use_cases/fill_file_sizes.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure
{

namespace
{

namespace fs = std::filesystem;

const char *const TooBigText = "This playlist file is larger than 16 MiB, so it was not read. Export the playlist again, or pick another file.";
const char *const LineTooLongText = "This playlist file has a text longer than 32 KiB, so it was not read. Export the playlist again, or pick another file.";
const char *const TooManyText = "This playlist file lists more than 100000 entries, so it was not read. Split it into smaller playlists, or pick another file.";
const char *const NoEntriesText = "This playlist file has no entries. Pick another file, or export the playlist again.";
const char *const NotXmlText = "This XSPF file is not valid XML, so it was not read. Export the playlist again, or pick another file.";
const char *const NotXspfText = "This XML file is not an XSPF playlist. Pick another file.";
const char *const DtdText =
    "This XSPF file declares a DTD or an entity, which Seabass does not read. Export the playlist again without it, or pick another file.";
const char *const NotRegularText = "This is not a playlist file Seabass can read (it is a folder, a pipe or a device). Pick another file.";
const char *const UnreadableText = "This playlist file could not be read. Check that it is still there, then pick it again.";
const char *const ChangedText = "This playlist file changed or disappeared while it was read, so it was not used. Pick it again.";

using domain::RefusalReason;

domain::ParsedPlaylist refusedXspf(std::string text, RefusalReason reason = RefusalReason::Damaged)
{
    domain::ParsedPlaylist out;
    out.format = domain::PlaylistFormat::Xspf;
    out.refusal = std::move(text);
    out.refusalReason = reason;
    return out;
}

// A name that has no scheme is a relative reference: its %xx are bytes of
// the path. One with a scheme is left to classifyLocation(), which decodes
// file: URLs and keeps every other URL as written.
std::string locationText(const std::string &raw)
{
    const std::size_t colon = raw.find(':');
    const bool scheme = colon != std::string::npos && colon >= 2
        && std::all_of(raw.begin(), raw.begin() + static_cast<std::ptrdiff_t>(colon), [](char c) {
               return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
           });
    if (scheme) {
        return raw;
    }
    return domain::percentDecode(raw);
}

std::string trimmed(const std::string &text)
{
    const auto isSpace = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    std::size_t b = 0;
    std::size_t e = text.size();
    while (b < e && isSpace(text[b])) {
        ++b;
    }
    while (e > b && isSpace(text[e - 1])) {
        --e;
    }
    return text.substr(b, e - b);
}

bool isRegularFile(const fs::path &p)
{
    std::error_code ec;
    const fs::file_status st = fs::status(longPathSafe(p), ec);
    return !ec && st.type() == fs::file_type::regular;
}

}  // namespace

domain::ParsedPlaylist parseXspf(std::string_view bytes)
{
    if (bytes.size() > domain::MaxPlaylistFileBytes) {
        return refusedXspf(TooBigText, RefusalReason::TooLarge);
    }
    // Element names are matched by local name: XML namespaces and xml:base are
    // not interpreted, and a relative location is always relative to the
    // playlist file itself, never to an xml:base.
    QXmlStreamReader xml;
    xml.addData(QByteArray(bytes.data(), static_cast<qsizetype>(bytes.size())));

    domain::ParsedPlaylist out;
    out.format = domain::PlaylistFormat::Xspf;

    std::vector<QString> stack;
    bool haveLocation = false;  // for the current <track>
    bool haveTitle = false;     // for the current <track>
    domain::PlaylistEntryText current;
    bool inTrack = false;
    bool haveTitleTag = false;

    // Bytes of UTF-8, the unit the m3u and pls readers count in, not UTF-16 units.
    const auto tooLong = [](const QString &text) { return static_cast<std::size_t>(text.toUtf8().size()) > domain::MaxPlaylistLineBytes; };

    while (!xml.atEnd()) {
        const QXmlStreamReader::TokenType token = xml.readNext();
        switch (token) {
        case QXmlStreamReader::DTD:
        case QXmlStreamReader::EntityReference:
            return refusedXspf(DtdText);
        case QXmlStreamReader::StartElement: {
            const QString name = xml.name().toString();
            if (stack.empty() && name != QLatin1String("playlist")) {
                return refusedXspf(NotXspfText);
            }
            const bool atPlaylist = stack.size() == 1;
            const bool atTrack = stack.size() == 3 && stack[1] == QLatin1String("trackList") && stack[2] == QLatin1String("track");
            if (atPlaylist && name == QLatin1String("title") && !haveTitleTag) {
                const QString text = xml.readElementText(QXmlStreamReader::SkipChildElements);
                if (tooLong(text)) {
                    return refusedXspf(LineTooLongText, RefusalReason::TooLarge);
                }
                out.titleTag = trimmed(text.toUtf8().toStdString());
                haveTitleTag = true;
                continue;  // readElementText consumed the end element
            }
            if (stack.size() == 2 && stack[1] == QLatin1String("trackList") && name == QLatin1String("track")) {
                inTrack = true;
                haveLocation = false;
                haveTitle = false;
                current = domain::PlaylistEntryText{};
                current.line = static_cast<int>(xml.lineNumber());
            } else if (atTrack && inTrack) {
                const bool wantLocation = name == QLatin1String("location") && !haveLocation;
                const bool wantTitle = name == QLatin1String("title") && !haveTitle;
                const bool wantDuration = name == QLatin1String("duration");
                if (wantLocation || wantTitle || wantDuration) {
                    const QString text = xml.readElementText(QXmlStreamReader::SkipChildElements);
                    if (xml.hasError()) {
                        return refusedXspf(NotXmlText);
                    }
                    if (tooLong(text)) {
                        return refusedXspf(LineTooLongText, RefusalReason::TooLarge);
                    }
                    const std::string utf8 = trimmed(text.toUtf8().toStdString());
                    if (wantLocation) {
                        haveLocation = true;
                        current.location = locationText(utf8);
                    } else if (wantTitle) {
                        haveTitle = true;
                        current.displayTitle = utf8;
                    } else if (!utf8.empty() && utf8.size() < 12 && std::all_of(utf8.begin(), utf8.end(), [](char c) { return c >= '0' && c <= '9'; })) {
                        current.durationSeconds = static_cast<int>(std::stoll(utf8) / 1000);
                    }
                    continue;
                }
            }
            stack.push_back(name);
            break;
        }
        case QXmlStreamReader::EndElement:
            if (!stack.empty()) {
                const bool closesTrack = stack.size() == 3 && stack[2] == QLatin1String("track") && stack[1] == QLatin1String("trackList");
                stack.pop_back();
                if (closesTrack && inTrack) {
                    inTrack = false;
                    if (!current.location.empty()) {
                        if (out.entries.size() >= domain::MaxPlaylistEntries) {
                            return refusedXspf(TooManyText, RefusalReason::TooLarge);
                        }
                        out.entries.push_back(std::move(current));
                    } else {
                        ++out.entriesWithoutFile;
                    }
                }
            }
            break;
        default:
            break;
        }
    }
    if (xml.hasError()) {
        return refusedXspf(NotXmlText);
    }
    if (out.entries.empty()) {
        return refusedXspf(NoEntriesText, RefusalReason::NoEntries);
    }
    return out;
}

domain::ParsedPlaylist readPlaylistFile(const std::string &utf8Path, const std::function<void()> &afterRead)
{
    const std::optional<domain::PlaylistFormat> format = domain::playlistFormatOf(utf8Path);
    domain::ParsedPlaylist refusal;
    refusal.format = format.value_or(domain::PlaylistFormat::M3u);
    if (!format) {
        refusal.refusal = "This is not a playlist file (m3u, m3u8, pls or xspf). Pick another file.";
        return refusal;
    }
    const fs::path path = longPathSafe(pathFromUtf8(utf8Path));
    std::error_code ec;
    const fs::file_status st = fs::status(path, ec);
    if (ec || st.type() == fs::file_type::not_found) {
        refusal.refusal = UnreadableText;
        refusal.refusalReason = RefusalReason::NotReadable;
        return refusal;
    }
    if (st.type() != fs::file_type::regular) {
        refusal.refusal = NotRegularText;
        return refusal;
    }
    const std::uintmax_t sizeBefore = fs::file_size(path, ec);
    if (ec) {
        refusal.refusal = UnreadableText;
        refusal.refusalReason = RefusalReason::NotReadable;
        return refusal;
    }
    if (sizeBefore > domain::MaxPlaylistFileBytes) {
        refusal.refusal = TooBigText;
        refusal.refusalReason = RefusalReason::TooLarge;
        return refusal;
    }
    const fs::file_time_type timeBefore = fs::last_write_time(path, ec);

    std::string bytes;
    {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            refusal.refusal = UnreadableText;
            refusal.refusalReason = RefusalReason::NotReadable;
            return refusal;
        }
        // One byte past the cap, so a file that grew past it is noticed.
        bytes.resize(domain::MaxPlaylistFileBytes + 1);
        in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        bytes.resize(static_cast<std::size_t>(in.gcount()));
    }
    if (afterRead) {
        afterRead();
    }
    if (bytes.size() > domain::MaxPlaylistFileBytes) {
        refusal.refusal = TooBigText;
        refusal.refusalReason = RefusalReason::TooLarge;
        return refusal;
    }
    std::error_code ec2;
    const std::uintmax_t sizeAfter = fs::file_size(path, ec2);
    std::error_code ec3;
    const fs::file_time_type timeAfter = fs::last_write_time(path, ec3);
    if (ec2 || ec3 || sizeAfter != sizeBefore || bytes.size() != sizeBefore || (!ec && timeAfter != timeBefore)) {
        refusal.refusal = ChangedText;
        refusal.refusalReason = RefusalReason::NotReadable;
        return refusal;
    }
    if (*format == domain::PlaylistFormat::Xspf) {
        return parseXspf(bytes);
    }
    return domain::parsePlaylistBytes(bytes, *format);
}

domain::ResolveFacts diskResolveFacts(std::vector<std::string> candidates, std::vector<std::string> roots,
                                      std::function<std::string(const std::string &)> pathKey,
                                      std::function<void(const std::string &)> asked)
{
    domain::ResolveFacts facts;
    facts.candidates = std::move(candidates);
    facts.roots = std::move(roots);
    facts.pathKey = std::move(pathKey);
    const auto isNetwork = [](const std::string &p) { return p.rfind("//", 0) == 0 || p.rfind("\\\\", 0) == 0; };
    // A missing folder is asked once, not once per entry in it: that keeps a
    // sleeping disk or an automount from being asked 10,000 times. The answer
    // is shared by the three questions below.
    struct FolderMemory {
        std::mutex lock;
        std::map<std::string, bool> present;
    };
    const auto folders = std::make_shared<FolderMemory>();
    // False: the folder holding p is known to be missing, so p is too.
    const auto folderHolds = [asked, folders](const std::string &p) {
#ifdef _WIN32
        const std::size_t cut = p.find_last_of("/\\");
#else
        // A backslash is part of a name here, not a separator.
        const std::size_t cut = p.find_last_of('/');  // path-ok: a file path on disk
#endif
        if (cut == std::string::npos || cut == 0) {
            return true;  // no folder part to ask about
        }
        const std::string folder = p.substr(0, cut);
        const std::lock_guard<std::mutex> guard(folders->lock);
        const auto known = folders->present.find(folder);
        if (known != folders->present.end()) {
            return known->second;
        }
        if (asked) {
            asked(folder);
        }
        std::error_code ec;
        const bool here = fs::is_directory(longPathSafe(pathFromUtf8(folder)), ec);
        folders->present.emplace(folder, here);
        return here;
    };
    facts.exists = [asked, isNetwork, folderHolds](const std::string &p) {
        if (isNetwork(p) || !folderHolds(p)) {
            return false;
        }
        if (asked) {
            asked(p);
        }
        return isRegularFile(pathFromUtf8(p));
    };
    facts.canonical = [asked, isNetwork, folderHolds](const std::string &p) -> std::string {
        if (isNetwork(p) || !folderHolds(p)) {
            return {};
        }
        if (asked) {
            asked(p);
        }
        std::error_code ec;
        const fs::path resolved = linkResolved(longPathSafe(pathFromUtf8(p)), ec);
        return ec ? std::string() : pathToGenericUtf8(resolved);
    };
    facts.sizeOf = [asked, isNetwork, folderHolds](const std::string &p) -> std::uint64_t {
        if (isNetwork(p) || !folderHolds(p)) {
            return 0;
        }
        if (asked) {
            asked(p);
        }
        return application::fileSizeOnDisk(p).value_or(0);
    };
    return facts;
}

}  // namespace seabass::infrastructure
