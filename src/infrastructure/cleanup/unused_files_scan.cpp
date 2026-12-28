// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/cleanup/unused_files_scan.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <stdexcept>
#include <tuple>

#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_player_stub.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"

namespace seabass::infrastructure::cleanup
{

namespace
{

namespace fs = std::filesystem;

constexpr const char *kAnalysisPrefix = "/pioneer/usbanlz/";
constexpr const char *kArtworkPrefix = "/pioneer/artwork/";
constexpr const char *kWriteTempSuffix = ".tmp-seabass-write";

constexpr std::array<const char *, 6> kReferencedExtensions = {".dat", ".ext", ".2ex", ".jpg", ".jpeg", ".png"};

std::string lowered(std::string text)
{
    for (char &c : text) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return text;
}

bool endsWith(const std::string &text, const std::string &suffix)
{
    return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool startsWith(const std::string &text, const std::string &prefix)
{
    return text.compare(0, prefix.size(), prefix) == 0;
}

bool isTokenChar(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-' || c == '/';  // path-ok: file names in a database, not a playlist
}

// A path cut at its extension: the first of the known ones (a name glued
// to what follows it in a binary file, even to another path, is cut there
// too: no folder of these libraries is named like an extension).
std::string stemOf(const std::string &lowerPath)
{
    std::size_t cut = std::string::npos;
    for (const char *extension : kReferencedExtensions) {
        const std::size_t at = lowerPath.find(extension);
        if (at != std::string::npos && at > 0) {
            cut = std::min(cut, at);
        }
    }
    std::string stem = cut == std::string::npos ? lowerPath : lowerPath.substr(0, cut);
    while (!stem.empty() && stem.back() == '.') {
        stem.pop_back();
    }
    return stem;
}

bool readBytes(const fs::path &file, std::string &bytes)
{
    std::ifstream in(longPathSafe(fs::absolute(file)), std::ios::binary);
    if (!in) {
        return false;
    }
    bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return !in.bad();
}

bool existsOrSay(const fs::path &file, bool &failed)
{
    std::error_code ec;
    const bool exists = fs::exists(file, ec);
    failed = failed || static_cast<bool>(ec);
    return exists && !ec;
}

struct Walked
{
    std::vector<fs::path> files;
    bool incomplete = false;
    bool rootIsLink = false;
};

Walked walkFiles(const fs::path &root, const application::CancellationToken &cancel)
{
    Walked walked;
    std::error_code ec;
    const FolderKind rootKind = folderKind(root, ec);
    if (ec || rootKind != FolderKind::RealFolder) {
        walked.incomplete = true;
        walked.rootIsLink = !ec && rootKind == FolderKind::Link;
        return walked;
    }
    std::vector<fs::path> pending{root};
    while (!pending.empty()) {
        cancel.throwIfCancelled();
        const fs::path directory = pending.back();
        pending.pop_back();
        std::error_code openEc;
        DirectoryReader reader(directory, openEc);
        if (openEc) {
            walked.incomplete = true;
            continue;
        }
        fs::path child;
        std::error_code nextEc;
        while (reader.next(child, nextEc)) {
            cancel.throwIfCancelled();
            std::error_code statEc;
            const fs::file_status status = fs::symlink_status(child, statEc);
            if (statEc) {
                walked.incomplete = true;
                continue;
            }
            if (fs::is_symlink(status)) {
                continue;  // never followed, never reported
            }
            if (fs::is_directory(status)) {
                std::error_code kindEc;
                const FolderKind kind = folderKind(child, kindEc);
                if (kindEc) {
                    walked.incomplete = true;
                } else if (kind == FolderKind::RealFolder) {
                    pending.push_back(child);
                }
                continue;
            }
            std::error_code linkEc;
            if (!fs::is_regular_file(status) || isLink(child, linkEc) || linkEc) {
                walked.incomplete = walked.incomplete || static_cast<bool>(linkEc);
                continue;
            }
            walked.files.push_back(child);
        }
        if (nextEc) {
            walked.incomplete = true;
        }
    }
    return walked;
}

}  // namespace

std::string referenceStem(const std::string &path)
{
    std::string lower = lowered(path);
    for (char &c : lower) {
        c = c == '\\' ? '/' : c;
    }
    if (lower.empty() || lower.front() != '/') {
        lower.insert(lower.begin(), '/');
    }
    return stemOf(lower);
}

std::vector<std::string> referencedStemsInBytes(const std::string &bytes)
{
    // UTF-16 strings read as ASCII once their zero bytes are gone, and what
    // glues on the end is cut at the extension: a superset of what the file
    // names, which only ever keeps more files.
    std::string text;
    text.reserve(bytes.size());
    for (const char c : bytes) {
        if (c != '\0') {
            text += (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : (c == '\\' ? '/' : c);
        }
    }
    std::set<std::string> stems;
    for (const char *prefix : {kAnalysisPrefix, kArtworkPrefix}) {
        for (std::size_t at = text.find(prefix); at != std::string::npos; at = text.find(prefix, at + 1)) {
            std::size_t end = at;
            while (end < text.size() && isTokenChar(text[end])) {
                ++end;
            }
            stems.insert(stemOf(text.substr(at, end - at)));
        }
    }
    return {stems.begin(), stems.end()};
}

UnusedFilesScan scanUnusedFiles(const std::string &stickRoot, const std::vector<std::string> &failedCatalogs,
                                const application::CancellationToken &cancel, std::int64_t tempGraceSeconds)
{
    UnusedFilesScan scan;
    if (!failedCatalogs.empty()) {
        std::string names;
        for (const std::string &name : failedCatalogs) {
            names += (names.empty() ? "" : ", ") + name;
        }
        scan.refusal = "This stick has a " + names
                       + " database that could not be read, so which files it still needs is unknown. Nothing is "
                         "offered.";
        return scan;
    }

    const fs::path root = pathFromUtf8(stickRoot);
    const fs::path pioneer = root / "PIONEER";
    std::error_code ec;
    const FolderKind pioneerKind = folderKind(pioneer, ec);
    if (!ec && pioneerKind == FolderKind::Other) {
        scan.usable = true;  // no PIONEER folder: nothing of this kind here
        return scan;
    }
    if (ec || pioneerKind != FolderKind::RealFolder) {
        scan.refusal = "The PIONEER folder on this stick is a link or cannot be read, so nothing is offered.";
        return scan;
    }

    // Who says what is used.
    std::set<std::string> used;
    bool probeFailed = false;
    const fs::path pdb = pioneer / "rekordbox" / "export.pdb";
    const fs::path pdbExt = pioneer / "rekordbox" / "exportExt.pdb";
    const std::string oneLibraryDb = onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneer));
    const bool hasPdb = existsOrSay(pdb, probeFailed);
    const bool hasPdbExt = existsOrSay(pdbExt, probeFailed);
    const bool hasOneLibrary = existsOrSay(pathFromUtf8(oneLibraryDb), probeFailed);
    if (probeFailed) {
        scan.refusal = "The libraries on this stick could not be looked for, so nothing is offered.";
        return scan;
    }
    if (!hasPdb && !hasOneLibrary) {
        scan.usable = true;  // no library that names such files: nothing is claimed
        scan.notes.push_back("No rekordbox library on this stick names analysis files, so none is listed.");
        return scan;
    }
    for (const auto &[present, file, name] :
         {std::tuple<bool, fs::path, const char *>{hasPdb, pdb, "export.pdb"},
          {hasPdbExt, pdbExt, "exportExt.pdb"}}) {
        if (!present) {
            continue;
        }
        std::string bytes;
        if (!readBytes(file, bytes) || bytes.empty()) {
            scan.refusal = std::string(name) + " could not be read, so which files it names is unknown. Nothing is offered.";
            return scan;
        }
        const std::vector<std::string> byteStems = referencedStemsInBytes(bytes);
        for (const std::string &stem : byteStems) {
            used.insert(stem);
        }
        // export.pdb as the reader parses it must agree with the bytes: a
        // file cut short parses to fewer rows, and the stems the parse finds
        // must all be among those the bytes name. Where they do not agree
        // the file is not whole, and nothing is offered.
        if (file == pdb) {
            try {
                rekordbox::KaitaiRekordboxReader reader(pathToUtf8(pioneer));
                const std::set<std::string> named(byteStems.begin(), byteStems.end());
                const auto mustBeNamed = [&](const std::string &spelled, const char *what) {
                    // The row's path relative to the stick: the reader joins it to the stick's root, whose own
                    // names may hold a PIONEER (a stick labelled so, a Windows drive path), so the root is cut
                    // off by its length and only without it a "/pioneer/" is looked for, the last one.
                    std::string lower = lowered(spelled);
                    for (char &c : lower) {
                        c = c == '\\' ? '/' : c;
                    }
                    std::string rootPrefix = lowered(pathToUtf8(root));
                    for (char &c : rootPrefix) {
                        c = c == '\\' ? '/' : c;
                    }
                    while (!rootPrefix.empty() && rootPrefix.back() == '/') {
                        rootPrefix.pop_back();
                    }
                    std::string relative = lower;
                    if (!rootPrefix.empty() && startsWith(lower, rootPrefix + "/")) {  // path-ok: a stick root prefix of a file path
                        relative = lower.substr(rootPrefix.size());
                    } else if (const std::size_t from = lower.rfind("/pioneer/"); from != std::string::npos) {
                        relative = lower.substr(from);
                    }
                    const std::string stem = referenceStem(relative);
                    used.insert(stem);
                    if (named.count(stem) == 0) {
                        scan.refusal = std::string("export.pdb names ") + what
                                       + " its bytes do not hold, so it is not whole. Nothing is offered.";
                        return false;
                    }
                    return true;
                };
                for (const domain::Track &track : reader.readAll()) {
                    // A row whose analysis path or artwork row does not
                    // read names files of its own that no scan can see
                    // (#508): any of them may be one of those.
                    if (track.cuesDamaged && track.analysisFile.empty()) {
                        scan.refusal = "A track's analysis path in export.pdb could not be read, because its entry "
                                       "is damaged, so which files it uses is unknown. Nothing is offered. Export "
                                       "your library from rekordbox again.";
                        return scan;
                    }
                    if (track.artworkUnread) {
                        scan.refusal = "A track's cover in export.pdb could not be read, because its entry is "
                                       "damaged, so which image it uses is unknown. Nothing is offered. Export your "
                                       "library from rekordbox again.";
                        return scan;
                    }
                    if (!track.analysisFile.empty() && !mustBeNamed(track.analysisFile, "an analysis file")) {
                        return scan;
                    }
                    if (!track.artworkPath.empty() && !mustBeNamed(track.artworkPath, "an artwork image")) {
                        return scan;
                    }
                }
            } catch (const domain::CatalogDamaged &e) {
                // Its own sentences, with what to do (#508).
                scan.refusal = std::string("Which files export.pdb names is unknown, so nothing is offered: ") + e.what();
                return scan;
            } catch (const std::exception &e) {
                scan.refusal = std::string("export.pdb could not be read as a database (") + e.what()
                               + "), so which files it names is unknown. Nothing is offered.";
                return scan;
            }
        }
        scan.consulted.push_back(name);
    }
    // Engine: a rekordbox import stores its covers in m.db by their place under PIONEER, so a file there
    // can be used by Engine and by nothing else. Any string of m.db naming such a place counts; an m.db that
    // cannot be read refuses.
    {
        const fs::path engineLibrary = root / "Engine Library";
        bool engineProbeFailed = false;
        const bool hasEngine = existsOrSay(engineLibrary / "Database2" / "m.db", engineProbeFailed)
                               || existsOrSay(engineLibrary / "m.db", engineProbeFailed);
        if (engineProbeFailed) {
            scan.refusal = "The Engine library on this stick could not be looked for, so nothing is offered.";
            return scan;
        }
        if (hasEngine) {
            try {
                for (const std::string &text : engine::enginePioneerPathStrings(pathToUtf8(engineLibrary))) {
                    for (const std::string &stem : referencedStemsInBytes(text)) {
                        used.insert(stem);
                    }
                }
                scan.consulted.push_back("m.db");
            } catch (const std::exception &e) {
                scan.refusal = std::string("The Engine library's m.db could not be read (") + e.what()
                               + "), so which files it names is unknown. Nothing is offered.";
                return scan;
            }
        }
    }
    if (hasOneLibrary) {
        try {
            const auto references = onelibrary::oneLibraryFileReferences(pathToUtf8(pioneer));
            for (const std::string &path : references.analysisPaths) {
                used.insert(referenceStem(path));
            }
            for (const std::string &path : references.imagePaths) {
                used.insert(referenceStem(path));
            }
            scan.consulted.push_back("exportLibrary.db");
        } catch (const std::exception &e) {
            scan.refusal = std::string("exportLibrary.db could not be read (") + e.what()
                           + "), so which files it names is unknown. Nothing is offered.";
            return scan;
        }
    }
    cancel.throwIfCancelled();

    bool anyAnalysisUsed = false;
    bool anyArtworkUsed = false;
    for (const std::string &stem : used) {
        anyAnalysisUsed = anyAnalysisUsed || startsWith(stem, kAnalysisPrefix);
        anyArtworkUsed = anyArtworkUsed || startsWith(stem, kArtworkPrefix);
    }

    // What is on the stick.
    Walked walked = walkFiles(pioneer, cancel);
    if (walked.rootIsLink) {
        scan.refusal = "The PIONEER folder on this stick is a link, so nothing is offered.";
        return scan;
    }
    Walked engine = walkFiles(root / "Engine Library", cancel);
    scan.walkIncomplete = walked.incomplete;  // Engine Library may simply be absent
    for (fs::path &file : engine.files) {
        walked.files.push_back(std::move(file));
    }

    struct Candidate
    {
        UnusedFile file;
        std::string stem;
    };
    std::vector<Candidate> analysis;
    std::vector<Candidate> artwork;
    for (const fs::path &file : walked.files) {
        cancel.throwIfCancelled();
        std::string relative = pathToGenericUtf8(file.lexically_relative(root));
        const std::string lower = lowered(relative);
        std::error_code sizeEc;
        const std::uintmax_t size = fs::file_size(file, sizeEc);
        if (sizeEc) {
            scan.walkIncomplete = true;
            continue;
        }
        UnusedFile entry;
        entry.relativePath = relative;
        entry.bytes = size;
        if (endsWith(lower, kWriteTempSuffix)) {
            std::error_code timeEc;
            const auto modified = fs::last_write_time(file, timeEc);
            if (timeEc) {
                scan.walkIncomplete = true;
                continue;
            }
            entry.kind = UnusedFileKind::WriteTemp;
            // The age is taken on the clock the file system keeps.
            const auto age = std::chrono::duration_cast<std::chrono::seconds>(fs::file_time_type::clock::now() - modified).count();
            if (age >= tempGraceSeconds) {
                scan.files.push_back(std::move(entry));
            }
            continue;
        }
        const std::string stem = referenceStem(relative);
        if (startsWith(stem, kAnalysisPrefix) && (endsWith(lower, ".dat") || endsWith(lower, ".ext") || endsWith(lower, ".2ex"))) {
            entry.kind = UnusedFileKind::Analysis;
            analysis.push_back({std::move(entry), stem});
        } else if (startsWith(stem, kArtworkPrefix)
                   && (endsWith(lower, ".jpg") || endsWith(lower, ".jpeg") || endsWith(lower, ".png"))) {
            entry.kind = UnusedFileKind::Artwork;
            artwork.push_back({std::move(entry), stem});
        }
    }

    if (!analysis.empty() && !anyAnalysisUsed) {
        scan.refusal = "The libraries on this stick name no analysis files at all, although the stick holds some, so "
                       "which are unused is not known. Nothing is offered.";
        scan.files.clear();
        return scan;
    }
    // A .DAT no row names, with no .EXT or .2EX beside it, that holds
    // cues or a beat grid for a track still on the stick is where a
    // player saved a DJ's cues or grid, kept when an import could not
    // carry them over (#550): not offered while the track is there. One
    // of a track since deleted is a leftover like any other; one with an
    // .EXT or .2EX beside it is a whole set, offered whole. One that
    // cannot be read is not known to be a leftover: kept.
    const auto besideIt = [&](const std::string &relativePath, const char *extension) {
        const std::string stem = relativePath.substr(0, relativePath.size() - 3);
        std::error_code missing;
        for (const std::string &name : {stem + extension, stem + lowered(extension)}) {
            if (fs::symlink_status(longPathSafe(root / pathFromUtf8(name)), missing).type() != fs::file_type::not_found) {
                return true;
            }
        }
        return false;
    };
    std::size_t keptForPlayer = 0;
    for (Candidate &candidate : analysis) {
        if (used.count(candidate.stem) != 0) {
            continue;
        }
        const std::string &relative = candidate.file.relativePath;
        if (endsWith(lowered(relative), ".dat") && candidate.file.bytes < (1u << 20) && !besideIt(relative, "EXT")
            && !besideIt(relative, "2EX")) {
            std::ifstream in(longPathSafe(root / pathFromUtf8(relative)), std::ios::binary);
            const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (!in) {
                ++keptForPlayer;
                continue;
            }
            const rekordbox::PlayerDat player = rekordbox::playerDatOf(bytes);
            if (player.kind != rekordbox::PlayerDat::Kind::NotAPlayers) {
                // Whose it is cannot be told, or its track is there: kept.
                bool there = true;
                if (player.kind == rekordbox::PlayerDat::Kind::ForTrack) {
                    try {
                        std::error_code missing;
                        there = fs::symlink_status(longPathSafe(pathFromUtf8(stickRoot) / pathFromUtf8(player.trackPath.substr(1))),
                                                   missing)
                                    .type()
                                != fs::file_type::not_found;
                    } catch (const std::exception &) {
                        // A path this system cannot name: not known to be gone.
                    }
                }
                if (there) {
                    ++keptForPlayer;
                    continue;
                }
            }
        }
        scan.files.push_back(std::move(candidate.file));
    }
    if (keptForPlayer > 0) {
        scan.notes.push_back(keptForPlayer == 1
                                 ? std::string("One analysis file no library names may hold cue points or a beat grid a "
                                               "player saved for a track still on this stick. It is not listed.")
                                 : std::to_string(keptForPlayer)
                                       + " analysis files no library names may hold cue points or a beat grid a player "
                                         "saved for tracks still on this stick. They are not listed.");
    }
    if (!artwork.empty() && !anyArtworkUsed) {
        scan.notes.push_back("The libraries on this stick name no artwork at all, so no artwork is listed.");
    } else {
        // An image comes in sizes: a7.jpg, a7_m.jpg and whatever else a player or rekordbox keeps
        // beside it. Any "<name>_<suffix>" is used when any of the family is named.
        const auto familyOf = [](const std::string &stem) {
            const std::size_t slash = stem.find_last_of('/');  // path-ok: an artwork file's stem, not a playlist
            const std::size_t underscore = stem.find('_', slash == std::string::npos ? 0 : slash);
            return underscore == std::string::npos ? stem : stem.substr(0, underscore);
        };
        std::set<std::string> usedFamilies;
        for (const std::string &stem : used) {
            if (startsWith(stem, kArtworkPrefix)) {
                usedFamilies.insert(familyOf(stem));
            }
        }
        for (Candidate &candidate : artwork) {
            if (usedFamilies.count(familyOf(candidate.stem)) == 0) {
                scan.files.push_back(std::move(candidate.file));
            }
        }
    }
    std::sort(scan.files.begin(), scan.files.end(),
              [](const UnusedFile &a, const UnusedFile &b) { return a.relativePath < b.relativePath; });
    for (const UnusedFile &file : scan.files) {
        scan.bytes += file.bytes;
    }
    scan.usable = true;
    return scan;
}

}  // namespace seabass::infrastructure::cleanup
