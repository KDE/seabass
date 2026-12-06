// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/cue_origins_file.hpp"

#include <charconv>
#include <functional>
#include <optional>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <vector>

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/exact_double_text.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"

namespace seabass::infrastructure::local
{

namespace
{

namespace fs = std::filesystem;
using domain::CueOrigin;
using domain::CueOrigins;
using domain::CuePoint;
using stick_backup::escapeManifestField;
using stick_backup::unescapeManifestField;

constexpr std::string_view Magic = "seabass-cue-origins";
constexpr std::string_view Suffix = ".tsv";
// A line per cue moved, a few hundred bytes: a record of megabytes is not
// one of these.
constexpr std::uintmax_t MaxBytes = 4u * 1024u * 1024u;

std::vector<std::string_view> splitTabs(std::string_view line)
{
    std::vector<std::string_view> fields;
    std::size_t start = 0;
    while (true) {
        const std::size_t tab = line.find('\t', start);
        fields.push_back(line.substr(start, tab == std::string_view::npos ? std::string_view::npos : tab - start));
        if (tab == std::string_view::npos) {
            return fields;
        }
        start = tab + 1;
    }
}

template <class T>
bool parseNumber(std::string_view text, T &into)
{
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), into);
    return !text.empty() && ec == std::errc() && end == text.data() + text.size();
}

bool parseMs(std::string_view text, double &into)
{
    return parseExactDouble(text, into);
}

std::string cueLine(const CueOrigin &line)
{
    const CuePoint &o = line.origin;
    return "cue\t" + escapeManifestField(line.library) + "\t" + (o.kind == CuePoint::Kind::Hot ? "hot" : "memory")
        + "\t" + std::to_string(o.kind == CuePoint::Kind::Hot ? o.hotCueNumber : 0) + "\t" + (o.isLoop ? "1" : "0")
        + "\t" + exactDoubleText(o.positionMs) + "\t" + exactDoubleText(o.isLoop ? o.loopEndMs : 0.0) + "\t"
        + escapeManifestField(o.color) + "\t" + escapeManifestField(o.comment) + "\t" + exactDoubleText(line.lastMs)
        + "\t" + exactDoubleText(line.lastEndMs) + "\t" + escapeManifestField(line.movedBy) + "\t"
        + std::to_string(line.firstUnix) + "\t" + std::to_string(line.lastUnix) + "\n";
}

std::optional<std::string> readWholeFile(const fs::path &file, std::string *problem)
{
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(file, ec);
    if (ec) {
        *problem = "cannot be read (" + ec.message() + ")";
        return std::nullopt;
    }
    if (size > MaxBytes) {
        *problem = "is " + std::to_string(size) + " bytes, far more than a record holds";
        return std::nullopt;
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        *problem = "cannot be opened";
        return std::nullopt;
    }
    std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad() || bytes.size() != size) {
        *problem = "cannot be read whole";
        return std::nullopt;
    }
    return bytes;
}

}  // namespace

static std::function<void(const std::string &)> &afterWriteHook()
{
    static std::function<void(const std::string &)> hook;
    return hook;
}

fs::path cueOriginsFile(const fs::path &stickRoot, const std::string &pathKey)
{
    const std::string hex = hashing::toHex(hashing::Sha256::of(std::string_view(pathKey)));
    return paths::stickCueOriginsDir(stickRoot) / hex.substr(0, 2) / (hex.substr(2, 30) + std::string(Suffix));
}

void setCueOriginsAfterWriteHookForTesting(std::function<void(const std::string &file)> hook)
{
    afterWriteHook() = std::move(hook);
}

std::string serializeCueOrigins(const CueOrigins &record)
{
    std::string text = std::string(Magic) + "\t" + std::to_string(CueOriginsFormatVersion) + "\n";
    text += "pathKey\t" + escapeManifestField(record.pathKey) + "\n";
    text += "stickPath\t" + escapeManifestField(record.stickPath) + "\n";
    for (const CueOrigin &line : record.cues) {
        text += cueLine(line);
    }
    text += "#sha256\t" + hashing::toHex(hashing::Sha256::of(std::string_view(text))) + "\n";
    return text;
}

CueOriginsLookup parseCueOrigins(const std::string &text)
{
    CueOriginsLookup out;
    const auto refuse = [&](const std::string &why) {
        out = {};
        out.status = CueOriginsLookup::Status::Damaged;
        out.error = why;
        return out;
    };
    if (text.size() < 2 || text.back() != '\n') {
        return refuse("does not end with a newline: it was cut short");
    }
    const std::size_t lastLine = text.rfind('\n', text.size() - 2);
    const std::size_t sumStart = lastLine == std::string::npos ? 0 : lastLine + 1;
    const std::string_view sumLine(text.data() + sumStart, text.size() - 1 - sumStart);
    constexpr std::string_view SumTag = "#sha256\t";
    if (sumLine.substr(0, SumTag.size()) != SumTag) {
        return refuse("has no #sha256 line at its end");
    }
    const std::string_view body(text.data(), sumStart);
    if (hashing::toHex(hashing::Sha256::of(body)) != sumLine.substr(SumTag.size())) {
        return refuse("its #sha256 does not match: it was changed or damaged");
    }
    std::vector<std::vector<std::string_view>> lines;
    for (std::size_t start = 0; start < body.size();) {
        const std::size_t end = body.find('\n', start);
        lines.push_back(splitTabs(body.substr(start, end - start)));
        start = end + 1;
    }
    if (lines.size() < 3 || lines[0].size() != 2 || lines[0][0] != Magic) {
        return refuse("not a Seabass record of cue origins");
    }
    if (lines[0][1] != std::to_string(CueOriginsFormatVersion)) {
        return refuse("format version " + std::string(lines[0][1]) + ", this Seabass reads "
                      + std::to_string(CueOriginsFormatVersion));
    }
    CueOrigins record;
    const auto key = lines[1].size() == 2 && lines[1][0] == "pathKey" ? unescapeManifestField(lines[1][1]) : std::nullopt;
    if (!key || key->empty()) {
        return refuse("line 2: a bad pathKey");
    }
    record.pathKey = *key;
    const auto stickPath =
        lines[2].size() == 2 && lines[2][0] == "stickPath" ? unescapeManifestField(lines[2][1]) : std::nullopt;
    if (!stickPath) {
        return refuse("line 3: a bad stickPath");
    }
    record.stickPath = *stickPath;
    for (std::size_t i = 3; i < lines.size(); ++i) {
        const auto &f = lines[i];
        const std::string where = "line " + std::to_string(i + 1) + ": ";
        if (f.size() != 14 || f[0] != "cue") {
            return refuse(where + "not a cue line");
        }
        CueOrigin line;
        const auto library = unescapeManifestField(f[1]);
        if (!library || library->empty()) {
            return refuse(where + "a bad library");
        }
        line.library = *library;
        if (f[2] != "hot" && f[2] != "memory") {
            return refuse(where + "a bad kind");
        }
        line.origin.kind = f[2] == "hot" ? CuePoint::Kind::Hot : CuePoint::Kind::Memory;
        if (!parseNumber(f[3], line.origin.hotCueNumber) || line.origin.hotCueNumber < 0
            || (line.origin.kind == CuePoint::Kind::Memory) != (line.origin.hotCueNumber == 0)) {
            return refuse(where + "a bad pad");
        }
        if (f[4] != "0" && f[4] != "1") {
            return refuse(where + "a bad loop flag");
        }
        line.origin.isLoop = f[4] == "1";
        const auto colour = unescapeManifestField(f[7]);
        const auto name = unescapeManifestField(f[8]);
        const auto movedBy = unescapeManifestField(f[11]);
        if (!parseMs(f[5], line.origin.positionMs) || !parseMs(f[6], line.origin.loopEndMs) || !colour || !name
            || !parseMs(f[9], line.lastMs) || !parseMs(f[10], line.lastEndMs) || !movedBy || movedBy->empty()
            || !parseNumber(f[12], line.firstUnix) || !parseNumber(f[13], line.lastUnix)) {
            return refuse(where + "a bad field");
        }
        line.origin.color = *colour;
        line.origin.comment = *name;
        line.movedBy = *movedBy;
        record.cues.push_back(std::move(line));
    }
    out.status = CueOriginsLookup::Status::Found;
    out.record = std::move(record);
    return out;
}

CueOriginsLookup StickCueOriginsStore::find(const std::string &pathKey) const
{
    const fs::path file = cueOriginsFile(m_stickRoot, pathKey);
    const std::string name = pathToUtf8(file);
    CueOriginsLookup out;
    const auto damaged = [&](const std::string &why) {
        out = {};
        out.status = CueOriginsLookup::Status::Damaged;
        out.error = name + ": " + why;
        return out;
    };
    std::error_code ec;
    const fs::file_status status = fs::symlink_status(file, ec);
    if (status.type() == fs::file_type::not_found) {
        return out;
    }
    if (ec) {
        return damaged("cannot be read (" + ec.message() + ")");
    }
    if (status.type() != fs::file_type::regular) {
        out = {};
        out.status = CueOriginsLookup::Status::Blocked;
        out.error = name + ": something other than a file is where the record goes";
        return out;
    }
    std::string problem;
    const std::optional<std::string> text = readWholeFile(file, &problem);
    if (!text) {
        return damaged(problem);
    }
    out = parseCueOrigins(*text);
    if (out.status == CueOriginsLookup::Status::Damaged) {
        out.error = name + ": " + out.error;
        return out;
    }
    if (out.record.pathKey != pathKey) {
        return damaged("holds the record of another track");
    }
    return out;
}

void StickCueOriginsStore::keep(const CueOrigins &record)
{
    if (record.pathKey.empty()) {
        throw std::invalid_argument("a record of cue origins needs the track's key");
    }
    const fs::path file = cueOriginsFile(m_stickRoot, record.pathKey);
    const std::string name = pathToUtf8(file);
    std::error_code ec;
    if (!fs::is_directory(m_stickRoot, ec)) {
        throw std::runtime_error(pathToUtf8(m_stickRoot) + " is not a directory");
    }
    const fs::file_status was = fs::symlink_status(file, ec);
    if (was.type() != fs::file_type::not_found && was.type() != fs::file_type::regular) {
        throw std::runtime_error(name + ": something other than a file is where the record goes");
    }
    // What is there now, to put back if the write does not read back.
    std::optional<std::string> before;
    if (was.type() == fs::file_type::regular) {
        std::string problem;
        before = readWholeFile(file, &problem);
        if (!before) {
            throw std::runtime_error(name + " " + problem);
        }
    }
    if (m_beforeChange) {
        m_beforeChange(name);
    }
    fs::create_directories(file.parent_path(), ec);
    if (ec) {
        throw std::runtime_error("cannot create " + pathToUtf8(file.parent_path()) + " (" + ec.message() + ")");
    }
    if (!writeFileDurablyAtomic(name, serializeCueOrigins(record))) {
        throw std::runtime_error("cannot write " + name);
    }
    if (afterWriteHook()) {
        afterWriteHook()(name);
    }
    const CueOriginsLookup back = find(record.pathKey);
    if (back.status != CueOriginsLookup::Status::Found || !(back.record == record)) {
        std::string undone;
        if (before) {
            undone = writeFileDurablyAtomic(name, *before) ? "put back as it was" : "could not be put back as it was";
        } else {
            std::error_code removeEc;
            fs::remove(file, removeEc);
            fsyncDirectoryContaining(name);
            undone = removeEc ? "could not be taken away again" : "taken away again";
        }
        throw std::runtime_error(name + " does not read back as it was written"
                                 + (back.error.empty() ? std::string() : " (" + back.error + ")") + "; " + undone);
    }
}

std::string StickCueOriginsStore::moveAside(const std::string &pathKey, std::int64_t nowUnix)
{
    const fs::path file = cueOriginsFile(m_stickRoot, pathKey);
    const std::string name = pathToUtf8(file);
    std::error_code ec;
    if (fs::symlink_status(file, ec).type() != fs::file_type::regular) {
        throw std::runtime_error(name + " is not a file to move aside");
    }
    std::string aside = name + ".damaged-" + std::to_string(nowUnix);
    for (int n = 2; fs::symlink_status(pathFromUtf8(aside), ec).type() != fs::file_type::not_found; ++n) {
        aside = name + ".damaged-" + std::to_string(nowUnix) + "-" + std::to_string(n);
    }
    if (m_beforeChange) {
        m_beforeChange(aside);
        m_beforeChange(name);
    }
    fs::rename(file, pathFromUtf8(aside), ec);
    if (ec) {
        throw std::runtime_error("cannot move " + name + " aside (" + ec.message() + ")");
    }
    fsyncDirectoryContaining(name);
    return aside;
}

}  // namespace seabass::infrastructure::local
