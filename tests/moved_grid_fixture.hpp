// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// A beat grid moved on the player, on a COPIED Engine library of schema 3
// (#633): the grid the row plays by moves, the player's own analysis under it
// stays. And the row's overview file taken away, so that the next copy of
// waveforms writes that file again and nothing else of the row.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include <djinterop/engine/v3/beat_data_blob.hpp>
#include <djinterop/engine/v3/engine_library.hpp>

#include "../src/application/path_key.hpp"
#include "../src/infrastructure/local/kept_engine_analysis_file.hpp"
#include "../src/infrastructure/paths/utf8_path.hpp"

namespace seabass::testing
{

// Where the grid the row plays by starts, in samples. Throws when there is none.
inline double gridStartOf(const std::filesystem::path &engineLibrary, std::int64_t id)
{
    auto library = djinterop::engine::v3::engine_library::load(pathToUtf8(engineLibrary));
    return library.performance_data().get_beat_data(id).adjusted_beat_grid.at(0).sample_offset;
}

inline void moveGridOnPlayer(const std::filesystem::path &engineLibrary, std::int64_t id, double samples)
{
    auto library = djinterop::engine::v3::engine_library::load(pathToUtf8(engineLibrary));
    auto performance = library.performance_data();
    auto beats = performance.get_beat_data(id);
    for (auto &marker : beats.adjusted_beat_grid) {
        marker.sample_offset += samples;
    }
    performance.set_beat_data(id, beats);
}

// Whether there was one.
inline bool removeOverviewFile(const std::filesystem::path &engineLibrary, std::int64_t id)
{
    std::error_code ec;
    for (const auto &folder : std::filesystem::directory_iterator(engineLibrary / "Database2" / "OverviewData", ec)) {
        if (std::filesystem::remove(folder.path() / (std::to_string(id) + ".rgb"), ec)) {
            return true;
        }
    }
    return false;
}

// The kept analysis of the file as Seabass 1.0.9 to 1.0.11 left it after such
// a copy: the row recorded as Seabass's own, and the grid the DJ moved not in
// the kept original, which has the player's own again. False when nothing is
// kept of the file. `pathOnStick`: '/'-separated, from the stick's root.
inline bool forgetMovedGridInKept(const std::filesystem::path &stickRoot, const std::string &pathOnStick)
{
    using djinterop::engine::v3::beat_data_blob;
    infrastructure::local::StickKeptEngineAnalysisStore store(stickRoot);
    auto found = store.find(application::normalizedPathKey(pathOnStick));
    if (found.status != application::KeptEngineAnalysisLookup::Status::Found) {
        return false;
    }
    const std::string &bytes = found.entry.original.beatData.bytes;
    const auto *start = reinterpret_cast<const std::byte *>(bytes.data());
    beat_data_blob beats = beat_data_blob::from_blob(std::vector<std::byte>(start, start + bytes.size()));
    beats.adjusted_beat_grid = beats.default_beat_grid;
    const auto encoded = beats.to_blob();
    found.entry.original.beatData = application::EngineSqlValue::ofBlob(
        std::string(reinterpret_cast<const char *>(encoded.data()), encoded.size()));
    store.keep(found.entry);
    return true;
}

}  // namespace seabass::testing
