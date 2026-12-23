// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/stick_write_speed_history.hpp"

#include <chrono>
#include <locale>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <thread>

#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/local/app_data_directory.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/whole_file.hpp"

namespace seabass::infrastructure::local
{

namespace fs = std::filesystem;

namespace
{

// As in stick_performance_history.cpp: no tab or newline inside a field,
// and numbers in the classic locale whatever the GUI set.
std::string field(std::string value)
{
    for (char &c : value) {
        if (c == '\t' || c == '\n' || c == '\r') {
            c = ' ';
        }
    }
    return value;
}

double parseNumber(const std::string &text)
{
    std::istringstream in(text);
    in.imbue(std::locale::classic());
    double value{};
    in >> value;
    if (in.fail()) {
        throw std::invalid_argument("not a number: " + text);
    }
    return value;
}

bool sameSeries(const std::string &stickA, const domain::WriteSpeedSample &a, const std::string &stickB,
                const domain::WriteSpeedSample &b)
{
    return stickA == stickB && a.port == b.port && a.usbSpeedMbps == b.usbSpeedMbps && a.kind == b.kind;
}

}  // namespace

fs::path StickWriteSpeedHistory::defaultPath()
{
    return appDataDirectory() / "stick-write-speed-history.tsv";
}

StickWriteSpeedHistory::StickWriteSpeedHistory(fs::path path) : m_path(std::move(path)) {}

std::vector<StickWriteSpeedHistory::Line> StickWriteSpeedHistory::readAll() const
{
    std::vector<Line> lines;
    std::error_code ec;
    if (!fs::exists(longPathSafe(m_path), ec) && !ec) {
        return lines;
    }
    std::string why;
    const auto bytes = readWholeFile(m_path, &why);
    if (!bytes) {
        // Not an empty history: written back, that would lose every speed.
        throw std::runtime_error("could not read " + pathToUtf8(m_path) + ": " + why);
    }
    std::istringstream in(*bytes);
    std::string text;
    while (std::getline(in, text)) {
        if (!text.empty() && text.back() == '\r') {
            text.pop_back();
        }
        if (text.empty() || text[0] == '#') {
            continue;
        }
        std::vector<std::string> fields;
        std::string current;
        std::istringstream lineStream(text);
        while (std::getline(lineStream, current, '\t')) {
            fields.push_back(current);
        }
        if (fields.size() < 6) {
            continue;  // a line this code never wrote; leave it be
        }
        try {
            Line line;
            line.sample.measuredAtUtc = fields[0];
            line.stickIdentifier = fields[1];
            line.sample.port = fields[2];
            line.sample.usbSpeedMbps = parseNumber(fields[3]);
            line.sample.kind = fields[4];
            line.sample.value = parseNumber(fields[5]);
            lines.push_back(line);
        } catch (const std::exception &) {
            // A malformed number: skip the line rather than lose the file.
        }
    }
    return lines;
}

void StickWriteSpeedHistory::writeAll(const std::vector<Line> &lines) const
{
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out.precision(10);
    out << "# Seabass stick write speeds measured by saves: measured-at, stick id, port, usb link mbps, kind "
           "(write B/s, edit-engine s, edit-onelibrary s, fold s, baseline B/s), value\n";
    for (const auto &l : lines) {
        out << field(l.sample.measuredAtUtc) << '\t' << field(l.stickIdentifier) << '\t' << field(l.sample.port)
            << '\t' << l.sample.usbSpeedMbps << '\t' << field(l.sample.kind) << '\t' << l.sample.value << '\n';
    }
    std::error_code ec;
    fs::create_directories(m_path.parent_path(), ec);
    if (!infrastructure::writeFileDurablyAtomic(pathToUtf8(m_path), out.str(), infrastructure::WhenOpen::Fail)) {
        throw std::runtime_error("could not write " + pathToUtf8(m_path));
    }
}

std::vector<domain::WriteSpeedSample> StickWriteSpeedHistory::forStick(const std::string &stickIdentifier) const
{
    std::vector<domain::WriteSpeedSample> out;
    for (const auto &l : readAll()) {
        if (l.stickIdentifier == stickIdentifier) {
            out.push_back(l.sample);
        }
    }
    return out;
}

void StickWriteSpeedHistory::append(const std::string &stickIdentifier,
                                    const std::vector<domain::WriteSpeedSample> &samples)
{
    if (samples.empty()) {
        return;
    }
    // Two Seabass windows saving at once would each read the file, add
    // their own samples and write it whole: the later write would drop the
    // earlier one's. A lock beside the file makes read-and-write one step.
    // A save that finds it held waits a little (the other only rewrites a
    // small file) and then gives up rather than hold up the save; the
    // caller logs that and loses this save's samples, nothing else.
    std::error_code ec;
    fs::create_directories(m_path.parent_path(), ec);
    fs::path lockPath = m_path;
    lockPath += ".lock";
    std::unique_ptr<backup::StickWriteLock> lock;
    for (int attempt = 0; !lock; ++attempt) {
        try {
            lock = std::make_unique<backup::StickWriteLock>(lockPath);
        } catch (const backup::StickBusyError &) {
            if (attempt >= kLockAttempts) {
                throw std::runtime_error("another Seabass is writing " + pathToUtf8(m_path));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(kLockRetryMs));
        }
    }
    auto lines = readAll();
    for (const auto &sample : samples) {
        const Line added{stickIdentifier, sample};
        const int keep = sample.kind == domain::WriteSpeedSample::kBaseline ? 1 : kKeep;
        lines.push_back(added);
        int inSeries = 0;
        for (const auto &l : lines) {
            inSeries += sameSeries(l.stickIdentifier, l.sample, stickIdentifier, sample) ? 1 : 0;
        }
        for (auto it = lines.begin(); it != lines.end() && inSeries > keep;) {
            if (sameSeries(it->stickIdentifier, it->sample, stickIdentifier, sample)) {
                it = lines.erase(it);
                --inSeries;
            } else {
                ++it;
            }
        }
    }
    writeAll(lines);
}

}  // namespace seabass::infrastructure::local
