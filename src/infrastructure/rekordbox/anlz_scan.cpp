// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/rekordbox/anlz_scan.hpp"

#include <map>
#include <optional>
#include <set>
#include <system_error>
#include <utility>

#include "application/path_key.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_salvage.hpp"
#include "infrastructure/whole_file.hpp"

namespace seabass::infrastructure::rekordbox
{

namespace fs = std::filesystem;

// `file` if it is broken. `mayBeMissing`: not there is no fault.
std::optional<BrokenAnlzFile> brokenAnlzFile(const fs::path &file, bool mayBeMissing, std::size_t &filesRead)
{
    using State = BrokenAnlzFile::State;
    const std::string path = pathToUtf8(file);
    std::error_code ec;
    const fs::file_type type = fs::status(longPathSafe(file), ec).type();
    if (type == fs::file_type::not_found) {
        return mayBeMissing ? std::nullopt : std::optional(BrokenAnlzFile{path, State::Missing, {}});
    }
    if (type != fs::file_type::regular) {
        return BrokenAnlzFile{path, State::Unreadable, ec ? ec.message() : std::string("it is not a file")};
    }
    std::string why;
    std::optional<std::string> bytes = readWholeFile(file, &why);
    if (!bytes) {
        return BrokenAnlzFile{path, State::Unreadable, why};
    }
    ++filesRead;
    if (foundAnlz(std::move(*bytes)).sound) {
        return std::nullopt;
    }
    return BrokenAnlzFile{path, State::Damaged, {}};
}

std::vector<BrokenAnlzFile> brokenAnlzSiblingsOf(const fs::path &dat, std::size_t &filesRead)
{
    std::vector<BrokenAnlzFile> broken;
    for (const char *extension : {"DAT", "EXT", "2EX"}) {
        const bool isDat = extension[0] == 'D';
        const fs::path file = isDat ? dat : fs::path(dat).replace_extension(extension);
        if (auto one = brokenAnlzFile(file, !isDat, filesRead)) {
            broken.push_back(std::move(*one));
        }
    }
    return broken;
}

AnlzScanResult scanAnlzFiles(const std::vector<const std::vector<domain::Track> *> &libraries,
                             const fs::path &stickRoot, const std::function<bool()> &stop,
                             const std::function<void(std::size_t, std::size_t)> &progress)
{
    struct Named
    {
        const domain::Track *row;
        std::vector<fs::path> dats;
    };
    std::vector<Named> tracks;
    std::map<std::string, std::size_t> byAudioFile;
    std::set<std::pair<std::size_t, std::string>> seen;
    for (const std::vector<domain::Track> *library : libraries) {
        for (const domain::Track &row : *library) {
            if (row.analysisFile.size() < 2 || row.filePath.empty()) {
                continue;
            }
            const auto [at, isNew] = byAudioFile.emplace(application::normalizedPathKey(row.filePath), tracks.size());
            if (isNew) {
                tracks.push_back({&row, {}});
            }
            if (seen.emplace(at->second, application::normalizedPathKey(row.analysisFile)).second) {
                tracks[at->second].dats.push_back(stickRoot / pathFromUtf8(row.analysisFile.substr(1)));
            }
        }
    }

    AnlzScanResult result;
    result.tracks = tracks.size();
    for (const Named &track : tracks) {
        if (stop && stop()) {
            result.cancelled = true;
            break;
        }
        TrackWithBrokenAnlz found;
        for (const fs::path &dat : track.dats) {
            for (BrokenAnlzFile &broken : brokenAnlzSiblingsOf(dat, result.filesRead)) {
                found.files.push_back(std::move(broken));
            }
        }
        if (!found.files.empty()) {
            // A stick that was pulled makes every file look missing.
            std::error_code ec;
            if (!fs::is_directory(longPathSafe(stickRoot / "PIONEER"), ec)) {
                result.stickGone = true;
                break;
            }
            found.audioFile = track.row->filePath;
            found.title = track.row->title;
            found.artist = track.row->artist;
            found.audioThere = fs::is_regular_file(longPathSafe(pathFromUtf8(track.row->filePath)), ec);
            result.broken.push_back(std::move(found));
        }
        ++result.tracksChecked;
        if (progress) {
            progress(result.tracksChecked, result.tracks);
        }
    }
    return result;
}

}  // namespace seabass::infrastructure::rekordbox
