// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/analysis_backup.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <chrono>
#include <exception>
#include <fstream>
#include <iterator>
#include <sstream>
#include <system_error>

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/engine_library_layout.hpp"
#include "infrastructure/engine/engine_track_rows.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/local/kept_engine_analysis_file.hpp"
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
constexpr std::uint32_t Ppth = 0x50505448;  // "PPTH"
constexpr std::uint32_t Pqtz = 0x5051545a;  // "PQTZ"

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

// Seconds since 1970: the file clock's own epoch is the library's (2174
// in libstdc++), so it is taken through the system clock, the way every
// library allows.
std::int64_t mtimeSeconds(const fs::path &path, std::error_code &ec)
{
    const auto time = fs::last_write_time(path, ec);
    if (ec) {
        return 0;
    }
    const auto system = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        time - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
    return std::chrono::duration_cast<std::chrono::seconds>(system.time_since_epoch()).count();
}

const rekordbox::AnlzRawSection *sectionOf(const rekordbox::AnlzFile &file, std::uint32_t fourcc)
{
    for (const auto &section : file.sections) {
        if (section.fourcc == fourcc) {
            return &section;
        }
    }
    return nullptr;
}

std::uint32_t bigEndian32(const std::string &bytes, std::size_t at)
{
    const auto *b = reinterpret_cast<const unsigned char *>(bytes.data() + at);
    return static_cast<std::uint32_t>(b[0]) << 24 | static_cast<std::uint32_t>(b[1]) << 16
           | static_cast<std::uint32_t>(b[2]) << 8 | static_cast<std::uint32_t>(b[3]);
}

}  // namespace

fs::path anlzSetFile(const fs::path &pioneerRoot, const std::string &analyzePath, const std::string &extension)
{
    // anlzSiblingRelativePath() gives the path unchanged where it has no
    // ".DAT" to replace: an .EXT asked of it would be the .DAT itself.
    const std::size_t dot = analyzePath.rfind('.');
    std::string own = dot == std::string::npos ? std::string() : analyzePath.substr(dot + 1);
    std::transform(own.begin(), own.end(), own.begin(), [](unsigned char c) { return std::toupper(c); });
    if (own != "DAT") {
        throw std::runtime_error("the analysis path " + analyzePath + " does not name a .DAT");
    }
    const std::string relative = rekordbox::anlzSiblingRelativePath(analyzePath.substr(0, dot) + ".DAT", "." + extension);
    return pioneerRoot / pathFromUtf8(relative);
}

std::string anlzSetStamp(const fs::path &pioneerRoot, const std::string &analyzePath, bool detailedWaveforms)
{
    if (!detailedWaveforms) {
        // Checked for the path all the same: one that names no .DAT throws.
        (void)anlzSetFile(pioneerRoot, analyzePath, "DAT");
        return "detailed waveforms not kept\n";
    }
    std::string stamp;
    for (const char *extension : AnlzExtensions) {
        if (std::string(extension) == "DAT") {
            continue;
        }
        const fs::path path = anlzSetFile(pioneerRoot, analyzePath, extension);
        std::error_code ec;
        const auto size = fs::file_size(path, ec);
        if (ec) {
            stamp += std::string(extension) + " -\n";
            continue;
        }
        const std::int64_t mtime = mtimeSeconds(path, ec);
        stamp += std::string(extension) + " " + std::to_string(size) + " " + (ec ? std::string("?") : std::to_string(mtime))
                 + " " + analyzePath + "\n";
    }
    return stamp;
}

bool anlzSetStampsMatch(const std::string &a, const std::string &b)
{
    if (a.empty() || b.empty()) {
        return false;
    }
    std::istringstream left(a);
    std::istringstream right(b);
    std::string l;
    std::string r;
    while (true) {
        const bool moreLeft = static_cast<bool>(std::getline(left, l));
        const bool moreRight = static_cast<bool>(std::getline(right, r));
        if (moreLeft != moreRight) {
            return false;
        }
        if (!moreLeft) {
            return true;
        }
        if (l.find(" ? ") != std::string::npos || r.find(" ? ") != std::string::npos) {
            return false;  // a time not known is not a time that matches
        }
        if (l == r) {
            continue;
        }
        std::istringstream ls(l);
        std::istringstream rs(r);
        std::string le, re, lsize, rsize, lpath, rpath;
        std::int64_t lt = 0;
        std::int64_t rt = 0;
        if (!(ls >> le >> lsize >> lt) || !(rs >> re >> rsize >> rt)) {
            return false;
        }
        std::getline(ls, lpath);
        std::getline(rs, rpath);
        if (le != re || lsize != rsize || lpath != rpath || std::abs(lt - rt) > 2) {
            return false;
        }
    }
}

std::optional<BackedUpAnalysis> readAnlzAnalysisForBackup(const fs::path &pioneerRoot, const std::string &library,
                                                          const std::string &analyzePath, std::uint64_t audioBytes,
                                                          std::string *error, bool detailedWaveforms,
                                                          std::vector<std::string> *leftOut)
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
            const bool dat = std::string(extension) == "DAT";
            const fs::path path = anlzSetFile(pioneerRoot, analyzePath, extension);
            if (!detailedWaveforms && !dat) {
                std::error_code ec;
                if (fs::exists(path, ec) || ec) {
                    analysis.partsNotKept.push_back(extension);
                }
                continue;
            }
            try {
                std::error_code ec;
                if (const auto size = fs::file_size(path, ec); !ec && size > AnalysisPartLimit) {
                    throw std::runtime_error(std::to_string(size) + " bytes, more than an analysis file is: not kept");
                }
                auto bytes = readIfThere(path);
                if (!bytes) {
                    if (dat) {
                        return std::nullopt;
                    }
                    continue;
                }
                // Refused here rather than at a restore: a file that is not
                // an analysis file would be kept, and offered back, as one.
                (void)rekordbox::AnlzFile::fromBytes(*bytes, pathToUtf8(path));
                analysis.anlzFiles[extension] = std::move(*bytes);
            } catch (const std::exception &e) {
                if (dat || !KeepTheDatWhereASiblingIsDamaged) {
                    throw;
                }
                analysis.partsNotKept.push_back(extension);
                if (leftOut) {
                    leftOut->push_back(pathToUtf8(path) + ": " + e.what());
                }
            }
        }
        return analysis;
    } catch (const std::exception &e) {
        *error = e.what();
        return std::nullopt;
    }
}

std::string engineAnalysisStamp(engine::EngineAnalysisRowAccess &rows, const fs::path &engineLibraryDir,
                                std::int64_t trackId, std::string *error)
{
    error->clear();
    try {
        const auto row = rows.read(trackId, error);
        if (!row || row->columns.beatData.isNull()) {
            return {};
        }
        std::string cueError;
        const auto blobs = rows.readCueBlobs(trackId, &cueError);
        if (!blobs) {
            *error = "cannot tell whether the row carries the mark of Engine's rekordbox import: " + cueError;
            return {};
        }
        application::KeptEngineAnalysis entry;
        entry.pathKey = "stamp";
        entry.original = row->columns;
        entry.original.overviewFile.reset();
        entry.original.overviewFileRelativePath.clear();
        std::string stamp = hashing::toHex(hashing::Sha256::of(serializeKeptEngineAnalysis(entry)));
        stamp += blobs->rekordboxImportMark ? " marked" : " unmarked";
        const fs::path file = engineLibraryDir / pathFromUtf8(engine::engineOverviewFileRelativePath(row->libraryUuid, trackId));
        std::error_code ec;
        const auto size = fs::file_size(file, ec);
        if (ec) {
            stamp += " no-overview-file";
        } else {
            const std::int64_t mtime = mtimeSeconds(file, ec);
            if (ec) {
                return {};  // a time not known: read again
            }
            stamp += " " + std::to_string(size) + " " + std::to_string(mtime);
        }
        return stamp;
    } catch (const std::exception &e) {
        *error = e.what();
        return {};
    }
}

std::optional<BackedUpAnalysis> readEngineAnalysisForBackup(engine::EngineAnalysisRowAccess &rows,
                                                            const fs::path &engineLibraryDir, std::int64_t trackId,
                                                            std::uint64_t audioBytes, std::string *error)
{
    error->clear();
    try {
        const auto row = rows.read(trackId, error);
        if (!row) {
            return std::nullopt;
        }
        if (row->columns.beatData.isNull()) {
            return std::nullopt;
        }
        // The mark of Engine's rekordbox import says on which timeline the
        // grid is (#50). A row whose cues cannot be read is refused rather
        // than guessed: a grid kept on the wrong timeline goes back off by
        // the file's lead-in.
        std::string cueError;
        const auto blobs = rows.readCueBlobs(trackId, &cueError);
        if (!blobs) {
            *error = "cannot tell whether the row carries the mark of Engine's rekordbox import: " + cueError;
            return std::nullopt;
        }
        BackedUpAnalysis analysis;
        analysis.library = AnalysisLibraryEngine;
        analysis.audioBytes = audioBytes;
        analysis.engineOnRekordboxTimeline = blobs->rekordboxImportMark;
        application::EngineAnalysisColumns columns = row->columns;
        const std::string relative = engine::engineOverviewFileRelativePath(row->libraryUuid, trackId);
        {
            std::error_code ec;
            if (const auto size = fs::file_size(engineLibraryDir / pathFromUtf8(relative), ec);
                !ec && size > AnalysisPartLimit) {
                *error = "its overview file is " + std::to_string(size) + " bytes, more than one is: not kept";
                return std::nullopt;
            }
        }
        columns.overviewFile = engine::readEngineOverviewFile(pathToUtf8(engineLibraryDir), relative);
        {
            // The part the store keeps (the columns and the file, as the
            // kept Engine analysis format writes them) within the limit.
            application::KeptEngineAnalysis entry;
            entry.pathKey = "size";
            entry.original = columns;
            entry.original.overviewFileRelativePath.clear();
            if (const std::size_t size = serializeKeptEngineAnalysis(entry).size(); size > AnalysisPartLimit) {
                *error = "its analysis is " + std::to_string(size) + " bytes, more than any analysis is: not kept";
                return std::nullopt;
            }
        }
        // Where the file was is the row's (its library's uuid, its id), not
        // the analysis's: kept, it would make the same analysis of another
        // row, or another stick, a record of its own.
        columns.overviewFileRelativePath.clear();
        analysis.engineColumns = std::move(columns);
        return analysis;
    } catch (const std::exception &e) {
        *error = e.what();
        return std::nullopt;
    }
}

std::optional<BackedUpAnalysis> readEngineAnalysisForBackup(const fs::path &engineLibraryDir, std::int64_t trackId,
                                                            std::uint64_t audioBytes, std::string *error)
{
    engine::EngineAnalysisRowAccess rows(engineDatabase(engineLibraryDir));
    return readEngineAnalysisForBackup(rows, engineLibraryDir, trackId, audioBytes, error);
}

AnlzPutBackPlan planAnlzPutBack(const fs::path &pioneerRoot, const std::string &analyzePath,
                                const BackedUpAnalysis &analysis, bool withKeptCueLists)
{
    AnlzPutBackPlan plan;
    if (!analysis.anlzFiles.count("DAT")) {
        plan.refusal = "the backup holds no .DAT";
        return plan;
    }
    std::map<std::string, std::optional<std::string>> current;
    std::optional<rekordbox::AnlzRawSection> ppthNow;
    for (const char *extension : AnlzExtensions) {
        const fs::path path = anlzSetFile(pioneerRoot, analyzePath, extension);
        current[extension] = readIfThere(path);
        if (current[extension] && !analysis.anlzFiles.count(extension)) {
            const bool leftOutOnPurpose = std::find(analysis.partsNotKept.begin(), analysis.partsNotKept.end(),
                                                    std::string(extension))
                                          != analysis.partsNotKept.end();
            if (leftOutOnPurpose) {
                plan.keptAsTheyAre.push_back(extension);
            } else if (RefuseWhereBackupLacksAPart) {
                plan.refusal = "the stick has its ." + std::string(extension)
                               + " and the backup has none: putting back the rest would leave two analyses mixed";
                return plan;
            }
        }
        if (current[extension] && !ppthNow) {
            const auto file = rekordbox::AnlzFile::fromBytes(*current[extension], pathToUtf8(path));
            if (const auto *ppth = sectionOf(file, Ppth)) {
                ppthNow = *ppth;
            }
        }
    }
    for (const char *extension : AnlzExtensions) {
        const auto kept = analysis.anlzFiles.find(extension);
        if (kept == analysis.anlzFiles.end()) {
            continue;
        }
        const fs::path path = anlzSetFile(pioneerRoot, analyzePath, extension);
        rekordbox::AnlzFile restored = rekordbox::AnlzFile::fromBytes(kept->second, "the kept ." + std::string(extension));
        if (const auto &now = current[extension]) {
            restored = rekordbox::restoreAnlzAnalysis(restored, rekordbox::AnlzFile::fromBytes(*now, pathToUtf8(path)));
        } else if (!withKeptCueLists) {
            std::erase_if(restored.sections, [](const rekordbox::AnlzRawSection &section) {
                return rekordbox::isCueListSection(section.fourcc);
            });
        }
        if (ppthNow) {
            for (auto &section : restored.sections) {
                if (section.fourcc == Ppth) {
                    section = *ppthNow;
                }
            }
        }
        plan.files.push_back({path, current[extension], restored.toBytes()});
    }
    return plan;
}

bool writeAnlzFilesAllOrNothing(const std::vector<AnlzFileToWrite> &files, std::string *error)
{
    error->clear();
    const auto beside = [](const fs::path &path, const char *what) {
        fs::path p = path;
        p += what;
        return p;
    };
    std::vector<fs::path> staged;
    const auto dropStaged = [&]() {
        for (const fs::path &path : staged) {
            std::error_code ec;
            if (!path.empty()) {
                fs::remove(path, ec);  // a leftover is taken by the next write of the set
            }
        }
    };
    try {
        // What an earlier write of the set left: a file moved aside whose
        // place is empty is the only copy of it there, so the set is left
        // for Undo Last Save to put back; anything else is taken away.
        // Only files: anything else there is not a leftover of a write,
        // and the write fails on it rather than take it away.
        for (const AnlzFileToWrite &file : files) {
            std::error_code ec;
            const fs::path old = beside(file.path, ".seabass-old");
            if (fs::is_regular_file(old, ec)) {
                if (!fs::exists(file.path, ec)) {
                    throw std::runtime_error("an earlier restore of " + pathToUtf8(file.path)
                                             + " was cut short and left it moved aside as " + pathToUtf8(old)
                                             + ": Undo Last Save puts it back");
                }
                std::string failure;
                if (!removeEntry(old, failure)) {
                    throw std::runtime_error("cannot take away " + pathToUtf8(old) + ": " + failure);
                }
            }
            const fs::path next = beside(file.path, ".seabass-new");
            if (fs::is_regular_file(next, ec)) {
                std::string failure;
                if (!removeEntry(next, failure)) {
                    throw std::runtime_error("cannot take away " + pathToUtf8(next) + ": " + failure);
                }
            }
        }
        for (const AnlzFileToWrite &file : files) {
            if (readIfThere(file.path) != file.current) {
                throw std::runtime_error(pathToUtf8(file.path) + " changed since the restore read it");
            }
        }
        // Written beside, durably, before anything in place moves.
        for (const AnlzFileToWrite &file : files) {
            if (file.current && *file.current == file.bytes) {
                staged.emplace_back();
                continue;
            }
            const fs::path next = beside(file.path, ".seabass-new");
            std::error_code ec;
            fs::create_directories(file.path.parent_path(), ec);
            if (!writeFileDurablyAtomic(pathToUtf8(next), file.bytes)) {
                throw std::runtime_error("cannot write " + pathToUtf8(next));
            }
            staged.push_back(next);
        }
    } catch (const std::exception &e) {
        dropStaged();
        *error = e.what();
        return false;
    }
    // Then moved into place, the file there moved aside first so a failure
    // part way can put it back, and each read back as written.
    std::vector<std::size_t> moved;
    std::string failure;
    std::vector<std::string> notPutBack;
    for (std::size_t i = 0; i < files.size() && failure.empty(); ++i) {
        if (staged[i].empty()) {
            continue;
        }
        const AnlzFileToWrite &file = files[i];
        std::error_code ec;
        if (file.current) {
            fs::rename(file.path, beside(file.path, ".seabass-old"), ec);
            if (ec) {
                failure = "cannot move " + pathToUtf8(file.path) + " aside: " + ec.message();
                break;
            }
        }
        fs::rename(staged[i], file.path, ec);
        if (ec) {
            failure = "cannot move " + pathToUtf8(staged[i]) + " into place: " + ec.message();
            if (file.current) {
                std::error_code back;
                fs::rename(beside(file.path, ".seabass-old"), file.path, back);
                if (back) {
                    notPutBack.push_back(pathToUtf8(file.path) + " (" + back.message() + ")");
                }
            }
            break;
        }
        staged[i].clear();
        moved.push_back(i);
        std::optional<std::string> readBack;
        try {
            readBack = readIfThere(file.path);
        } catch (const std::exception &e) {
            failure = std::string("cannot read back ") + e.what();
            break;
        }
        if (readBack != file.bytes) {
            failure = pathToUtf8(file.path) + " does not read back as written";
            break;
        }
    }
    if (!failure.empty()) {
        for (auto it = moved.rbegin(); it != moved.rend(); ++it) {
            const AnlzFileToWrite &file = files[*it];
            std::error_code ec;
            if (file.current) {
                fs::rename(beside(file.path, ".seabass-old"), file.path, ec);
            } else {
                fs::remove(file.path, ec);
            }
            if (ec) {
                notPutBack.push_back(pathToUtf8(file.path) + " (" + ec.message() + ")");
            }
            // It held the backup's bytes for a moment: the analysis cache
            // reads it again either way.
            noteAnalysisFileWritten(pathToUtf8(file.path));
        }
        dropStaged();
        *error = failure;
        if (!notPutBack.empty()) {
            std::string names;
            for (const std::string &name : notPutBack) {
                names += (names.empty() ? "" : ", ") + name;
            }
            *error += "; and could not put back " + names
                      + " as it was: the save's rollback puts it back from its backup";
        }
        return false;
    }
    for (const std::size_t i : moved) {
        std::error_code ec;
        fs::remove(beside(files[i].path, ".seabass-old"), ec);  // a leftover is taken by the next write
        fsyncDirectoryContaining(pathToUtf8(files[i].path));
        noteAnalysisFileWritten(pathToUtf8(files[i].path));
    }
    return true;
}

std::optional<std::int64_t> anlzGridTempo(const std::string &datBytes)
{
    const auto file = rekordbox::AnlzFile::fromBytes(datBytes, "the .DAT");
    const auto *pqtz = sectionOf(file, Pqtz);
    if (!pqtz || pqtz->rawBytes.size() < 24) {
        return std::nullopt;
    }
    const std::uint32_t header = bigEndian32(pqtz->rawBytes, 4);
    if (header + 8 > pqtz->rawBytes.size() || bigEndian32(pqtz->rawBytes, 20) == 0) {
        return std::nullopt;
    }
    const auto *b = reinterpret_cast<const unsigned char *>(pqtz->rawBytes.data() + header + 2);
    return static_cast<std::int64_t>(b[0]) << 8 | b[1];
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
        const AnlzPutBackPlan plan = planAnlzPutBack(pioneerRoot, analyzePath, analysis, true);
        if (!plan.refusal.empty()) {
            *error = plan.refusal;
            return false;
        }
        return writeAnlzFilesAllOrNothing(plan.files, error);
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
    try {
        using Outcome = engine::LibdjinteropEngineCueWriter::BackedUpAnalysisPutBack::Outcome;
        engine::LibdjinteropEngineCueWriter writer(pathToUtf8(engineLibraryDir));
        const auto result = writer.putBackAnalysis(std::to_string(trackId), *analysis.engineColumns);
        if (result.outcome == Outcome::Written || result.outcome == Outcome::AlreadyThere) {
            return true;
        }
        *error = result.outcome == Outcome::UnsupportedSchema ? std::string("an Engine library this writer does not know")
                                                              : result.reason;
        return false;
    } catch (const std::exception &e) {
        *error = e.what();
        return false;
    }
}

}  // namespace seabass::infrastructure::local
