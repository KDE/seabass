// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/path_key.hpp"
#include "infrastructure/local/cue_origins_file.hpp"

#include <charconv>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <system_error>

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
constexpr std::string_view RecordTag = "record\t";
constexpr std::string_view SumTag = "#sha256\t";
// A few hundred bytes a cue moved, a few hundred tracks a file on a stick
// of 100 000: a file of more than this is not one of these.
constexpr std::uintmax_t MaxBytes = 32u * 1024u * 1024u;
// Names tried for a file set aside before giving up.
constexpr int AsideNamesTried = 100;

std::function<void(const std::string &)> &afterWriteHook()
{
    static std::function<void(const std::string &)> hook;
    return hook;
}

std::function<std::optional<std::string>(const std::string &)> &readHook()
{
    static std::function<std::optional<std::string>(const std::string &)> hook;
    return hook;
}

CueOriginsWriteCounts &writeCounts()
{
    static CueOriginsWriteCounts counts;
    return counts;
}

std::string header()
{
    return std::string(Magic) + "\t" + std::to_string(CueOriginsFormatVersion) + "\n";
}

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

// Integers only (a pad number, a Unix time); doubles go through
// parseExactDouble().
template <class T>
bool parseNumber(std::string_view text, T &into)
{
    static_assert(std::is_integral_v<T>);
    // charconv-ok: T is an integer, asserted above (no_float_charconv_test cannot see a template's type)
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), into);
    return !text.empty() && ec == std::errc() && end == text.data() + text.size();
}

std::string cueLine(const CueOrigin &line)
{
    const CuePoint &o = line.origin;
    return "cue\t" + escapeManifestField(line.library) + "\t" + (o.kind == CuePoint::Kind::Hot ? "hot" : "memory")
        + "\t" + std::to_string(o.kind == CuePoint::Kind::Hot ? o.hotCueNumber : 0) + "\t" + (o.isLoop ? "1" : "0")
        + "\t" + exactDoubleText(o.positionMs) + "\t" + exactDoubleText(o.isLoop ? o.loopEndMs : 0.0) + "\t"
        + escapeManifestField(o.color) + "\t" + escapeManifestField(o.comment) + "\t" + exactDoubleText(line.lastMs)
        + "\t" + exactDoubleText(line.lastEndMs) + "\t" + escapeManifestField(line.movedBy) + "\t"
        + escapeManifestField(line.lastBy) + "\t" + std::to_string(line.firstUnix) + "\t"
        + std::to_string(line.lastUnix) + "\n";
}

// One cue line's fields, or why not.
std::optional<std::string> parseCueLine(const std::vector<std::string_view> &f, CueOrigin &line)
{
    if (f.size() != 15 || f[0] != "cue") {
        return "not a cue line";
    }
    const auto library = unescapeManifestField(f[1]);
    if (!library || library->empty()) {
        return "a bad library";
    }
    line.library = *library;
    if (f[2] != "hot" && f[2] != "memory") {
        return "a bad kind";
    }
    line.origin.kind = f[2] == "hot" ? CuePoint::Kind::Hot : CuePoint::Kind::Memory;
    if (!parseNumber(f[3], line.origin.hotCueNumber) || line.origin.hotCueNumber < 0
        || (line.origin.kind == CuePoint::Kind::Memory) != (line.origin.hotCueNumber == 0)) {
        return "a bad pad";
    }
    if (f[4] != "0" && f[4] != "1") {
        return "a bad loop flag";
    }
    line.origin.isLoop = f[4] == "1";
    const auto colour = unescapeManifestField(f[7]);
    const auto name = unescapeManifestField(f[8]);
    const auto movedBy = unescapeManifestField(f[11]);
    const auto lastBy = unescapeManifestField(f[12]);
    if (!parseExactDouble(f[5], line.origin.positionMs) || !parseExactDouble(f[6], line.origin.loopEndMs) || !colour
        || !name || !parseExactDouble(f[9], line.lastMs) || !parseExactDouble(f[10], line.lastEndMs) || !movedBy
        || movedBy->empty() || !lastBy || lastBy->empty() || !parseNumber(f[13], line.firstUnix)
        || !parseNumber(f[14], line.lastUnix)) {
        return "a bad field";
    }
    line.origin.color = *colour;
    line.origin.comment = *name;
    line.movedBy = *movedBy;
    line.lastBy = *lastBy;
    return std::nullopt;
}

// One block (its record line first), its key read already.
void parseBlock(CueOriginsBlock &block, const std::vector<std::string_view> &recordFields)
{
    const std::string &raw = block.raw;
    const auto damaged = [&](const std::string &why) {
        block.record.reset();
        block.error = why;
    };
    if (raw.back() != '\n') {
        return damaged("does not end with a newline: it was cut short");
    }
    const std::size_t lastLine = raw.rfind('\n', raw.size() - 2);
    if (lastLine == std::string::npos) {
        return damaged("has no #sha256 line");
    }
    const std::string_view sumLine(raw.data() + lastLine + 1, raw.size() - lastLine - 2);
    if (sumLine.substr(0, SumTag.size()) != SumTag) {
        return damaged("has no #sha256 line at its end");
    }
    const std::string_view body(raw.data(), lastLine + 1);
    if (hashing::toHex(hashing::Sha256::of(body)) != sumLine.substr(SumTag.size())) {
        return damaged("its #sha256 does not match: it was changed or damaged");
    }
    CueOrigins record;
    record.pathKey = block.key;
    const auto stickPath = unescapeManifestField(recordFields[2]);
    if (!stickPath) {
        return damaged("a bad stickPath");
    }
    record.stickPath = *stickPath;
    std::size_t start = body.find('\n') + 1;
    for (int n = 2; start < body.size(); ++n) {
        const std::size_t end = body.find('\n', start);
        CueOrigin line;
        if (const auto why = parseCueLine(splitTabs(body.substr(start, end - start)), line)) {
            return damaged("line " + std::to_string(n) + " of the record: " + *why);
        }
        record.cues.push_back(std::move(line));
        start = end + 1;
    }
    block.record = std::move(record);
}

}  // namespace

fs::path cueOriginsFile(const fs::path &stickRoot, const std::string &pathKey)
{
    const std::string hex = hashing::toHex(hashing::Sha256::of(std::string_view(pathKey)));
    if constexpr (CueOriginsFileLayout == CueOriginsLayout::FilePerShard) {
        return paths::stickCueOriginsDir(stickRoot) / (hex.substr(0, 2) + std::string(Suffix));
    }
    return paths::stickCueOriginsDir(stickRoot) / hex.substr(0, 2) / (hex.substr(2, 30) + std::string(Suffix));
}

std::string earlierCueOriginsKey(const std::string &pathKey)
{
    std::string earlier = application::jamoSpelledPathKey(pathKey);
    return earlier == pathKey ? std::string() : earlier;
}

void setCueOriginsAfterWriteHookForTesting(std::function<void(const std::string &file)> hook)
{
    afterWriteHook() = std::move(hook);
}

void setCueOriginsReadHookForTesting(std::function<std::optional<std::string>(const std::string &file)> hook)
{
    readHook() = std::move(hook);
}

CueOriginsWriteCounts cueOriginsWriteCounts(bool reset)
{
    const CueOriginsWriteCounts now = writeCounts();
    if (reset) {
        writeCounts() = {};
    }
    return now;
}

std::string serializeCueOrigins(const CueOrigins &record)
{
    std::string text = std::string(RecordTag) + escapeManifestField(record.pathKey) + "\t"
        + escapeManifestField(record.stickPath) + "\n";
    for (const CueOrigin &line : record.cues) {
        text += cueLine(line);
    }
    text += std::string(SumTag) + hashing::toHex(hashing::Sha256::of(std::string_view(text))) + "\n";
    return text;
}

std::string serializeCueOriginsFile(const std::vector<CueOrigins> &records)
{
    std::string text = header();
    for (const CueOrigins &record : records) {
        text += serializeCueOrigins(record);
    }
    return text;
}

CueOriginsFileContent parseCueOriginsFile(const std::string &text)
{
    CueOriginsFileContent out;
    const auto whole = [&](const std::string &why) {
        out = {};
        out.damagedWhole = true;
        out.error = why;
        return out;
    };
    const std::size_t headerEnd = text.find('\n');
    if (headerEnd == std::string::npos) {
        return whole("has no header line: not a Seabass record of cue origins, or cut short");
    }
    const auto headerFields = splitTabs(std::string_view(text).substr(0, headerEnd));
    if (headerFields.size() != 2 || headerFields[0] != Magic) {
        return whole("not a Seabass record of cue origins");
    }
    if (headerFields[1] != std::to_string(CueOriginsFormatVersion)) {
        const std::string version(headerFields[1]);
        whole("format version " + version + ", this Seabass reads " + std::to_string(CueOriginsFormatVersion));
        out.newerFormat = !version.empty() && version.size() < 9
            && version.find_first_not_of("0123456789") == std::string::npos && std::stoi(version) > CueOriginsFormatVersion;
        return out;
    }
    // Where each block starts: a line beginning "record<TAB>".
    std::vector<std::size_t> starts;
    for (std::size_t at = headerEnd + 1; at < text.size();) {
        if (std::string_view(text).substr(at, RecordTag.size()) == RecordTag) {
            starts.push_back(at);
        } else if (starts.empty()) {
            return whole("a line after the header that belongs to no record");
        }
        const std::size_t end = text.find('\n', at);
        at = end == std::string::npos ? text.size() : end + 1;
    }
    for (std::size_t i = 0; i < starts.size(); ++i) {
        CueOriginsBlock block;
        block.raw = text.substr(starts[i], (i + 1 < starts.size() ? starts[i + 1] : text.size()) - starts[i]);
        const std::size_t lineEnd = block.raw.find('\n');
        const auto fields = splitTabs(std::string_view(block.raw).substr(0, lineEnd));
        const auto key = fields.size() == 3 ? unescapeManifestField(fields[1]) : std::nullopt;
        if (!key || key->empty()) {
            // Whose it is cannot be told: any record of the file may be it.
            return whole("record " + std::to_string(i + 1) + " does not say whose it is");
        }
        block.key = *key;
        parseBlock(block, fields);
        out.blocks.push_back(std::move(block));
    }
    return out;
}

CueOriginsLookup lookupCueOrigins(const CueOriginsFileContent &file, const std::string &pathKey)
{
    CueOriginsLookup out;
    if (file.damagedWhole) {
        out.status = CueOriginsLookup::Status::Damaged;
        out.wholeFile = true;
        out.error = file.error;
        return out;
    }
    int found = 0;
    for (const CueOriginsBlock &block : file.blocks) {
        if (block.key != pathKey) {
            continue;
        }
        ++found;
        if (!block.record) {
            out.status = CueOriginsLookup::Status::Damaged;
            out.error = "the track's record " + block.error;
            out.record = {};
            return out;
        }
        out.status = CueOriginsLookup::Status::Found;
        out.record = *block.record;
    }
    if (found > 1) {
        out = {};
        out.status = CueOriginsLookup::Status::Damaged;
        out.error = "holds " + std::to_string(found) + " records of the track";
    }
    return out;
}

CueOriginsLookup parseCueOriginsBlock(const std::string &raw)
{
    return parseCueOrigins(serializeCueOriginsFile({}) + raw);
}

CueOriginsLookup parseCueOrigins(const std::string &text)
{
    const CueOriginsFileContent file = parseCueOriginsFile(text);
    CueOriginsLookup out;
    out.status = CueOriginsLookup::Status::Damaged;
    if (file.damagedWhole) {
        out.wholeFile = true;
        out.error = file.error;
    } else if (file.blocks.size() != 1) {
        out.error = "holds " + std::to_string(file.blocks.size()) + " records, not one";
    } else if (!file.blocks.front().record) {
        out.error = file.blocks.front().error;
    } else {
        out.status = CueOriginsLookup::Status::Found;
        out.record = *file.blocks.front().record;
    }
    return out;
}

StickCueOriginsStore::File StickCueOriginsStore::load(const fs::path &file) const
{
    using Status = CueOriginsLookup::Status;
    File out;
    const std::string name = pathToUtf8(file);
    const auto unreadable = [&](const std::string &why) {
        out = {};
        out.status = Status::Unreadable;
        out.error = name + " cannot be read (" + why + ")";
        return out;
    };
    std::error_code ec;
    const fs::file_status status = fs::symlink_status(file, ec);
    if (status.type() == fs::file_type::not_found) {
        return out;
    }
    if (ec || status.type() == fs::file_type::none || status.type() == fs::file_type::unknown) {
        return unreadable(ec ? ec.message() : std::string("what is there cannot be told"));
    }
    if (status.type() != fs::file_type::regular) {
        out.status = Status::Blocked;
        out.error = name + ": something other than a file is where the records go";
        return out;
    }
    if (readHook()) {
        if (const auto injected = readHook()(name)) {
            return unreadable(*injected);
        }
    }
    const std::uintmax_t size = fs::file_size(file, ec);
    if (ec) {
        return unreadable(ec.message());
    }
    out.status = Status::Found;
    if (size > MaxBytes) {
        out.content.damagedWhole = true;
        out.content.error = "is " + std::to_string(size) + " bytes, far more than records of cue origins take";
        return out;
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return unreadable("it cannot be opened");
    }
    out.bytes.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad() || out.bytes.size() != size) {
        return unreadable("it could not be read whole");
    }
    out.content = parseCueOriginsFile(out.bytes);
    return out;
}

CueOriginsLookup StickCueOriginsStore::find(const std::string &pathKey) const
{
    const fs::path file = cueOriginsFile(m_stickRoot, pathKey);
    const File loaded = load(file);
    CueOriginsLookup out;
    if (loaded.status != CueOriginsLookup::Status::Found) {
        out.status = loaded.status;
        out.error = loaded.error;
    } else {
        out = lookupCueOrigins(loaded.content, pathKey);
        if (!out.error.empty()) {
            out.error = pathToUtf8(file) + ": " + out.error;
        }
    }
    // A record a Seabass before 2fc51b528 kept of a Korean name given in
    // jamo: under that key, and in that key's file (#487).
    if (out.status == CueOriginsLookup::Status::None) {
        if (const std::string old = earlierCueOriginsKey(pathKey); !old.empty()) {
            CueOriginsLookup before = find(old);
            if (before.status == CueOriginsLookup::Status::Found) {
                before.record.pathKey = pathKey;
                return before;
            }
        }
    }
    return out;
}

std::string StickCueOriginsStore::asideNameFor(const fs::path &file, std::int64_t nowUnix,
                                               const std::set<std::string> &given) const
{
    const std::string base = pathToUtf8(file) + ".damaged-" + std::to_string(nowUnix);
    for (int n = 1; n <= AsideNamesTried; ++n) {
        const std::string name = n == 1 ? base : base + "-" + std::to_string(n);
        if (given.count(name) != 0) {
            continue;
        }
        std::error_code ec;
        const fs::file_type type = fs::symlink_status(pathFromUtf8(name), ec).type();
        if (type == fs::file_type::not_found) {
            return name;
        }
        if (ec || type == fs::file_type::none || type == fs::file_type::unknown) {
            throw std::runtime_error("cannot tell whether " + name + " is free ("
                                     + (ec ? ec.message() : std::string("unknown file type")) + ")");
        }
    }
    throw std::runtime_error("no free name to set " + pathToUtf8(file) + " aside: " + std::to_string(AsideNamesTried)
                             + " taken");
}

namespace
{

// `records` put in place of their blocks, or added after them; every other
// block (a damaged one too) stays byte for byte, in its place. The file's
// text. `name` says which file in an error.
std::string withRecordsPlaced(std::vector<CueOriginsBlock> blocks, const std::vector<CueOrigins> &records,
                              const std::string &name)
{
    for (const CueOrigins &record : records) {
        if (record.pathKey.empty()) {
            throw std::invalid_argument("a record of cue origins needs the track's key");
        }
        bool placed = false;
        for (CueOriginsBlock &block : blocks) {
            if (block.key != record.pathKey) {
                continue;
            }
            if (!block.record || placed) {
                throw std::runtime_error(name + ": the record of " + record.pathKey + " is damaged; not written over");
            }
            block.raw = serializeCueOrigins(record);
            block.record = record;
            placed = true;
        }
        if (!placed) {
            blocks.push_back({record.pathKey, serializeCueOrigins(record), record, {}});
        }
    }
    std::string text = header();
    for (const CueOriginsBlock &block : blocks) {
        text += block.raw;
    }
    return text;
}

}  // namespace

std::string cueOriginsFileWith(const std::string &fileBytes, const CueOrigins &record)
{
    std::vector<CueOriginsBlock> blocks;
    if (!fileBytes.empty()) {
        const CueOriginsFileContent content = parseCueOriginsFile(fileBytes);
        if (content.damagedWhole) {
            throw std::runtime_error("the cue origins file is damaged (" + content.error + ")");
        }
        blocks = content.blocks;
    }
    return withRecordsPlaced(std::move(blocks), {record}, "the cue origins file");
}

void StickCueOriginsStore::write(const fs::path &file, const Update &update)
{
    using Status = CueOriginsLookup::Status;
    const std::string name = pathToUtf8(file);
    const File was = load(file);
    if (was.status == Status::Blocked || was.status == Status::Unreadable) {
        throw std::runtime_error(was.error);
    }
    std::vector<CueOriginsBlock> blocks = was.status == Status::Found ? was.content.blocks : std::vector<CueOriginsBlock>{};
    std::string asideBytes;
    if (!update.asideKeys.empty() && was.status == Status::Found) {
        if (was.content.damagedWhole) {
            asideBytes = was.bytes;
            blocks.clear();
        } else {
            std::string moved;
            std::erase_if(blocks, [&](const CueOriginsBlock &block) {
                if (block.record || update.asideKeys.count(block.key) == 0) {
                    return false;
                }
                moved += block.raw;
                return true;
            });
            if (!moved.empty()) {
                asideBytes = header() + moved;
            }
        }
    }
    if (was.status == Status::Found && was.content.damagedWhole && asideBytes.empty()) {
        throw std::runtime_error(name + " is damaged (" + was.content.error + "); it is not written over");
    }
    std::erase_if(blocks, [&](const CueOriginsBlock &block) {
        return block.record && update.takeAway.count(block.key) != 0;
    });
    if (blocks.empty() && update.records.empty() && asideBytes.empty()) {
        if (was.status == Status::Found) {
            if (m_beforeChange) {
                m_beforeChange(name);
            }
            std::error_code ec;
            fs::remove(file, ec);
            if (ec) {
                throw std::runtime_error("cannot take away " + name + " (" + ec.message() + ")");
            }
            fsyncDirectoryContaining(name);
        }
        return;
    }
    const std::string text = withRecordsPlaced(std::move(blocks), update.records, name);
    if (asideBytes.empty() && was.status == Status::Found && was.bytes == text) {
        return;
    }
    if (!asideBytes.empty() && update.asideName.empty()) {
        throw std::invalid_argument("a record set aside needs a name to go to");
    }
    commit(file, was, text, update.asideName, asideBytes);
}

void StickCueOriginsStore::writeWhole(const fs::path &file, const std::string &bytes)
{
    using Status = CueOriginsLookup::Status;
    const std::string name = pathToUtf8(file);
    // What goes on the stick reads as records (a damaged block of another
    // track it carries is that track's, kept as it was).
    if (const CueOriginsFileContent incoming = parseCueOriginsFile(bytes); incoming.damagedWhole) {
        throw std::invalid_argument(name + ": what was to be written does not read as records of cue origins ("
                                    + incoming.error + "); nothing was written");
    }
    const File was = load(file);
    if (was.status == Status::Blocked || was.status == Status::Unreadable) {
        throw std::runtime_error(was.error);
    }
    // As write() refuses it: and a file too large to be read is loaded
    // without its bytes, which a failed read-back would put back as none.
    if (was.status == Status::Found && was.content.damagedWhole) {
        throw std::runtime_error(name + " is damaged (" + was.content.error + "); it is not written over");
    }
    commit(file, was, bytes, {}, {});
}

void StickCueOriginsStore::commit(const fs::path &file, const File &was, const std::string &text,
                                  const std::string &asideName, const std::string &asideBytes)
{
    using Status = CueOriginsLookup::Status;
    const std::string name = pathToUtf8(file);
    std::error_code ec;
    if (!fs::is_directory(m_stickRoot, ec)) {
        throw std::runtime_error(pathToUtf8(m_stickRoot) + " is not a directory");
    }
    if (m_beforeChange) {
        if (!asideBytes.empty()) {
            m_beforeChange(asideName);
        }
        m_beforeChange(name);
    }
    fs::create_directories(file.parent_path(), ec);
    if (ec) {
        throw std::runtime_error("cannot create " + pathToUtf8(file.parent_path()) + " (" + ec.message() + ")");
    }
    const auto removeAside = [&]() {
        if (!asideBytes.empty()) {
            std::error_code removeEc;
            fs::remove(pathFromUtf8(asideName), removeEc);
            fsyncDirectoryContaining(asideName);
        }
    };
    if (!asideBytes.empty()) {
        const fs::file_type there = fs::symlink_status(pathFromUtf8(asideName), ec).type();
        if (there != fs::file_type::not_found) {
            throw std::runtime_error(asideName + " is taken; nothing was set aside");
        }
        if (!writeFileDurablyAtomic(asideName, asideBytes)) {
            throw std::runtime_error("cannot write " + asideName);
        }
        ++writeCounts().asides;
    }
    if (!writeFileDurablyAtomic(name, text)) {
        const std::string note = lastReplaceNote();
        removeAside();
        throw std::runtime_error("cannot write " + name + note);
    }
    ++writeCounts().files;
    if (afterWriteHook()) {
        afterWriteHook()(name);
    }
    const File back = load(file);
    if (back.status != Status::Found || back.bytes != text) {
        std::string undone;
        if (was.status == Status::Found) {
            undone = writeFileDurablyAtomic(name, was.bytes) ? "put back as it was" : "could not be put back as it was";
        } else {
            std::error_code removeEc;
            fs::remove(file, removeEc);
            fsyncDirectoryContaining(name);
            undone = removeEc ? "could not be taken away again" : "taken away again";
        }
        removeAside();
        throw std::runtime_error(name + " does not read back as it was written"
                                 + (back.error.empty() ? std::string() : " (" + back.error + ")") + "; " + undone);
    }
}

void StickCueOriginsStore::keep(const CueOrigins &record)
{
    write(cueOriginsFile(m_stickRoot, record.pathKey), Update{{record}, {}, {}});
}

}  // namespace seabass::infrastructure::local
