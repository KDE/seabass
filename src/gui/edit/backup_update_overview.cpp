// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/backup_update_overview.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <utility>

#include "application/path_key.hpp"
#include "domain/product_names.hpp"
#include "domain/stick_track_matching.hpp"

namespace seabass::gui
{

namespace
{

using About = BackupUpdateRow::About;
using Group = BackupUpdateGroup::Kind;
using domain::NotCompared;
using domain::StickDifference;
using domain::ToldOnly;
using Kind = StickDifference::Kind;
using Verdict = StickDifference::Verdict;

const char *const Formats[] = {"rekordbox", "onelibrary", "engine"};

std::string libraryName(const std::string &format)
{
    return format == "engine"  ? std::string(domain::product_names::kEngineDj)
        : format == "onelibrary" ? std::string("OneLibrary")
                                 : std::string("DeviceLibrary");
}

std::string pathText(const std::vector<std::string> &titles)
{
    std::string text;
    for (const std::string &title : titles) {
        text += (text.empty() ? "" : " / ") + title;
    }
    return text;
}

// "3:07.4": two cues a beat apart must not read the same.
std::string timeText(double ms)
{
    const auto tenths = static_cast<long long>(std::llround(std::max(0.0, ms) / 100.0));
    const long long seconds = tenths / 10 % 60;
    return std::to_string(tenths / 600) + (seconds < 10 ? ":0" : ":") + std::to_string(seconds) + "." + std::to_string(tenths % 10);
}

std::string cueText(const domain::CuePoint &cue)
{
    std::string text = cue.isLoop ? "loop at " + timeText(cue.positionMs) + " to " + timeText(cue.loopEndMs)
                                  : "at " + timeText(cue.positionMs);
    return cue.comment.empty() ? text : text + " (" + cue.comment + ")";
}

std::string cueLine(const StickDifference &one)
{
    const domain::CuePoint &cue = one.cueOnA ? *one.cueOnA : *one.cueOnB;
    const std::string name = one.kind == Kind::HotCue && cue.hotCueNumber > 0
        ? "Hot cue " + std::to_string(cue.hotCueNumber)
        : one.kind == Kind::HotCue ? std::string("Hot cue") : std::string("Memory cue");
    if (one.cueOnA && one.cueOnB) {
        return name + ": " + cueText(*one.cueOnA) + " on the main stick, " + cueText(*one.cueOnB) + " on the backup stick";
    }
    return name + " " + cueText(cue) + ": only on the " + (one.cueOnA ? "main stick" : "backup stick");
}

std::string quoted(const std::string &text)
{
    return text.empty() ? "none" : "\"" + text + "\"";
}

std::string bothText(const std::string &what, const std::string &onMain, const std::string &onBackup)
{
    return what + ": " + onMain + " on the main stick, " + onBackup + " on the backup stick";
}

std::string starsText(const std::optional<int> &rating)
{
    return !rating || *rating <= 0 ? "none" : *rating == 1 ? "1 star" : std::to_string(*rating) + " stars";
}

About aboutOf(Kind kind)
{
    switch (kind) {
    case Kind::Track:
        return About::Track;
    case Kind::Rating:
    case Kind::Comment:
    case Kind::Genre:
        return About::Details;
    case Kind::HotCue:
    case Kind::MemoryCue:
        return About::Cues;
    case Kind::Grid:
    case Kind::Waveforms:
        return About::Analysis;
    case Kind::Playlist:
    case Kind::Member:
    case Kind::Order:
    case Kind::PlaylistRenamed:
        break;
    }
    return About::Playlist;
}

Group groupOf(const StickDifference &one)
{
    switch (one.verdict) {
    case Verdict::Ask:
        return Group::Ask;
    case Verdict::RemovedOnA:
        return Group::Removed;
    case Verdict::BackupsOwn:
        return Group::BackupsOwn;
    case Verdict::TakeFromA:
        break;
    }
    switch (aboutOf(one.kind)) {
    case About::Track:
        return Group::NewTracks;
    case About::Details:
        return Group::Details;
    case About::Cues:
        return Group::Cues;
    case About::Analysis:
        return Group::Analysis;
    case About::Playlist:
        break;
    }
    return Group::Playlists;
}

// Files and rows of one stick by place.
class Stick
{
public:
    explicit Stick(const StickToCompare &stick) : m_libraries(stick.libraries)
    {
        const auto pathKey = [](const std::string &path) { return application::normalizedPathKey(path); };
        for (const domain::Track &file : stick.files) {
            m_files.emplace(domain::stickPlaceKey(file.filePath, stick.root, pathKey), &file);
        }
        for (const auto &[format, library] : stick.libraries) {
            for (const domain::ComparedRow &row : library.rows) {
                m_rows.emplace(std::pair(format, row.place), &row);
            }
        }
    }

    const domain::Track *fileAt(const std::string &place) const
    {
        const auto found = m_files.find(place);
        return found == m_files.end() ? nullptr : found->second;
    }
    const domain::ComparedRow *rowAt(const std::string &format, const std::string &place) const
    {
        const auto found = m_rows.find(std::pair(format, place));
        return found == m_rows.end() ? nullptr : found->second;
    }
    const domain::ComparedPlaylist *playlist(const std::string &format, const std::vector<std::string> &titles) const
    {
        const auto library = m_libraries.find(format);
        if (library == m_libraries.end()) {
            return nullptr;
        }
        const auto &all = library->second.playlists;
        const auto found = std::find_if(all.begin(), all.end(), [&](const auto &one) { return one.titles == titles; });
        return found == all.end() ? nullptr : &*found;
    }

private:
    const domain::ComparedStick &m_libraries;
    std::map<std::string, const domain::Track *> m_files;
    std::map<std::pair<std::string, std::string>, const domain::ComparedRow *> m_rows;
};

class Overview
{
public:
    explicit Overview(const SticksCompared &compared) : m_compared(compared), m_main(compared.main), m_backup(compared.backup) {}

    BackupUpdateOverview all()
    {
        for (const StickDifference &one : m_compared.comparison.differences) {
            add(one);
        }
        for (const ToldOnly &one : m_compared.comparison.toldOnly) {
            add(one);
        }
        BackupUpdateOverview overview;
        for (auto &[key, row] : m_rows) {
            finish(row);
            if (overview.groups.empty() || overview.groups.back().kind != std::get<0>(key)) {
                overview.groups.push_back({std::get<0>(key), {}});
            }
            overview.groups.back().rows.push_back(std::move(row.shown));
        }
        for (BackupUpdateGroup &group : overview.groups) {
            std::stable_sort(group.rows.begin(), group.rows.end(), [](const BackupUpdateRow &a, const BackupUpdateRow &b) {
                return std::tuple(a.about, application::normalizedPathKey(a.artist), application::normalizedPathKey(a.title))
                    < std::tuple(b.about, application::normalizedPathKey(b.artist), application::normalizedPathKey(b.title));
            });
        }
        overview.notCompared = notes(overview.notComparedCount);
        overview.hasNote = m_compared.note.has_value();
        if (m_compared.noteNewer) {
            overview.noteTrouble = "A newer version of Seabass wrote what the backup stick knows of its last update.";
        } else if (!m_compared.noteTrouble.empty()) {
            overview.noteTrouble = "What the backup stick knows of its last update cannot be read.";
        }
        return overview;
    }

private:
    struct Row
    {
        BackupUpdateRow shown;
        std::set<std::string> formats;
        // Of a playlist both have: tracks put in and taken out, each once.
        std::set<std::string> added;
        std::set<std::string> removed;
        bool allTicked = true;
    };

    std::string nameOf(const std::string &placeOnA, const std::string &placeOnB) const
    {
        const domain::Track *file = m_main.fileAt(placeOnA);
        const std::string &place = file != nullptr || placeOnB.empty() ? placeOnA : placeOnB;
        if (file == nullptr) {
            file = m_backup.fileAt(placeOnB);
        }
        if (file == nullptr || file->title.empty()) {
            return place.substr(place.rfind('/') + 1);  // path-ok: a file's path
        }
        return file->artist.empty() ? file->title : file->artist + ": " + file->title;
    }

    void add(const StickDifference &one)
    {
        const About about = aboutOf(one.kind);
        const bool ofPlaylist = about == About::Playlist;
        // By where it is on the backup stick, if it is there: a file has one
        // place there, whatever the main stick did with it.
        std::string item = ofPlaylist ? std::string() : one.placeOnB.empty() ? "A" + one.placeOnA : "B" + one.placeOnB;
        if (ofPlaylist) {
            for (const std::string &title : one.titles.empty() ? one.titlesOnB : one.titles) {
                item += title + '\n';
            }
        }
        Row &row = m_rows[{groupOf(one), about, item}];
        BackupUpdateRow &shown = row.shown;
        shown.about = about;
        row.formats.insert(one.format);
        shown.keys.push_back(one.key);
        shown.declinedBefore = shown.declinedBefore || one.declinedBefore;
        row.allTicked = row.allTicked && one.ticked();
        if (ofPlaylist) {
            shown.title = pathText(one.titles.empty() ? one.titlesOnB : one.titles);
            if (shown.covers.empty()) {
                takeCovers(one, shown.covers);
            }
        } else {
            takeTrack(one.placeOnA, one.placeOnB, shown);
        }
        if (one.kind == Kind::Member) {
            const bool onMain = hasMember(m_main, one, one.titles, one.placeOnA);
            (onMain ? row.added : row.removed).insert(nameOf(one.placeOnA, one.placeOnB));
            return;
        }
        const std::string line = lineOf(one);
        if (!line.empty() && std::find(shown.lines.begin(), shown.lines.end(), line) == shown.lines.end()) {
            shown.lines.push_back(line);
        }
        if (one.partlyReadOnA) {
            const std::string partly = one.kind == Kind::Playlist ? "Some of its tracks are left out."
                                                                 : "The main stick's could not be read in full.";
            if (std::find(shown.lines.begin(), shown.lines.end(), partly) == shown.lines.end()) {
                shown.lines.push_back(partly);
            }
        }
    }

    void add(const ToldOnly &one)
    {
        Row &row = m_rows[{Group::ToldOnly, About::Details, "B" + one.placeOnB}];
        row.shown.about = About::Details;
        row.formats.insert(one.format);
        row.allTicked = false;
        takeTrack(one.placeOnA, one.placeOnB, row.shown);
        const char *what = "Title";
        switch (one.what) {
        case ToldOnly::What::Title:
            break;
        case ToldOnly::What::Artist:
            what = "Artist";
            break;
        case ToldOnly::What::Album:
            what = "Album";
            break;
        case ToldOnly::What::Key:
            what = "Key";
            break;
        }
        const std::string line = bothText(what, quoted(one.onA), quoted(one.onB));
        if (std::find(row.shown.lines.begin(), row.shown.lines.end(), line) == row.shown.lines.end()) {
            row.shown.lines.push_back(line);
        }
    }

    // The track's name, cover and what the player needs.
    void takeTrack(const std::string &placeOnA, const std::string &placeOnB, BackupUpdateRow &shown) const
    {
        const domain::Track *file = m_main.fileAt(placeOnA);
        shown.onMain = file != nullptr;
        if (file == nullptr) {
            file = m_backup.fileAt(placeOnB);
        }
        if (file == nullptr || file->title.empty()) {
            shown.title = nameOf(placeOnA, placeOnB);
        } else {
            shown.title = file->title;
            shown.artist = file->artist;
        }
        if (file == nullptr) {
            return;
        }
        const std::string &place = shown.onMain ? placeOnA : placeOnB;
        shown.artworkPath = file->artworkPath;
        shown.format = file->format;
        shown.sourceId = file->sourceId;
        const bool doubt = (shown.onMain ? m_compared.main : m_compared.backup).inDoubt.contains(place);
        shown.filePath = doubt ? std::string() : file->filePath;
        if (const domain::ComparedRow *row = (shown.onMain ? m_main : m_backup).rowAt(file->format, place)) {
            shown.cues = row->cues;
        }
    }

    // Of the playlist's first tracks that have one, as Browse does it.
    void takeCovers(const StickDifference &one, std::vector<std::string> &covers) const
    {
        const Stick *stick = &m_main;
        const domain::ComparedPlaylist *playlist = m_main.playlist(one.format, one.titles);
        if (playlist == nullptr) {
            stick = &m_backup;
            playlist = m_backup.playlist(one.format, one.titles.empty() ? one.titlesOnB : one.titles);
        }
        if (playlist == nullptr) {
            return;
        }
        for (const std::string &place : playlist->members) {
            const domain::Track *file = stick->fileAt(place);
            if (file == nullptr || file->artworkPath.empty()
                || std::find(covers.begin(), covers.end(), file->artworkPath) != covers.end()) {
                continue;
            }
            covers.push_back(file->artworkPath);
            if (covers.size() == 4) {
                return;
            }
        }
    }

    // Under a heading that does not say which stick has it.
    static bool sideIsAsked(const StickDifference &one)
    {
        return one.verdict == Verdict::Ask || one.verdict == Verdict::BackupsOwn;
    }

    static bool hasMember(const Stick &stick, const StickDifference &one, const std::vector<std::string> &titles,
                            const std::string &place)
    {
        const domain::ComparedPlaylist *playlist = stick.playlist(one.format, titles);
        return playlist != nullptr && !place.empty()
            && std::find(playlist->members.begin(), playlist->members.end(), place) != playlist->members.end();
    }

    std::string lineOf(const StickDifference &one) const
    {
        const domain::ComparedRow *a = m_main.rowAt(one.format, one.placeOnA);
        const domain::ComparedRow *b = m_backup.rowAt(one.format, one.placeOnB);
        switch (one.kind) {
        case Kind::Track: {
            const std::string where = a != nullptr ? "main stick" : "backup stick";
            // The other stick has the file, and not in this library.
            if (!one.placeOnA.empty() && !one.placeOnB.empty()) {
                return "In the " + libraryName(one.format) + " library only on the " + where;
            }
            return sideIsAsked(one) ? "Only on the " + where : std::string();
        }
        case Kind::Rating:
            return bothText("Rating", starsText(a != nullptr ? a->rating : std::nullopt),
                            starsText(b != nullptr ? b->rating : std::nullopt));
        case Kind::Comment:
            return bothText("Comment", quoted(a != nullptr ? a->comment : std::string()), quoted(b != nullptr ? b->comment : std::string()));
        case Kind::Genre:
            return bothText("Genre", quoted(a != nullptr ? a->genre : std::string()), quoted(b != nullptr ? b->genre : std::string()));
        case Kind::HotCue:
        case Kind::MemoryCue:
            return one.cueOnA || one.cueOnB ? cueLine(one) : std::string();
        case Kind::Grid:
            return analysisLine("beat grid", "Another beat grid", a ? a->grid : std::nullopt, b ? b->grid : std::nullopt);
        case Kind::Waveforms:
            return analysisLine("waveforms", "Other waveforms", a ? a->waveforms : std::nullopt, b ? b->waveforms : std::nullopt);
        case Kind::Playlist: {
            const domain::ComparedPlaylist *onMain = m_main.playlist(one.format, one.titles);
            const domain::ComparedPlaylist *playlist = onMain ? onMain : m_backup.playlist(one.format, one.titles);
            if (playlist == nullptr) {
                return {};
            }
            const std::string size = playlist->folder ? std::string("Folder")
                : playlist->members.size() == 1       ? std::string("1 track")
                                                      : std::to_string(playlist->members.size()) + " tracks";
            return sideIsAsked(one) ? size + ", only on the " + (onMain ? "main stick" : "backup stick") : size;
        }
        case Kind::Member:
            return {};
        case Kind::Order:
            return "Another order of the tracks";
        case Kind::PlaylistRenamed:
            return "Called " + quoted(pathText(one.titlesOnB)) + " on the backup stick";
        }
        return {};
    }

    static std::string memberLine(const std::set<std::string> &names, const std::string &where)
    {
        std::string text = (names.size() == 1 ? "1 track" : std::to_string(names.size()) + " tracks") + " only on the " + where + ": ";
        std::size_t said = 0;
        for (const std::string &name : names) {
            if (said == 3) {
                return text + " and " + std::to_string(names.size() - said) + " more";
            }
            text += (said == 0 ? "" : ", ") + name;
            ++said;
        }
        return text;
    }

    // One stick may have none at all.
    static std::string analysisLine(const std::string &what, const std::string &another, const std::optional<std::string> &onMain,
                                    const std::optional<std::string> &onBackup)
    {
        if (onMain && onMain->empty()) {
            return "No " + what + " on the main stick";
        }
        return onBackup && onBackup->empty() ? "No " + what + " on the backup stick" : another;
    }

    static void finish(Row &row)
    {
        BackupUpdateRow &shown = row.shown;
        if (!row.removed.empty()) {
            shown.lines.insert(shown.lines.begin(), memberLine(row.removed, "backup stick"));
        }
        if (!row.added.empty()) {
            shown.lines.insert(shown.lines.begin(), memberLine(row.added, "main stick"));
        }
        for (const char *format : Formats) {
            if (row.formats.contains(format)) {
                shown.libraries.push_back(format);
            }
        }
        shown.ticked = row.allTicked;
    }

    std::vector<BackupUpdateNote> notes(BackupUpdateNoteCount &count) const
    {
        // By the order of the reasons, each text once with all it is about:
        // the names by what they are of, as two tracks can share one.
        struct Told
        {
            std::map<std::string, std::string> names;
            bool ofPlaylists = false;
        };
        std::map<std::pair<int, std::string>, Told> texts;
        // A track is one, whichever stick's place a note has of it.
        std::map<std::string, std::string> onMain;
        for (const auto &pair : m_compared.paired.pairing.same) {
            onMain.emplace(pair.placeOnB, pair.placeOnA);
        }
        const auto idOf = [&onMain](const std::string &placeOnA, const std::string &placeOnB) {
            const auto paired = placeOnA.empty() ? onMain.find(placeOnB) : onMain.end();
            return !placeOnA.empty() ? "A" + placeOnA : paired != onMain.end() ? "A" + paired->second : "B" + placeOnB;
        };
        for (const auto &[place, why] : m_compared.paired.whyLeftOut) {
            // A stick can have hundreds of these, and they are no question.
            if (const domain::Track *file = m_main.fileAt(place); file != nullptr && !file->streamingSource.empty()) {
                texts[{-2, "Streaming tracks have no file on the stick, so an update leaves them out."}].names.emplace(
                    idOf(place, {}), nameOf(place, std::string()));
                continue;
            }
            texts[{-1, "Seabass cannot tell which track of the backup stick this is."}].names.emplace(
                idOf(place, {}), nameOf(place, std::string()) + " (" + why + ")");
        }
        std::set<std::string> libraries;
        for (const NotCompared &one : m_compared.comparison.notCompared) {
            Told &about = texts[{static_cast<int>(one.reason), textOf(one)}];
            if (!one.placeOnA.empty() || !one.placeOnB.empty()) {
                about.names.emplace(idOf(one.placeOnA, one.placeOnB), nameOf(one.placeOnA, one.placeOnB));
            } else if (!one.titles.empty()) {
                std::string id;
                for (const std::string &title : one.titles) {
                    id += title + '\n';
                }
                about.names.emplace(id, pathText(one.titles));
                about.ofPlaylists = true;
            } else if (one.reason == NotCompared::Reason::RowsUnplaced || one.reason == NotCompared::Reason::PlaylistsUnread) {
                count.more = true;  // the rest of the library is compared
            } else {
                libraries.insert(one.format);
            }
        }
        std::set<std::string> tracks;
        std::set<std::string> playlists;
        std::vector<BackupUpdateNote> result;
        for (auto &[key, about] : texts) {
            BackupUpdateNote note{key.second, {}, about.ofPlaylists};
            for (auto &[id, name] : about.names) {
                (about.ofPlaylists ? playlists : tracks).insert(id);
                note.names.push_back(std::move(name));
            }
            std::sort(note.names.begin(), note.names.end());
            result.push_back(std::move(note));
        }
        count.tracks = tracks.size();
        count.playlists = playlists.size();
        count.libraries = libraries.size();
        return result;
    }

    std::string textOf(const NotCompared &one) const
    {
        const std::string library = libraryName(one.format);
        switch (one.reason) {
        case NotCompared::Reason::LibraryUnreadable:
            return "The " + library + " library cannot be read on one of the sticks, so nothing in it is compared.";
        case NotCompared::Reason::LibraryOnlyOnA:
            return "The backup stick has no " + library + " library. It gets none.";
        case NotCompared::Reason::LibraryOnlyOnB:
            return "The " + library + " library is only on the backup stick. It is left alone.";
        case NotCompared::Reason::TwoRows:
            return "The " + library + " library has two entries for the same file.";
        case NotCompared::Reason::FileInDoubt: {
            if (const auto why = m_compared.main.inDoubt.find(one.placeOnA); why != m_compared.main.inDoubt.end()) {
                return "On the main stick: " + why->second;
            }
            if (const auto why = m_compared.backup.inDoubt.find(one.placeOnB); why != m_compared.backup.inDoubt.end()) {
                return "On the backup stick: " + why->second;
            }
            return "The file is in doubt on one of the sticks.";
        }
        case NotCompared::Reason::TrackNotTold:
            return "This may be a track whose place in the " + library + " library cannot be read.";
        case NotCompared::Reason::CuesUnread:
            return "The cues cannot be read in the " + library + " library.";
        case NotCompared::Reason::GenreUnread:
            return "The genre cannot be read in the " + library + " library.";
        case NotCompared::Reason::GridUnread:
            return "The beat grid cannot be read in the " + library + " library.";
        case NotCompared::Reason::WaveformsUnread:
            return "The waveforms cannot be read in the " + library + " library.";
        case NotCompared::Reason::TwoCuesOnAPad:
            return "The " + library + " library has two cues on one pad.";
        case NotCompared::Reason::CuesApart:
            return "The cues are a few hundredths of a second apart in the " + library
                + " library, which may be how the two sticks were written.";
        case NotCompared::Reason::PlaylistsUnread:
            return "The playlists of the " + library + " library cannot be read.";
        case NotCompared::Reason::TwoPlaylists:
            return "The " + library + " library has two playlists of this name in one folder.";
        case NotCompared::Reason::FolderAndPlaylist:
            return "This is a folder on one stick and a playlist on the other in the " + library + " library.";
        case NotCompared::Reason::MembersUnread:
            return "Not every track of this playlist can be read in the " + library + " library.";
        case NotCompared::Reason::RowsUnplaced:
            return "The " + library + " library has tracks on one of the sticks whose file is not on that stick or has a "
                   "name that cannot be read. They are not compared.";
        case NotCompared::Reason::NamesUnread:
            return "The artist, album or key cannot be read in the " + library + " library.";
        case NotCompared::Reason::StreamingTracks:
            return "This playlist has streaming tracks in the " + library + " library. They are left out, and the rest of it is "
                   "compared.";
        }
        return {};
    }

    const SticksCompared &m_compared;
    Stick m_main;
    Stick m_backup;
    std::map<std::tuple<Group, About, std::string>, Row> m_rows;
};

}  // namespace

BackupUpdateOverview backupUpdateOverview(const SticksCompared &compared)
{
    return Overview(compared).all();
}

}  // namespace seabass::gui
