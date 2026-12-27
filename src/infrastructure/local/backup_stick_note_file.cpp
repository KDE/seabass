// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/backup_stick_note_file.hpp"

#include <deque>
#include <fstream>
#include <initializer_list>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/local/gzip_text.hpp"
#include "infrastructure/local/record_text.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"

namespace seabass::infrastructure::local
{

namespace
{

namespace fs = std::filesystem;
using application::BackupStickNote;
using application::StickIdentity;
using domain::CuePoint;
using domain::SticksInCommon;
using stick_backup::escapeManifestField;
using stick_backup::unescapeManifestField;

constexpr std::string_view Magic = "seabass-backup-stick-note";
constexpr std::string_view TrailerPrefix = "#sha256\t";
// Only stops a damaged or hostile file from taking the machine's memory.
constexpr std::size_t MaxInflatedBytes = 256u * 1024u * 1024u;

// ---- reading -------------------------------------------------------

// The text above the #sha256 line, if that line vouches for it.
std::optional<std::string_view> verifiedBody(std::string_view text, std::string *problem)
{
    if (text.size() < 2 || text.back() != '\n') {
        *problem = "it does not end with a newline (truncated)";
        return std::nullopt;
    }
    const std::size_t before = text.rfind('\n', text.size() - 2);
    const std::size_t start = before == std::string_view::npos ? 0 : before + 1;
    const std::string_view trailer = text.substr(start, text.size() - 1 - start);
    if (!trailer.starts_with(TrailerPrefix)) {
        *problem = "it has no #sha256 line (truncated)";
        return std::nullopt;
    }
    const auto claimed = hashing::digestFromHex(trailer.substr(TrailerPrefix.size()));
    if (!claimed || hashing::Sha256::of(text.substr(0, start)) != *claimed) {
        *problem = "its contents do not match its #sha256 line";
        return std::nullopt;
    }
    return text.substr(0, start);
}

class Parser
{
public:
    std::optional<BackupStickNote> parse(std::string_view body, std::string *problem)
    {
        std::size_t number = 0;
        for (std::size_t start = 0; start < body.size();) {
            const std::size_t end = body.find('\n', start);
            const std::string_view text = body.substr(start, end - start);
            start = end + 1;
            ++number;
            m_fields = splitTabs(text);
            m_unescaped.clear();
            for (std::string_view &field : m_fields) {
                if (field.find('\\') == std::string_view::npos) {
                    continue;
                }
                std::optional<std::string> value = unescapeManifestField(field);
                if (!value) {
                    *problem = "line " + std::to_string(number) + " is badly escaped";
                    return std::nullopt;
                }
                field = m_unescaped.emplace_back(std::move(*value));
            }
            if (number == 1) {
                if (m_fields[0] != Magic) {
                    *problem = "it is not a Seabass backup note";
                    return std::nullopt;
                }
                int version = 0;
                if (m_fields.size() < 2 || !parseInteger(m_fields[1], version) || version != BackupStickNoteFormatVersion) {
                    m_newer = version > BackupStickNoteFormatVersion;
                    *problem = "it is of " + std::string(m_newer ? "a newer" : "another") + " format version than "
                        + std::to_string(BackupStickNoteFormatVersion);
                    return std::nullopt;
                }
            }
            if (!(number == 1 ? header() : line())) {
                *problem = "line " + std::to_string(number) + " is malformed";
                return std::nullopt;
            }
        }
        if (!m_main || !m_backup) {
            *problem = "it does not name both sticks";
            return std::nullopt;
        }
        return std::move(m_note);
    }

    bool newer() const { return m_newer; }

private:
    bool header()
    {
        if (m_fields.size() != 4 || !parseInteger(m_fields[2], m_note.updatedAtUnix)) {
            return false;
        }
        m_note.writer = m_fields[3];
        return true;
    }

    bool line()
    {
        const std::string_view kind = m_fields[0];
        // A line that belongs to the one above it has to stand right there.
        if (kind == "c") {
            return m_row != nullptr && cue();
        }
        m_row = nullptr;
        if (kind == "r") {
            return m_track != nullptr && row();
        }
        m_track = nullptr;
        if (kind == "m") {
            return m_playlist != nullptr && member();
        }
        m_playlist = nullptr;
        return kind == "s" ? stick() : kind == "t" ? track() : kind == "p" ? playlist() : kind == "x" ? declined() : false;
    }

    bool stick()
    {
        if (m_fields.size() != 6 || (m_fields[1] != "main" && m_fields[1] != "backup")) {
            return false;
        }
        const bool main = m_fields[1] == "main";
        bool &seen = main ? m_main : m_backup;
        StickIdentity &identity = main ? m_note.mainStick : m_note.backup;
        identity.hardwareSerial = m_fields[2];
        identity.filesystemUuid = m_fields[3];
        identity.label = m_fields[4];
        return !std::exchange(seen, true) && parseInteger(m_fields[5], identity.capacityBytes);
    }

    bool track()
    {
        if (m_fields.size() != 5 || m_fields[1].empty() || m_fields[2].empty()) {
            return false;
        }
        const auto [entry, added] = m_note.inCommon.tracks.try_emplace(std::string(m_fields[1]));
        entry->second.placeOnA = m_fields[2];
        m_track = &entry->second;
        return added && parseInteger(m_fields[3], m_track->sizeOnB) && parseInteger(m_fields[4], m_track->sizeOnA);
    }

    bool row()
    {
        if (m_fields.size() != 7 || m_fields[1].empty()) {
            return false;
        }
        const auto [entry, added] = m_track->rows.try_emplace(std::string(m_fields[1]));
        m_row = &entry->second;
        if (m_fields[2] != "-") {
            int rating = 0;
            if (!parseInteger(m_fields[2], rating)) {
                return false;
            }
            m_row->rating = rating;
        }
        m_row->comment = m_fields[3];
        m_row->genre = m_fields[4];
        m_row->grid = m_fields[5];
        m_row->waveforms = m_fields[6];
        return added;
    }

    bool cue()
    {
        CuePoint cue;
        if (m_fields.size() != 7 || (m_fields[1] != "hot" && m_fields[1] != "memory") || !parseInteger(m_fields[2], cue.hotCueNumber)
            || !parseDouble(m_fields[3], cue.positionMs) || !parseBool(m_fields[4], cue.isLoop)
            || !parseDouble(m_fields[5], cue.loopEndMs)) {
            return false;
        }
        cue.kind = m_fields[1] == "hot" ? CuePoint::Kind::Hot : CuePoint::Kind::Memory;
        cue.comment = m_fields[6];
        m_row->cues.push_back(std::move(cue));
        return true;
    }

    bool playlist()
    {
        bool folder = false;
        if (m_fields.size() < 4 || m_fields[1].empty() || !parseBool(m_fields[2], folder)) {
            return false;
        }
        const auto [entry, added] =
            m_note.inCommon.playlists[std::string(m_fields[1])].try_emplace(std::vector<std::string>(m_fields.begin() + 3, m_fields.end()));
        entry->second.folder = folder;
        m_playlist = &entry->second;
        return added;
    }

    bool member()
    {
        SticksInCommon::Member member;
        if (m_fields.size() != 3 || !parseBool(m_fields[1], member.placed) || m_fields[2].empty()) {
            return false;
        }
        member.placeOnB = m_fields[2];
        m_playlist->members.push_back(std::move(member));
        return true;
    }

    bool declined()
    {
        return m_fields.size() == 3 && !m_fields[1].empty() && m_note.inCommon.declined.emplace(m_fields[1], m_fields[2]).second;
    }

    BackupStickNote m_note;
    std::vector<std::string_view> m_fields;  // of the line, into the text or m_unescaped
    std::deque<std::string> m_unescaped;
    bool m_newer = false;
    bool m_main = false;
    bool m_backup = false;
    SticksInCommon::Track *m_track = nullptr;
    SticksInCommon::Row *m_row = nullptr;
    SticksInCommon::Playlist *m_playlist = nullptr;
};

// ---- writing -------------------------------------------------------

void addField(std::string &out, std::string_view field)
{
    if (field.find_first_of("\t\n\\") == std::string_view::npos) {
        out += field;
    } else {
        out += escapeManifestField(field);
    }
}

// `more`: fields after those, on the same line.
void addLine(std::string &out, std::initializer_list<std::string_view> fields, const std::vector<std::string> &more = {})
{
    for (const std::string_view field : fields) {
        addField(out, field);
        out += '\t';
    }
    for (const std::string &field : more) {
        addField(out, field);
        out += '\t';
    }
    out.back() = '\n';
}

std::string_view flag(bool value)
{
    return value ? "1" : "0";
}

std::string serialize(const BackupStickNote &note)
{
    std::string out;
    addLine(out, {Magic, std::to_string(BackupStickNoteFormatVersion), std::to_string(note.updatedAtUnix), note.writer});
    for (const bool main : {true, false}) {
        const StickIdentity &stick = main ? note.mainStick : note.backup;
        addLine(out, {"s", main ? "main" : "backup", stick.hardwareSerial, stick.filesystemUuid, stick.label,
                      std::to_string(stick.capacityBytes)});
    }
    for (const auto &[place, track] : note.inCommon.tracks) {
        addLine(out, {"t", place, track.placeOnA, std::to_string(track.sizeOnB), std::to_string(track.sizeOnA)});
        for (const auto &[format, row] : track.rows) {
            addLine(out, {"r", format, row.rating ? std::to_string(*row.rating) : std::string("-"), row.comment, row.genre, row.grid, row.waveforms});
            for (const CuePoint &cue : row.cues) {
                addLine(out, {"c", cue.kind == CuePoint::Kind::Hot ? "hot" : "memory", std::to_string(cue.hotCueNumber),
                              formatDouble(cue.positionMs), flag(cue.isLoop), formatDouble(cue.loopEndMs), cue.comment});
            }
        }
    }
    for (const auto &[format, playlists] : note.inCommon.playlists) {
        for (const auto &[titles, playlist] : playlists) {
            addLine(out, {"p", format, flag(playlist.folder)}, titles);
            for (const SticksInCommon::Member &member : playlist.members) {
                addLine(out, {"m", flag(member.placed), member.placeOnB});
            }
        }
    }
    for (const auto &[key, state] : note.inCommon.declined) {
        addLine(out, {"x", key, state});
    }
    const std::string hex = hashing::toHex(hashing::Sha256::of(out));
    return out + std::string(TrailerPrefix) + hex + '\n';
}

}  // namespace

std::optional<BackupStickNote> readBackupStickNote(const fs::path &stickRoot, std::string *error, bool *newer)
{
    if (error == nullptr) {
        throw std::invalid_argument("readBackupStickNote: the error out-parameter is required");
    }
    error->clear();
    if (newer != nullptr) {
        *newer = false;
    }
    const fs::path file = paths::stickBackupNote(stickRoot);
    const auto refuse = [&](const std::string &problem) {
        *error = pathToUtf8(file) + ": " + problem;
        return std::nullopt;
    };
    std::error_code ec;
    const fs::file_status status = fs::status(file, ec);
    if (status.type() == fs::file_type::not_found) {
        return std::nullopt;
    }
    if (ec) {
        return refuse("cannot look at it (" + ec.message() + ")");
    }
    if (status.type() != fs::file_type::regular) {
        return refuse("it is not a regular file");
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return refuse("cannot open it");
    }
    std::string text;
    std::string problem;
    if (!gunzip(in, false, MaxInflatedBytes, &text, &problem)) {
        return refuse(problem);
    }
    const std::optional<std::string_view> body = verifiedBody(text, &problem);
    Parser parser;
    std::optional<BackupStickNote> note = body ? parser.parse(*body, &problem) : std::nullopt;
    if (!note) {
        if (newer != nullptr) {
            *newer = parser.newer();
        }
        return refuse(problem);
    }
    return note;
}

bool writeBackupStickNote(const fs::path &stickRoot, const BackupStickNote &note,
                          const std::function<void(const std::string &)> &beforeWrite, std::string *error)
{
    if (error == nullptr || !beforeWrite) {
        throw std::invalid_argument("writeBackupStickNote: the beforeWrite hook and the error out-parameter are required");
    }
    error->clear();
    const std::string file = pathToUtf8(paths::stickBackupNote(stickRoot));
    const auto refuse = [&](const std::string &problem) {
        *error = file + ": not written: " + problem;
        return false;
    };
    // Read back before it is written: a note this Seabass would refuse later
    // is worth nothing.
    const std::string text = serialize(note);
    if (text.size() > MaxInflatedBytes) {
        return refuse("it would be too large");
    }
    std::string problem;
    const std::optional<std::string_view> body = verifiedBody(text, &problem);
    if (!body || !Parser().parse(*body, &problem)) {
        return refuse(problem);
    }
    const std::optional<std::string> compressed = gzipBytes(text, &problem);
    if (!compressed) {
        return refuse(problem);
    }
    std::error_code ec;
    if (!paths::isStickRoot(stickRoot, ec)) {
        return refuse("the stick is not there");
    }
    beforeWrite(file);
    if (!paths::makeFolderOnStick(paths::stickDir(stickRoot), stickRoot, ec)) {
        return refuse("cannot create its folder (" + ec.message() + ")");
    }
    if (!writeFileDurablyAtomic(file, *compressed)) {
        return refuse("the write failed; the file before it, if any, is as it was");
    }
    return true;
}

}  // namespace seabass::infrastructure::local
