// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "track_views.hpp"

#include <QCoreApplication>

#include <algorithm>
#include <limits>
#include <map>
#include <set>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "application/path_key.hpp"

namespace seabass::gui
{

namespace
{

// Without its accents, for the order and the filter.
QString withoutAccents(const QString &folded)
{
    if (std::all_of(folded.begin(), folded.end(), [](QChar c) { return c.unicode() < 0x80; })) {
        return folded;
    }
    QString plain;
    plain.reserve(folded.size());
    const QString apart = folded.normalized(QString::NormalizationForm_D);
    for (const QChar c : apart) {
        switch (c.unicode()) {
        // Letters Unicode does not take apart.
        case 0x00DF: plain += QLatin1String("ss"); break;
        case 0x00E6: plain += QLatin1String("ae"); break;
        case 0x0153: plain += QLatin1String("oe"); break;
        case 0x00F8: plain += QLatin1Char('o'); break;
        case 0x0142: plain += QLatin1Char('l'); break;
        case 0x0111: plain += QLatin1Char('d'); break;
        case 0x0131: plain += QLatin1Char('i'); break;
        default:
            if (c.category() != QChar::Mark_NonSpacing) {
                plain += c;
            }
        }
    }
    return plain;
}

QString plainText(const std::string &text)
{
    return withoutAccents(QString::fromStdString(application::foldedText(text)));
}

}  // namespace

QString TrackViews::keyFor(const QString &id) const
{
    QString key = m_open.empty() ? QString(Mark) : m_rows[m_open.back()].key + Below;
    key += id;
    return key;
}

void TrackViews::openFolder(const QString &id, const QString &name, const QString &readOnlyText,
                            const QString &orderName)
{
    TrackView row;
    const TrackView *above = m_open.empty() ? nullptr : &m_rows[m_open.back()];
    row.readOnlyText = readOnlyText.isEmpty() && above != nullptr ? above->readOnlyText : readOnlyText;
    row.orderName = orderName.isEmpty() && above != nullptr ? above->orderName : orderName;
    row.key = keyFor(id);
    row.name = name;
    row.depth = static_cast<int>(m_open.size());
    row.folder = true;
    m_byKey.insert(row.key, m_rows.size());
    m_open.push_back(m_rows.size());
    m_rows.push_back(std::move(row));
}

void TrackViews::addView(const QString &id, const QString &name, std::vector<std::string> tracks, bool combines)
{
    TrackView row;
    row.key = keyFor(id);
    row.name = name;
    row.depth = static_cast<int>(m_open.size());
    row.combines = combines;
    row.count = static_cast<int>(tracks.size());
    row.end = m_rows.size() + 1;
    row.folded = plainText(name.toStdString());
    if (!m_open.empty()) {
        row.readOnlyText = m_rows[m_open.back()].readOnlyText;
        row.orderName = m_rows[m_open.back()].orderName;
    }
    row.tracks = std::move(tracks);
    m_byKey.insert(row.key, m_rows.size());
    m_rows.push_back(std::move(row));
}

void TrackViews::closeFolder()
{
    const std::size_t at = m_open.back();
    const int inside = m_rows[at].depth + 1;
    closeFolder(static_cast<int>(std::count_if(m_rows.begin() + static_cast<std::ptrdiff_t>(at) + 1, m_rows.end(),
                                               [inside](const TrackView &row) { return row.depth == inside; })));
}

void TrackViews::closeFolder(int counted)
{
    TrackView &row = m_rows[m_open.back()];
    row.count = counted;
    row.end = m_rows.size();
    m_open.pop_back();
}

const TrackView *TrackViews::find(const QString &key) const
{
    const auto it = m_byKey.constFind(key);
    return it == m_byKey.constEnd() ? nullptr : &m_rows[*it];
}

QString TrackViews::current(const QString &key) const
{
    if (m_byKey.contains(key)) {
        return key;
    }
    if (const QStringList parts = partsOf(key); parts.size() > 1) {
        QStringList left;
        for (const QString &part : parts) {
            if (const TrackView *view = find(part); view != nullptr && view->combines) {
                left << part;
            }
        }
        return left.join(And);
    }
    const QString name = key.left(key.lastIndexOf(Below));
    // Up to a folder: the name itself is gone.
    if (name.isEmpty() || m_byKey.contains(name)) {
        return {};
    }
    QString found;
    for (const TrackView &row : m_rows) {
        if (row.key.startsWith(name + Below)) {
            if (!found.isEmpty()) {
                return {};
            }
            found = row.key;
        }
    }
    return found;
}

QStringList TrackViews::partsOf(const QString &key)
{
    return key.contains(QString(And) + Mark) ? key.split(And) : key.isEmpty() ? QStringList() : QStringList{key};
}

std::optional<TrackView> TrackViews::shown(const QString &key) const
{
    // An artist's name may hold any character: whole first, then as several.
    if (const TrackView *view = find(key)) {
        return *view;
    }
    const QStringList parts = partsOf(key);
    if (parts.size() < 2) {
        return std::nullopt;
    }
    std::vector<const TrackView *> views;
    for (const QString &part : parts) {
        const TrackView *view = find(part);
        if (view == nullptr || !view->combines) {
            return std::nullopt;
        }
        views.push_back(view);
    }
    TrackView all = *views.front();
    for (std::size_t i = 1; i < views.size(); ++i) {
        const std::unordered_set<std::string_view> have(views[i]->tracks.begin(), views[i]->tracks.end());
        std::erase_if(all.tracks, [&have](const std::string &id) { return !have.contains(id); });
        all.name += QStringLiteral(" + ") + views[i]->name;
    }
    all.key = key;
    all.count = static_cast<int>(all.tracks.size());
    return all;
}

QString TrackViews::with(const QString &shown, const QString &key) const
{
    const auto combines = [this](const QString &one) {
        const TrackView *view = find(one);
        return view != nullptr && view->combines;
    };
    QStringList parts = partsOf(shown);
    if (!combines(key) || !std::all_of(parts.cbegin(), parts.cend(), combines)) {
        return key;
    }
    if (parts.removeAll(key) == 0) {
        parts << key;
    }
    return parts.join(And);
}

QStringList TrackViews::listed(const QStringList &open, const QString &filter) const
{
    QStringList keys;
    if (filter.isEmpty()) {
        for (std::size_t i = 0; i < m_rows.size();) {
            const TrackView &row = m_rows[i];
            keys << row.key;
            i = row.folder && !open.contains(row.key) ? row.end : i + 1;
        }
        return keys;
    }
    const QString wanted = plainText(filter.toStdString());
    // The folders above the row looked at, and how many of them are listed.
    std::vector<const TrackView *> above;
    std::size_t aboveListed = 0;
    for (const TrackView &row : m_rows) {
        above.resize(static_cast<std::size_t>(row.depth));
        aboveListed = std::min(aboveListed, above.size());
        if (row.folder) {
            above.push_back(&row);
            continue;
        }
        if (!row.folded.contains(wanted)) {
            continue;
        }
        for (; aboveListed < above.size(); ++aboveListed) {
            keys << above[aboveListed]->key;
        }
        keys << row.key;
    }
    return keys;
}

namespace
{

constexpr char Separator = '\x1f';

std::string trimmed(const std::string &text)
{
    constexpr std::string_view blanks(" \t\r\n\0", 5);
    const std::size_t first = text.find_first_not_of(blanks);
    if (first == std::string::npos) {
        return {};
    }
    return text.substr(first, text.find_last_not_of(blanks) - first + 1);
}

// Texts folded once however often they come: a library names an artist on
// each of their tracks.
class FoldedTexts
{
public:
    const std::string &operator()(const std::string &text)
    {
        const auto [it, isNew] = m_folded.try_emplace(text);
        if (isNew) {
            it->second = application::foldedText(trimmed(text));
        }
        return it->second;
    }

private:
    std::unordered_map<std::string, std::string> m_folded;
};

// The spelling most of the tracks have, the first of equals.
template<typename Text>
std::string commonSpelling(const std::vector<std::size_t> &tracks, Text text)
{
    std::vector<std::pair<std::string, int>> spelled;
    std::unordered_map<std::string, std::size_t> at;
    for (const std::size_t i : tracks) {
        std::string name = application::composedPathSpelling(trimmed(text(i)));
        if (name.empty()) {
            continue;
        }
        const auto [it, isNew] = at.try_emplace(name, spelled.size());
        if (isNew) {
            spelled.emplace_back(std::move(name), 0);
        }
        ++spelled[it->second].second;
    }
    const auto best = std::max_element(spelled.begin(), spelled.end(),
                                       [](const auto &a, const auto &b) { return a.second < b.second; });
    return best == spelled.end() ? std::string() : best->first;
}

// A file's name for the order of files: case aside, and "2 x" before "10 x".
std::string filePlaceOf(const std::string &path)
{
    const std::string folded = application::foldedText(path);
    std::string place;
    place.reserve(folded.size() + 4);
    for (std::size_t i = 0; i < folded.size();) {
        if (folded[i] < '0' || folded[i] > '9') {
            place += folded[i++];
            continue;
        }
        const std::size_t end = std::min(folded.find_first_not_of("0123456789", i), folded.size());
        const std::size_t first = std::min(folded.find_first_not_of('0', i), end);
        // As many digits as it has, then the digits.
        place += static_cast<char>('0' + std::min<std::size_t>(end - first, 9));
        place.append(folded, first, end - first);
        i = end;
    }
    return place;
}

// "cd1", "disc 2", "disk-03": a folder inside an album's.
bool isDiscFolder(const std::string &folded)
{
    std::size_t at = 0;
    for (const std::string_view word : {"cd", "disc", "disk"}) {
        if (folded.starts_with(word)) {
            at = word.size();
            break;
        }
    }
    if (at == 0) {
        return false;
    }
    at = folded.find_first_not_of(" -_.", at);
    return at != std::string::npos && folded.size() - at <= 2
        && folded.find_first_not_of("0123456789", at) == std::string::npos;
}

// The artist an album is filed under where a guest is named with them:
// "queen feat. bowie" is Queen's. Only ever used among albums of one name.
std::string leadArtist(const std::string &folded)
{
    std::size_t end = folded.size();
    for (const std::string_view join : {" feat", " ft.", " ft ", " (feat", " (ft", " & ", ", ", " vs", " x ", " and "}) {
        end = std::min(end, folded.find(join));
    }
    return end == 0 ? folded : folded.substr(0, end);
}

struct AlbumFolder
{
    std::string key;     // the folder's application::normalizedPathKey
    std::string shown;   // both, to tell two apart by
    std::string disc;    // the disc's folder in it ("CD1/"), for the order
    bool byPlayer = false;  // rekordbox or Engine DJ made it of the tags
};

AlbumFolder albumFolderOf(const std::string &folder)
{
    AlbumFolder result;
    std::vector<std::string> parts;
    std::string whole = folder;
    std::replace(whole.begin(), whole.end(), '\\', '/');
    for (std::size_t from = 0; from <= whole.size();) {
        const std::size_t to = std::min(whole.find('/', from), whole.size());  // path-ok: a file's folders
        parts.push_back(whole.substr(from, to - from));
        from = to + 1;
    }
    const auto above = [&parts](std::size_t n) {
        return n < parts.size() ? application::foldedText(parts[parts.size() - 1 - n]) : std::string();
    };
    // <artist>/<album>, as rekordbox and Engine DJ lay a stick out.
    const auto byPlayer = [&above]() {
        return above(2) == "contents" || (above(2) == "music" && above(3) == "engine library");
    };
    // Not of an album that is called "CD1" itself.
    while (parts.size() > 1 && isDiscFolder(above(0)) && !byPlayer()) {
        whole.resize(whole.size() - parts.back().size() - 1);
        result.disc = parts.back() + "/" + result.disc;
        parts.pop_back();
    }
    result.key = application::normalizedPathKey(whole);
    result.shown = parts.size() > 1 ? parts[parts.size() - 2] + "/" + parts.back() : parts.back();
    result.byPlayer = byPlayer();
    return result;
}

struct Named
{
    std::string id;
    QString name;
    QString folded;
    QString plain;
    std::vector<std::size_t> tracks;

    void setName(const std::string &text)
    {
        name = QString::fromStdString(text);
        folded = QString::fromStdString(application::foldedText(text));
        plain = withoutAccents(folded);
    }
};

void sortByName(std::vector<Named> &names)
{
    std::sort(names.begin(), names.end(), [](const Named &a, const Named &b) {
        return std::tie(a.plain, a.folded, a.id) < std::tie(b.plain, b.folded, b.id);
    });
}

// The tracks of one album title, by album: {what tells it from the others of
// that name: its tracks}.
class AlbumsOfOneName
{
public:
    using Songs = std::vector<std::size_t>;

    AlbumsOfOneName(const std::vector<domain::Track> &tracks, FoldedTexts &folded) : m_tracks(tracks), m_folded(folded)
    {
        std::unordered_map<std::string, const std::string *> albumOf;
        for (std::size_t i = 0; i < tracks.size(); ++i) {
            const std::string &folder = folderOf(i).key;
            const std::string &album = folded(tracks[i].album);
            if (const auto [it, isNew] = albumOf.try_emplace(folder, &album); !isNew && *it->second != album) {
                m_mixedFolders.insert(folder);
            }
        }
    }

    std::map<std::string, Songs> apart(const Songs &all)
    {
        std::map<std::string, Songs> albums;
        Songs rest;
        // The album's artists named in a folder or for a lead artist.
        std::unordered_map<std::string, std::set<std::string>> namedBy;
        for (const std::size_t i : all) {
            const std::string &artist = m_folded(m_tracks[i].albumArtist);
            if (artist.empty()) {
                rest.push_back(i);
                continue;
            }
            albums["a" + artist].push_back(i);
            if (const std::string folder = folderTie(i); !folder.empty()) {
                namedBy[folder].insert(artist);
            }
            namedBy["l" + leadArtist(artist)].insert(artist);
        }
        const bool named = !albums.empty();

        // The others by what ties them together. A part goes with the one
        // album's artist its folder or its artist names.
        std::map<std::string, Songs> parts;
        for (auto &[what, songs] : tied(rest)) {
            std::set<std::string> artists;
            for (const std::size_t i : songs) {
                for (const std::string &tie : {folderTie(i), artistTie(i)}) {
                    if (const auto it = namedBy.find(tie); it != namedBy.end()) {
                        artists.insert(it->second.begin(), it->second.end());
                    }
                }
            }
            if (artists.size() == 1) {
                append(albums["a" + *artists.begin()], songs);
            } else {
                parts.emplace(what, std::move(songs));
            }
        }
        if (parts.empty()) {
            return albums;
        }
        const bool eachStandsApart = std::all_of(parts.begin(), parts.end(), [](const auto &part) {
            return part.second.size() >= SongsToStandApart;
        });
        if (eachStandsApart && (named || parts.size() > 1)) {
            albums.merge(parts);
            return albums;
        }
        // In doubt together, and with the album there is if it is only one.
        Songs &together = albums.size() == 1 ? albums.begin()->second : albums["c"];
        for (const auto &[what, songs] : parts) {
            append(together, songs);
        }
        return albums;
    }

    // Whose an album is, for one that shares its name.
    std::string whose(const Songs &album)
    {
        std::string by = commonSpelling(album, [this](std::size_t i) { return m_tracks[i].albumArtist; });
        if (!by.empty()) {
            return by;
        }
        // The artist of more than half of it: one song by somebody else does
        // not make it anybody's.
        std::map<std::string, Songs> byLead;
        for (const std::size_t i : album) {
            byLead[leadArtist(m_folded(m_tracks[i].artist))].push_back(i);
        }
        for (const auto &[lead, theirs] : byLead) {
            if (2 * theirs.size() > album.size()) {
                by = commonSpelling(theirs, [this](std::size_t i) { return m_tracks[i].artist; });
                return by.empty() ? std::string("No Artist") : by;
            }
        }
        return "Various Artists";
    }

    const AlbumFolder &folderOf(std::size_t track)
    {
        const std::string &path = m_tracks[track].filePath;
        const std::size_t cut = path.find_last_of("/\\");
        const std::string folder = cut == std::string::npos ? std::string() : path.substr(0, cut);
        const auto [it, isNew] = m_folders.try_emplace(folder);
        if (isNew && !folder.empty()) {
            it->second = albumFolderOf(folder);
        }
        return it->second;
    }

    // Where the track's file comes on its album: by its own name, as the
    // folders of a compilation are its artists'.
    std::string placeOnAlbum(std::size_t track)
    {
        const std::string &path = m_tracks[track].filePath;
        const std::size_t cut = path.find_last_of("/\\");
        return filePlaceOf(cut == std::string::npos ? path : folderOf(track).disc + path.substr(cut + 1));
    }

private:
    static void append(Songs &to, const Songs &songs) { to.insert(to.end(), songs.begin(), songs.end()); }

    // What a song has in common with others of its album; empty for nothing.
    // A player's folder says no more than the artist does, and one with songs
    // of other albums, such as a folder of downloads, says nothing.
    std::string folderTie(std::size_t track)
    {
        const AlbumFolder &folder = folderOf(track);
        return folder.key.empty() || folder.byPlayer || m_mixedFolders.contains(folder.key) ? std::string() : "f" + folder.key;
    }
    std::string artistTie(std::size_t track)
    {
        const std::string &artist = m_folded(m_tracks[track].artist);
        return artist.empty() ? std::string() : "l" + leadArtist(artist);
    }

    // The songs in parts that share no folder and no lead artist, each by the
    // first of its ties.
    std::map<std::string, Songs> tied(const Songs &songs)
    {
        // Each song points at one of its part, the part's first at itself.
        Songs towards(songs.size());
        const auto firstOf = [&towards](std::size_t at) {
            while (towards[at] != at) {
                towards[at] = towards[towards[at]];
                at = towards[at];
            }
            return at;
        };
        std::map<std::string, std::size_t> byTie;
        for (std::size_t at = 0; at < songs.size(); ++at) {
            towards[at] = at;
            for (const std::string &tie : {folderTie(songs[at]), artistTie(songs[at])}) {
                if (tie.empty()) {
                    continue;
                }
                const auto [it, isNew] = byTie.try_emplace(tie, at);
                if (!isNew) {
                    towards[firstOf(at)] = firstOf(it->second);
                }
            }
        }
        std::unordered_map<std::size_t, std::string> nameOf;
        for (const auto &[tie, at] : byTie) {
            nameOf.try_emplace(firstOf(at), tie);
        }
        std::map<std::string, Songs> parts;
        for (std::size_t at = 0; at < songs.size(); ++at) {
            // Those without any tie are one part, under "".
            const auto name = nameOf.find(firstOf(at));
            parts[name == nameOf.end() ? std::string() : name->second].push_back(songs[at]);
        }
        return parts;
    }

    const std::vector<domain::Track> &m_tracks;
    FoldedTexts &m_folded;
    std::unordered_map<std::string, AlbumFolder> m_folders;
    // By key, those that hold songs of more than one album name.
    std::unordered_set<std::string> m_mixedFolders;
};

// The tracks by the name `text` gives each; those without one under "".
template<typename Text>
std::unordered_map<std::string, std::vector<std::size_t>> byName(std::size_t count, FoldedTexts &folded, Text text)
{
    std::unordered_map<std::string, std::vector<std::size_t>> named;
    for (std::size_t i = 0; i < count; ++i) {
        named[folded(text(i))].push_back(i);
    }
    return named;
}

constexpr QChar IdEnd{0x1d};

// The id of a category or a tag among its siblings; the characters that part
// a key are not taken from a name.
QString myTagId(std::uint32_t id, const std::string &name)
{
    QString clean = QString::fromStdString(name);
    for (QChar &c : clean) {
        if (c.unicode() < 0x20) {
            c = QLatin1Char(' ');
        }
    }
    return QString::number(id) + IdEnd + clean;
}

const QString MyTagsId = QStringLiteral("mytags");

}  // namespace

QStringList TrackViews::myTagsGone(const QString &key) const
{
    QStringList names;
    for (const QString &part : partsOf(key)) {
        if (part.startsWith(myTagsKey() + Below) && find(part) == nullptr) {
            names << part.mid(part.lastIndexOf(IdEnd) + 1);
        }
    }
    return names;
}

QString myTagsKey()
{
    return QString(TrackViews::Mark) + MyTagsId;
}

QString myTagKey(const domain::MyTag &tag)
{
    return myTagsKey() + TrackViews::Below + myTagId(tag.categoryId, tag.category) + TrackViews::Below
        + myTagId(tag.id, tag.name);
}

TrackViews makeTrackViews(const std::vector<domain::Track> &tracks)
{
    TrackViews views;
    if (tracks.empty()) {
        return views;
    }
    FoldedTexts folded;
    const auto artistOf = [&tracks](std::size_t i) -> const std::string & { return tracks[i].artist; };
    const auto albumOf = [&tracks](std::size_t i) -> const std::string & { return tracks[i].album; };

    std::vector<Named> albums;
    std::vector<std::size_t> withoutAlbum;
    AlbumsOfOneName sameName(tracks, folded);
    for (auto &[name, all] : byName(tracks.size(), folded, albumOf)) {
        if (name.empty()) {
            withoutAlbum = std::move(all);
            continue;
        }
        auto apart = sameName.apart(all);
        std::map<std::string, int> labels;
        std::vector<std::pair<Named, std::string>> made;
        for (auto &[what, album] : apart) {
            Named row;
            row.id = name + Separator + what;
            row.tracks = std::move(album);
            std::string label = commonSpelling(row.tracks, albumOf);
            if (apart.size() > 1) {
                label += " (" + sameName.whose(row.tracks) + ")";
            }
            ++labels[application::foldedText(label)];
            made.emplace_back(std::move(row), std::move(label));
        }
        for (auto &[row, label] : made) {
            if (labels[application::foldedText(label)] > 1) {
                if (const std::string &where = sameName.folderOf(row.tracks.front()).shown; !where.empty()) {
                    label = commonSpelling(row.tracks, albumOf) + " (" + where + ")";
                }
            }
            row.setName(label);
            albums.push_back(std::move(row));
        }
    }
    sortByName(albums);

    std::vector<Named> artists;
    std::vector<std::size_t> withoutArtist;
    for (auto &[name, all] : byName(tracks.size(), folded, artistOf)) {
        if (name.empty()) {
            withoutArtist = std::move(all);
            continue;
        }
        Named row;
        row.id = name;
        row.setName(commonSpelling(all, artistOf));
        row.tracks = std::move(all);
        artists.push_back(std::move(row));
    }
    sortByName(artists);

    // Album by album, each in the order of its files, which start with the
    // track's number more often than not; what is on no album after that.
    std::vector<std::size_t> albumPlace(tracks.size(), std::numeric_limits<std::size_t>::max());
    std::vector<std::string> filePlace(tracks.size());
    for (std::size_t place = 0; place < albums.size(); ++place) {
        for (const std::size_t i : albums[place].tracks) {
            albumPlace[i] = place;
            filePlace[i] = sameName.placeOnAlbum(i);
        }
    }
    for (const std::size_t i : withoutAlbum) {
        filePlace[i] = filePlaceOf(tracks[i].filePath);
    }
    const auto idsInOrder = [&](std::vector<std::size_t> &rows) {
        std::sort(rows.begin(), rows.end(), [&](std::size_t a, std::size_t b) {
            return std::tie(albumPlace[a], filePlace[a], a) < std::tie(albumPlace[b], filePlace[b], b);
        });
        std::vector<std::string> ids;
        ids.reserve(rows.size());
        for (const std::size_t i : rows) {
            ids.push_back(tracks[i].sourceId);
        }
        return ids;
    };
    const auto addAll = [&](const QString &id, const QString &name, std::vector<Named> &rows,
                            std::vector<std::size_t> &without, const QString &withoutName) {
        views.openFolder(id, name,
                         QCoreApplication::translate("TrackViews",
                                                     "Seabass makes this list from the tags of the tracks, so it cannot be "
                                                     "changed here. The tracks themselves can, and they can be dragged onto "
                                                     "a playlist."),
                         QCoreApplication::translate("TrackViews", "album by album, in the order of the files"));
        for (Named &row : rows) {
            views.addView(QString::fromStdString(row.id), row.name, idsInOrder(row.tracks));
        }
        if (!without.empty()) {
            views.addView(QString(), withoutName, idsInOrder(without));
        }
        views.closeFolder(static_cast<int>(rows.size()));
    };
    addAll(QStringLiteral("artists"), QStringLiteral("Artists"), artists, withoutArtist, QStringLiteral("No Artist"));
    addAll(QStringLiteral("albums"), QStringLiteral("Albums"), albums, withoutAlbum, QStringLiteral("No Album"));

    // One vocabulary for all the tracks of a library.
    const auto carries = std::find_if(tracks.begin(), tracks.end(),
                                      [](const domain::Track &track) { return track.myTags.vocabulary != nullptr; });
    if (carries == tracks.end() || carries->myTags.vocabulary->tags.empty()) {
        return views;
    }
    const domain::MyTagVocabulary &vocabulary = *carries->myTags.vocabulary;
    std::unordered_map<std::uint32_t, std::vector<std::size_t>> having;
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        for (const domain::MyTag &tag : tracks[i].myTags.tags) {
            having[tag.id].push_back(i);
        }
    }
    views.openFolder(MyTagsId, QStringLiteral("My Tags"),
                     QCoreApplication::translate("TrackViews",
                                                 "This list is made from the tags given in rekordbox, so it cannot be "
                                                 "changed here. The tracks themselves can, and they can be dragged onto "
                                                 "a playlist."),
                     QCoreApplication::translate("TrackViews", "album by album, in the order of the files"));
    for (const auto &category : vocabulary.categories) {
        views.openFolder(myTagId(category.id, category.name), QString::fromStdString(category.name));
        for (const domain::MyTag &tag : vocabulary.tags) {
            if (tag.categoryId == category.id) {
                views.addView(myTagId(tag.id, tag.name), QString::fromStdString(tag.name), idsInOrder(having[tag.id]), true);
            }
        }
        views.closeFolder();
    }
    views.closeFolder(static_cast<int>(vocabulary.tags.size()));
    return views;
}

}  // namespace seabass::gui
