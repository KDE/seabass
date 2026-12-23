// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/stick_performance_history.hpp"

#include <algorithm>
#include <fstream>
#include <locale>
#include <sstream>
#include <stdexcept>

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/local/app_data_directory.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/whole_file.hpp"

namespace seabass::infrastructure::local
{

namespace fs = std::filesystem;

namespace
{

// Tabs and newlines cannot appear in a field: a stick label with either
// would corrupt the line, so they are folded to spaces on the way in.
std::string field(std::string value)
{
    for (char &c : value) {
        if (c == '\t' || c == '\n' || c == '\r') {
            c = ' ';
        }
    }
    return value;
}

// The numbers are written and read in the classic locale, whatever the
// GUI set from the environment: std::stod under a comma-decimal locale
// reads "1.08" as 1 without complaint (duration_cache.cpp documents the
// same trap), and a trend built on that flags healthy sticks as worn.
template <typename T>
T parseNumber(const std::string &text)
{
    std::istringstream in(text);
    in.imbue(std::locale::classic());
    T value{};
    in >> value;
    if (in.fail()) {
        throw std::invalid_argument("not a number: " + text);
    }
    return value;
}

}  // namespace

fs::path StickPerformanceHistory::defaultPath()
{
    return appDataDirectory() / "stick-performance-history.tsv";
}

StickPerformanceHistory::StickPerformanceHistory(fs::path path) : m_path(std::move(path)) {}

std::vector<StickPerformanceRecord> StickPerformanceHistory::readAll() const
{
    std::vector<StickPerformanceRecord> records;
    const std::optional<std::string> bytes = infrastructure::readWholeFile(m_path);
    std::istringstream in(bytes.value_or(std::string()));
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') {
            continue;
        }
        std::vector<std::string> fields;
        std::string current;
        std::istringstream lineStream(line);
        while (std::getline(lineStream, current, '\t')) {
            fields.push_back(current);
        }
        if (fields.size() < 8) {
            continue;  // a line this code never wrote; leave it be
        }
        try {
            StickPerformanceRecord r;
            r.measuredAtUtc = fields[0];
            r.stickIdentifier = fields[1];
            r.stickLabel = fields[2];
            r.score = parseNumber<int>(fields[3]);
            r.streamingBytesPerSecond = parseNumber<double>(fields[4]);
            r.randomReadMedianMs = parseNumber<double>(fields[5]);
            r.smallFileMedianMs = parseNumber<double>(fields[6]);
            r.outliers = parseNumber<int>(fields[7]);
            r.wearState = fields.size() > 8 ? fields[8] : "";
            r.usbSpeedMbps = fields.size() > 9 && !fields[9].empty() ? parseNumber<double>(fields[9]) : 0.0;
            // A tenth column since #352; older lines end before it. Read by index, so the builds
            // that know nothing of it read a line that has it as before.
            r.port = fields.size() > 10 ? fields[10] : "";
            records.push_back(r);
        } catch (const std::exception &) {
            // A malformed number: skip the line rather than lose the file.
        }
    }
    return records;
}

std::vector<StickPerformanceRecord> StickPerformanceHistory::readForRewrite() const
{
    std::string why;
    if (!infrastructure::lookAt(m_path).notThere() && !infrastructure::readWholeFile(m_path, &why)) {
        throw std::runtime_error("left as it is, could not read " + pathToUtf8(m_path) + ": " + why);
    }
    return readAll();
}

void StickPerformanceHistory::writeAll(const std::vector<StickPerformanceRecord> &records) const
{
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "# Seabass stick performance history: measured-at, stick id, label, score, streaming B/s, "
           "random read ms, small file ms, tail outliers, wear state, usb link mbps, port\n";
    for (const auto &r : records) {
        out << field(r.measuredAtUtc) << '\t' << field(r.stickIdentifier) << '\t' << field(r.stickLabel) << '\t'
            << r.score << '\t' << r.streamingBytesPerSecond << '\t' << r.randomReadMedianMs << '\t'
            << r.smallFileMedianMs << '\t' << r.outliers << '\t' << field(r.wearState) << '\t' << r.usbSpeedMbps
            << '\t' << field(r.port) << '\n';
    }
    std::error_code ec;
    fs::create_directories(m_path.parent_path(), ec);
    // Temp file, fsync, rename: a crash or a full disk mid-write leaves
    // the previous file intact rather than an empty one, like every
    // other store under infrastructure/local.
    if (!infrastructure::writeFileDurablyAtomic(pathToUtf8(m_path), out.str(), infrastructure::WhenOpen::Fail)) {
        throw std::runtime_error("could not write " + pathToUtf8(m_path));
    }
}

std::vector<StickPerformanceRecord> StickPerformanceHistory::forStick(const std::string &stickIdentifier) const
{
    std::vector<StickPerformanceRecord> out;
    for (const auto &r : readAll()) {
        if (r.stickIdentifier == stickIdentifier) {
            out.push_back(r);
        }
    }
    return out;
}

namespace
{

// Drops the oldest of this stick beyond the cap; other sticks untouched.
void capStick(std::vector<StickPerformanceRecord> &records, const std::string &stickIdentifier)
{
    int forThis = 0;
    for (const auto &r : records) {
        if (r.stickIdentifier == stickIdentifier) {
            ++forThis;
        }
    }
    for (auto it = records.begin(); it != records.end() && forThis > StickPerformanceHistory::kKeepPerStick;) {
        if (it->stickIdentifier == stickIdentifier) {
            it = records.erase(it);
            --forThis;
        } else {
            ++it;
        }
    }
}

}  // namespace

void StickPerformanceHistory::append(const StickPerformanceRecord &record)
{
    auto records = readForRewrite();
    records.push_back(record);
    capStick(records, record.stickIdentifier);
    writeAll(records);
}

void StickPerformanceHistory::adoptLegacyRecords(const std::string &legacyIdentifier, const std::string &identifier)
{
    if (legacyIdentifier.empty() || identifier.empty() || legacyIdentifier == identifier) {
        return;
    }
    auto records = readForRewrite();
    bool moved = false;
    for (auto &r : records) {
        if (r.stickIdentifier == legacyIdentifier) {
            r.stickIdentifier = identifier;
            moved = true;
        }
    }
    if (moved) {
        capStick(records, identifier);
        writeAll(records);
    }
}

void StickPerformanceHistory::setLatestWearState(const std::string &stickIdentifier, const std::string &wearState)
{
    auto records = readForRewrite();
    for (auto it = records.rbegin(); it != records.rend(); ++it) {
        if (it->stickIdentifier == stickIdentifier) {
            it->wearState = wearState;
            writeAll(records);
            return;
        }
    }
}

}  // namespace seabass::infrastructure::local
