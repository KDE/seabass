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

#include "infrastructure/long_paths.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"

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
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-' || c == '/';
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
            text += (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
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
        for (const std::string &stem : referencedStemsInBytes(bytes)) {
            used.insert(stem);
        }
        scan.consulted.push_back(name);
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
    for (Candidate &candidate : analysis) {
        if (used.count(candidate.stem) == 0) {
            scan.files.push_back(std::move(candidate.file));
        }
    }
    if (!artwork.empty() && !anyArtworkUsed) {
        scan.notes.push_back("The libraries on this stick name no artwork at all, so no artwork is listed.");
    } else {
        for (Candidate &candidate : artwork) {
            // a7_m.jpg is used with a7.jpg, which is the one a row names.
            const bool medium = endsWith(candidate.stem, "_m");
            const std::string small = medium ? candidate.stem.substr(0, candidate.stem.size() - 2) : candidate.stem;
            if (used.count(small) == 0 && used.count(small + "_m") == 0) {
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
