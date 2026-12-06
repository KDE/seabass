// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/analysis_backup.hpp"

#include <exception>
#include <fstream>
#include <iterator>
#include <system_error>

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/engine_library_layout.hpp"
#include "infrastructure/engine/engine_track_rows.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_analysis_merge.hpp"
#include "infrastructure/rekordbox/anlz_byte_source.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"

namespace seabass::infrastructure::local
{

namespace fs = std::filesystem;

namespace
{

// A track's analysis files, as rekordbox writes them: the .DAT a row names
// and its siblings, differing only in extension.
constexpr const char *AnlzExtensions[] = {"DAT", "EXT", "2EX"};

fs::path anlzPath(const fs::path &pioneerRoot, const std::string &analyzePath, const std::string &extension)
{
    return pioneerRoot / pathFromUtf8(rekordbox::anlzSiblingRelativePath(analyzePath, "." + extension));
}

// The file's bytes; nullopt where there is none; throws where it is there
// and cannot be read whole.
std::optional<std::string> readIfThere(const fs::path &path)
{
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        if (ec) {
            throw std::runtime_error("cannot look for " + pathToUtf8(path) + ": " + ec.message());
        }
        return std::nullopt;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw std::runtime_error("cannot open " + pathToUtf8(path));
    }
    std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad()) {
        throw std::runtime_error("cannot read " + pathToUtf8(path));
    }
    return bytes;
}

std::string engineDatabase(const fs::path &engineLibraryDir)
{
    return pathToUtf8(engineLibraryDir / std::string(engine::Database2Dir) / std::string(engine::MainDbName));
}

}  // namespace

std::optional<BackedUpAnalysis> readAnlzAnalysisForBackup(const fs::path &pioneerRoot, const std::string &library,
                                                          const std::string &analyzePath, std::uint64_t audioBytes,
                                                          std::string *error)
{
    error->clear();
    if (analyzePath.empty()) {
        return std::nullopt;
    }
    try {
        BackedUpAnalysis analysis;
        analysis.library = library;
        analysis.audioBytes = audioBytes;
        for (const char *extension : AnlzExtensions) {
            const fs::path path = anlzPath(pioneerRoot, analyzePath, extension);
            auto bytes = readIfThere(path);
            if (!bytes) {
                continue;
            }
            // Refused here rather than at a restore: a file that is not an
            // analysis file would be kept, and offered back, as one.
            (void)rekordbox::AnlzFile::fromBytes(*bytes, pathToUtf8(path));
            analysis.anlzFiles[extension] = std::move(*bytes);
        }
        if (!analysis.anlzFiles.count("DAT")) {
            return std::nullopt;
        }
        return analysis;
    } catch (const std::exception &e) {
        *error = e.what();
        return std::nullopt;
    }
}

std::optional<BackedUpAnalysis> readEngineAnalysisForBackup(const fs::path &engineLibraryDir, std::int64_t trackId,
                                                            std::uint64_t audioBytes, std::string *error)
{
    error->clear();
    try {
        const auto row = engine::readEngineAnalysisRow(engineDatabase(engineLibraryDir), trackId, error);
        if (!row) {
            return std::nullopt;
        }
        if (row->columns.beatData.isNull()) {
            return std::nullopt;
        }
        BackedUpAnalysis analysis;
        analysis.library = AnalysisLibraryEngine;
        analysis.audioBytes = audioBytes;
        application::EngineAnalysisColumns columns = row->columns;
        columns.overviewFileRelativePath = engine::engineOverviewFileRelativePath(row->libraryUuid, trackId);
        columns.overviewFile = engine::readEngineOverviewFile(pathToUtf8(engineLibraryDir), columns.overviewFileRelativePath);
        analysis.engineColumns = std::move(columns);
        return analysis;
    } catch (const std::exception &e) {
        *error = e.what();
        return std::nullopt;
    }
}

bool writeBackAnlzAnalysis(const fs::path &pioneerRoot, const std::string &analyzePath,
                           const BackedUpAnalysis &analysis, std::string *error)
{
    error->clear();
    if (analyzePath.empty() || analysis.anlzFiles.empty()) {
        *error = "nothing to put back";
        return false;
    }
    try {
        for (const char *extension : AnlzExtensions) {
            const auto kept = analysis.anlzFiles.find(extension);
            if (kept == analysis.anlzFiles.end()) {
                continue;
            }
            const fs::path path = anlzPath(pioneerRoot, analyzePath, extension);
            const std::string file = pathToUtf8(path);
            const rekordbox::AnlzFile original = rekordbox::AnlzFile::fromBytes(kept->second, file);
            std::error_code ec;
            if (fs::exists(path, ec)) {
                const rekordbox::AnlzFile current = rekordbox::AnlzFile::readRaw(file);
                rekordbox::restoreAnlzAnalysis(original, current).writeRaw(file);
            } else {
                fs::create_directories(path.parent_path(), ec);
                if (ec) {
                    throw std::runtime_error("cannot make " + pathToUtf8(path.parent_path()) + ": " + ec.message());
                }
                original.writeRaw(file);
            }
        }
        return true;
    } catch (const std::exception &e) {
        *error = e.what();
        return false;
    }
}

bool writeBackEngineAnalysis(const fs::path &engineLibraryDir, std::int64_t trackId, const BackedUpAnalysis &analysis,
                             std::string *error)
{
    error->clear();
    if (!analysis.engineColumns) {
        *error = "nothing to put back";
        return false;
    }
    const application::EngineAnalysisColumns &columns = *analysis.engineColumns;
    try {
        // The row's own place for its overview file, not the one the
        // backup was read from: a new export can give the track another id.
        const auto row = engine::readEngineAnalysisRow(engineDatabase(engineLibraryDir), trackId, error);
        if (!row) {
            return false;
        }
        if (!engine::writeEngineAnalysisColumns(engineDatabase(engineLibraryDir), trackId, columns, error)) {
            return false;
        }
        const fs::path overview =
            engineLibraryDir / pathFromUtf8(engine::engineOverviewFileRelativePath(row->libraryUuid, trackId));
        if (columns.overviewFile) {
            std::error_code ec;
            fs::create_directories(overview.parent_path(), ec);
            if (!writeFileDurablyAtomic(pathToUtf8(overview), *columns.overviewFile)) {
                *error = "cannot write " + pathToUtf8(overview);
                return false;
            }
        } else {
            std::error_code ec;
            fs::remove(overview, ec);
            if (ec) {
                *error = "cannot remove " + pathToUtf8(overview) + ": " + ec.message();
                return false;
            }
        }
        return true;
    } catch (const std::exception &e) {
        *error = e.what();
        return false;
    }
}

}  // namespace seabass::infrastructure::local
