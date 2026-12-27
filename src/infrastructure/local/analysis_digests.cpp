// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/analysis_digests.hpp"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <optional>
#include <string_view>
#include <utility>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/kept_engine_analysis.hpp"
#include "infrastructure/compression/zlib_compressor.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"
#include "infrastructure/engine/engine_track_rows.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/rekordbox/anlz_byte_source.hpp"
#include "infrastructure/rekordbox/anlz_source_for_root.hpp"

namespace seabass::infrastructure::local
{

namespace
{

application::RowAnalysis unread()
{
    application::RowAnalysis analysis;
    analysis.gridUnread = true;
    analysis.waveformsUnread = true;
    return analysis;
}

// 64 bits: enough to tell two analyses of one track apart.
std::string shortDigest(const std::string &content)
{
    return content.empty() ? std::string() : hashing::toHex(hashing::Sha256::of(std::string_view(content))).substr(0, 16);
}

std::uint64_t bigEndian(std::string_view bytes)
{
    std::uint64_t value = 0;
    for (const char byte : bytes) {
        value = value << 8 | static_cast<unsigned char>(byte);
    }
    return value;
}

// Hands each section of an analysis file to `take`, its tag and its body.
// False where the sections do not end with the file.
bool eachSection(std::string_view file, const std::function<void(std::string_view tag, std::string_view body)> &take)
{
    if (file.size() < 12 || file.substr(0, 4) != "PMAI") {
        return false;
    }
    std::uint64_t at = bigEndian(file.substr(4, 4));
    if (at < 12) {
        return false;
    }
    while (at + 12 <= file.size()) {
        const std::string_view section = file.substr(at);
        const std::uint64_t header = bigEndian(section.substr(4, 4));
        const std::uint64_t length = bigEndian(section.substr(8, 4));
        if (header < 12 || length < header || length > section.size()) {
            return false;
        }
        take(section.substr(0, 4), section.substr(header, length - header));
        at += length;
    }
    return at == file.size();
}

// `content` + one waveform section, told from the others by its tag.
void addWaveform(std::string &content, std::string_view tag, std::string_view body)
{
    if (tag.substr(0, 3) == "PWV" || tag == "PWAV") {
        if (!body.empty()) {
            content.append(tag).append(std::to_string(body.size())).append(":").append(body);
        }
    }
}

// An Engine blob inflated; nullopt when it cannot be, empty when the row has
// none.
std::optional<std::string> inflated(engine::EngineBlob column, const application::EngineSqlValue &value)
{
    if (value.isNull() || value.bytes.empty()) {
        return std::string();
    }
    if (value.type != application::EngineSqlValue::Type::Blob
        || !engine::internal::engineBlobDecodable(column, value.bytes)) {
        return std::nullopt;
    }
    const std::string_view bytes(value.bytes);
    const std::uint64_t size = bigEndian(bytes.substr(0, 4));
    if (size == 0) {
        return std::string();
    }
    try {
        return compression::decompress(std::string(bytes.substr(4)), static_cast<std::size_t>(size));
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

// A count of 0 at `at` in the record: it is there and holds nothing.
bool countsNone(const std::string &record, std::size_t at)
{
    return record.size() < at + 8 || bigEndian(std::string_view(record).substr(at, 8)) == 0;
}

}  // namespace

AnalysisFileDigests::AnalysisFileDigests(const std::string &pioneerRoot)
{
    try {
        m_source = rekordbox::anlzSourceForPioneerRoot(pioneerRoot);
    } catch (const application::OperationCancelled &) {
        throw;
    } catch (const std::exception &) {
        // No source: every row that names a file is unread.
    }
}

AnalysisFileDigests::AnalysisFileDigests(std::shared_ptr<rekordbox::AnlzByteSource> source) : m_source(std::move(source)) {}

application::RowAnalysis AnalysisFileDigests::of(const domain::Track &row)
{
    application::RowAnalysis analysis;
    if (row.analysisFile.empty()) {
        analysis.grid.emplace();
        analysis.waveforms.emplace();
        return analysis;
    }
    if (!m_source) {
        return unread();
    }
    const auto [known, isNew] = m_known.try_emplace(row.analysisFile);
    if (!isNew) {
        return known->second;
    }

    std::string grid;
    std::string waveforms;
    const auto dat = m_source->read(rekordbox::anlzSiblingRelativePath(row.analysisFile, ".DAT"));
    if (!dat || !eachSection(*dat, [&](std::string_view tag, std::string_view body) {
            if (tag == "PQTZ") {
                grid.append(body);
            }
            addWaveform(waveforms, tag, body);
        })) {
        // Named and not there is unread too, never a grid taken away.
        analysis.gridUnread = true;
        analysis.waveformsUnread = true;
    }
    bool damaged = false;
    const auto ext = m_source->read(rekordbox::anlzSiblingRelativePath(row.analysisFile, ".EXT"), &damaged);
    if (damaged || (ext && !eachSection(*ext, [&](std::string_view tag, std::string_view body) {
            addWaveform(waveforms, tag, body);
        }))) {
        analysis.waveformsUnread = true;
    }
    const std::string second = rekordbox::anlzSiblingRelativePath(row.analysisFile, ".2EX");
    if (const auto overview = m_source->readSection(second, "PWV6"); overview && overview->size() >= 12) {
        const std::uint64_t header = bigEndian(std::string_view(*overview).substr(4, 4));
        if (header < 12 || header > overview->size()) {
            analysis.waveformsUnread = true;
        } else {
            addWaveform(waveforms, "PWV6", std::string_view(*overview).substr(header));
        }
    } else {
        // Without that section, not there, or not to be followed.
        damaged = false;
        const auto whole = m_source->read(second, &damaged);
        if (damaged || (whole && !eachSection(*whole, [](std::string_view, std::string_view) {}))) {
            analysis.waveformsUnread = true;
        }
    }
    if (!analysis.gridUnread) {
        analysis.grid = shortDigest(grid);
    }
    if (!analysis.waveformsUnread) {
        analysis.waveforms = shortDigest(waveforms);
    }
    known->second = analysis;
    return analysis;
}

struct EngineAnalysisDigests::State
{
    // The connection after what it opens, so that it closes first.
    std::optional<StickDatabaseRead> read;
    std::unique_ptr<engine::EngineAnalysisRowAccess> rows;
};

EngineAnalysisDigests::EngineAnalysisDigests(const std::string &engineLibraryPath) : m_state(std::make_unique<State>())
{
    try {
        m_state->read.emplace(StickDatabaseRead::engine(engineLibraryPath));
        m_state->rows = std::make_unique<engine::EngineAnalysisRowAccess>(*m_state->read);
    } catch (const application::OperationCancelled &) {
        throw;
    } catch (const std::exception &) {
        // Every row is unread.
    }
}

EngineAnalysisDigests::~EngineAnalysisDigests() = default;

application::RowAnalysis EngineAnalysisDigests::of(const domain::Track &row)
{
    if (!m_state->rows) {
        return unread();
    }
    std::optional<engine::EngineAnalysisRow> stored;
    try {
        std::string error;
        stored = m_state->rows->read(std::stoll(row.sourceId), &error);
    } catch (const application::OperationCancelled &) {
        throw;
    } catch (const std::exception &) {
        // No number, or a read that threw.
    }
    if (!stored) {
        return unread();
    }
    application::RowAnalysis analysis;
    // The sample rate, the samples and a flag, then two grids: the analysed
    // one and the one in use, each a count and its markers.
    constexpr std::size_t FirstCountAt = 8 + 8 + 1;
    const auto grid = inflated(engine::EngineBlob::BeatData, stored->columns.beatData);
    if (grid) {
        analysis.grid = countsNone(*grid, FirstCountAt) && countsNone(*grid, FirstCountAt + 8) ? std::string() : shortDigest(*grid);
    } else {
        analysis.gridUnread = true;
    }
    const auto overview = inflated(engine::EngineBlob::OverviewWaveFormData, stored->columns.overviewWaveFormData);
    if (overview) {
        analysis.waveforms = countsNone(*overview, 0) ? std::string() : shortDigest(*overview);
    } else {
        analysis.waveformsUnread = true;
    }
    return analysis;
}

}  // namespace seabass::infrastructure::local
