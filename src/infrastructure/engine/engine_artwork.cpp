// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/engine/engine_artwork.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/engine/engine_sqlite.hpp"
#include "infrastructure/media/volume_label.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/whole_file.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <map>
#include <set>
#include <system_error>
#include <unordered_map>
#include <utility>

#include "application/use_cases/fill_file_sizes.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/hashing/sha1.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/paths/seabass_paths.hpp"

namespace seabass::infrastructure::engine
{

namespace fs = std::filesystem;

namespace
{

constexpr std::string_view ImportedPrefix = "image://";
// The part of an imported reference that is the same on every machine --
// in both spellings, because the reference is the path as the *importing*
// computer wrote it, and Engine DJ on Windows writes
// "...\PIONEER\Artwork\00001\a5_m.jpg". Looking for the forward-slash
// form alone would have found nothing on a stick imported there: every
// track unrepairable, and the page telling the user "none of their images
// are on this stick" about a stick where all of them are.
constexpr std::string_view StickTail = "PIONEER/Artwork";
constexpr std::string_view StickTailWindows = "PIONEER\\Artwork";

fs::path databaseFile(const std::string &engineLibraryPath)
{
    return pathFromUtf8(engineLibraryPath) / "Database2" / "m.db";
}

fs::path artworkDirectory(const std::string &engineLibraryPath)
{
    return pathFromUtf8(engineLibraryPath) / "Artwork";
}

// The first bytes only: the audit asks this of every imported entry, and
// a full read of a thousand JPEGs to answer it would be a scan of its own.
// nullopt when those bytes did not come: that says nothing about the image.
std::optional<bool> readsAsImage(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(file, ec);
    if (!in || ec) {
        return std::nullopt;
    }
    std::array<char, 8> head{};
    in.read(head.data(), head.size());
    std::size_t came = static_cast<std::size_t>(in.gcount());
    if (const auto &hook = readStopsAtForTesting()) {
        if (const auto stop = hook(pathToUtf8(file)); stop && *stop < came) {
            came = *stop;
        }
    }
    if (came < std::min<std::uintmax_t>(size, head.size())) {
        return std::nullopt;
    }
    return !extensionForImage(std::string_view(head.data(), came)).empty();
}

bool isImageARepairCanName(const fs::path &file)
{
    return readsAsImage(file).value_or(false);
}

// Which of rekordbox's pictures a path names, whichever of its sizes and
// however it is spelled: "00001/a5.jpg" for ".../PIONEER/Artwork/00001/a5.jpg"
// and for the larger a5_m.jpg beside it. Only for comparing two. Empty when
// the path has no such part.
std::string rekordboxPictureOf(std::string_view path)
{
    std::string name(path);
    std::replace(name.begin(), name.end(), '\\', '/');
    const auto at = name.find(StickTail);
    if (at == std::string::npos) {
        return {};
    }
    name.erase(0, at + StickTail.size());
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (const auto dot = name.rfind('.'); dot != std::string::npos && dot >= 2 && name.compare(dot - 2, 2, "_m") == 0) {
        name.erase(dot - 2, 2);
    }
    return name;
}

// The larger size rekordbox keeps beside a picture (a5_m.jpg for a5.jpg).
fs::path largerSizeOf(const fs::path &picture)
{
    fs::path larger = picture;
    larger.replace_filename(picture.stem());
    larger += "_m";
    larger += picture.extension();
    return larger;
}

// The picture rekordbox's row names, in its larger size when that is there:
// what Engine's own import takes. Empty when neither is an image a repair
// can name.
std::string bestSizeOf(const std::string &picture)
{
    const fs::path named = pathFromUtf8(picture);
    if (const fs::path larger = largerSizeOf(named); isImageARepairCanName(larger)) {
        return pathToUtf8(larger);
    }
    return isImageARepairCanName(named) ? picture : std::string();
}

// The text hash Engine appears to give an image it keeps in the database:
// lowercase hex of a SHA-1 of its bytes, leading zeros dropped. Inferred,
// not documented: it matches the one untouched JPEG in a 4.5.0 library,
// while the others there were re-encoded after hashing.
std::string databaseImageHash(std::string_view image)
{
    const std::string hex = hashing::toHex(hashing::sha1(image));
    const auto first = hex.find_first_not_of('0');
    return first == std::string::npos ? std::string("0") : hex.substr(first);
}

// Whether the library keeps its covers in the database, decided from its
// own rows: those with a text hash (the database's kind, whether or not
// their image is still there) against those with a blob hash (files under
// Artwork/, as this project's library creator writes them); the larger
// kind wins. Libraries Engine DJ 4.5.0 migrated keep text rows while
// saying schema 3.0.2. Only a library with as many of one as the other,
// none included, is decided by its schema: 3.0.1 and earlier keep images
// in the column (libdjinterop's maintainer), later ones use files. A
// library without the image column uses files. Empty when the rows cannot
// be read, which decides nothing.
std::optional<bool> keepsCoversInDatabase(sqlite3 *handle, bool hasImageColumn)
{
    if (!hasImageColumn) {
        return false;
    }
    std::int64_t textRows = 0;
    std::int64_t blobRows = 0;
    {
        sqlite3_stmt *count = nullptr;
        if (sqlite3_prepare_v2(handle,
                               "SELECT coalesce(sum(typeof(hash) = 'text' AND hash != '' AND "
                               "substr(hash, 1, 8) != 'image://'), 0), coalesce(sum(typeof(hash) = 'blob' AND "
                               "length(hash) > 0 AND substr(hash, 1, 8) != 'image://'), 0) FROM AlbumArt;",
                               -1, &count, nullptr)
            != SQLITE_OK) {
            return std::nullopt;
        }
        if (sqlite3_step(count) != SQLITE_ROW) {
            sqlite3_finalize(count);
            return std::nullopt;
        }
        textRows = sqlite3_column_int64(count, 0);
        blobRows = sqlite3_column_int64(count, 1);
        sqlite3_finalize(count);
    }
    if (textRows != blobRows) {
        return textRows > blobRows;
    }
    sqlite3_stmt *stmt = nullptr;
    bool older = false;
    if (sqlite3_prepare_v2(handle,
                           "SELECT schemaVersionMajor, schemaVersionMinor, schemaVersionPatch FROM Information "
                           "ORDER BY id LIMIT 1;",
                           -1, &stmt, nullptr)
            == SQLITE_OK
        && sqlite3_step(stmt) == SQLITE_ROW) {
        const std::array<std::int64_t, 3> version = {sqlite3_column_int64(stmt, 0), sqlite3_column_int64(stmt, 1),
                                                     sqlite3_column_int64(stmt, 2)};
        older = version < std::array<std::int64_t, 3>{3, 0, 2};
    }
    sqlite3_finalize(stmt);
    return older;
}

// The image's bytes, or none: part of a file never passes for the whole
// (#296). A read that stops at a bad sector ends as the end of the file
// does, and the part that came would be written to the stick as the cover.
// `why`, when given, says what went wrong with an image that opened. One
// that does not open (gone since the scan) leaves it empty: that stays the
// quiet skip it always was, not a sign of a damaged stick.
std::string readImageFile(const fs::path &file, std::string *why = nullptr)
{
    std::string reason;
    bool opened = false;
    std::optional<std::string> bytes = readWholeFile(file, &reason, &opened);
    if (!bytes) {
        if (opened && why) {
            *why = std::move(reason);
        }
        return {};
    }
    return std::move(*bytes);
}

// Whether `shown` holds the picture rekordbox's row names, in one of its
// sizes, byte for byte. nullopt when they could not be read to compare them.
std::optional<bool> isRekordboxPicture(const std::string &shown, const std::string &named)
{
    const std::string bytes = readImageFile(pathFromUtf8(shown));
    if (bytes.empty()) {
        return std::nullopt;
    }
    bool compared = false;
    for (const fs::path &size : {largerSizeOf(pathFromUtf8(named)), pathFromUtf8(named)}) {
        const std::string other = readImageFile(size);
        if (other == bytes) {
            return true;
        }
        compared = compared || !other.empty();
    }
    return compared ? std::optional<bool>(false) : std::nullopt;
}

// Whether `reference` has the number of one of these pictures.
bool namesOneOf(std::string_view reference, const std::vector<std::string> &pictures)
{
    return std::any_of(pictures.begin(), pictures.end(), [picture = rekordboxPictureOf(reference)](const std::string &one) {
        return rekordboxPictureOf(one) == picture;
    });
}

// isRekordboxPicture() for every picture rekordbox has for a file: true when
// it is one of them, false only when it was compared with all of them.
std::optional<bool> isOneOf(const std::string &shown, const std::vector<std::string> &pictures)
{
    std::optional<bool> right = pictures.empty() ? std::nullopt : std::optional<bool>(false);
    for (const std::string &picture : pictures) {
        const std::optional<bool> same = isRekordboxPicture(shown, picture);
        if (same == std::optional<bool>(true)) {
            return true;
        }
        if (!same) {
            right.reset();
        }
    }
    return right;
}

// The first of them a repair can use, in its larger size when that is there.
std::string bestOf(const std::vector<std::string> &pictures)
{
    for (const std::string &picture : pictures) {
        if (std::string best = bestSizeOf(picture); !best.empty()) {
            return best;
        }
    }
    return {};
}

// The same as isOneOf(), going only by pictures `isSources` says are the
// source's: another library's can lie under the same name. `best`: the first
// of those a repair can use, in its larger size when that is there.
std::optional<bool> isOneOfTheSources(const std::string &shown, const std::vector<std::string> &pictures,
                                      const std::function<bool(const fs::path &)> &isSources, std::string &best)
{
    const std::string bytes = readImageFile(pathFromUtf8(shown));
    std::optional<bool> right = pictures.empty() || bytes.empty() ? std::nullopt : std::optional<bool>(false);
    for (const std::string &picture : pictures) {
        bool compared = false;
        for (const fs::path &size : {largerSizeOf(pathFromUtf8(picture)), pathFromUtf8(picture)}) {
            if (!isSources(size)) {
                continue;
            }
            const std::string other = readImageFile(size);
            if (!bytes.empty() && other == bytes) {
                return true;
            }
            compared = compared || !other.empty();
            if (best.empty() && isImageARepairCanName(size)) {
                best = pathToUtf8(size);
            }
        }
        if (!compared) {
            right.reset();
        }
    }
    return right;
}

// What rekordbox's list has for this audio file; nothing for a song it does
// not have, or has without a picture.
std::vector<std::string> rekordboxPicturesOf(const ArtworkSourceByTrackFile &sources, const std::string &trackFile)
{
    if (sources.empty() || trackFile.empty()) {
        return {};
    }
    const auto found = sources.find(artworkSourceKey(trackFile));
    return found == sources.end() ? std::vector<std::string>() : found->second;
}

}  // namespace

std::string artworkSourceKey(const std::string &trackFile)
{
    std::error_code ec;
    const fs::path file = pathFromUtf8(trackFile);
    const fs::path resolved = fs::weakly_canonical(file, ec);
    std::string key = pathToUtf8(ec ? file : resolved);
    std::transform(key.begin(), key.end(), key.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return key;
}

int ArtworkAudit::repairable() const
{
    return static_cast<int>(std::count_if(unreadable.begin(), unreadable.end(), hasACopy));
}

int ArtworkAudit::playerOnlyToCopy() const
{
    return static_cast<int>(std::count_if(playerOnly.begin(), playerOnly.end(), hasACopy));
}

bool hasACopy(const ArtworkEntry &entry)
{
    return !entry.imageOnStick.empty() || entry.otherSource;
}

std::string artworkFileName(std::span<const std::uint8_t> hash)
{
    static constexpr char Alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve((hash.size() + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 2 < hash.size(); i += 3) {
        const std::uint32_t triple = (hash[i] << 16) | (hash[i + 1] << 8) | hash[i + 2];
        out += Alphabet[(triple >> 18) & 0x3F];
        out += Alphabet[(triple >> 12) & 0x3F];
        out += Alphabet[(triple >> 6) & 0x3F];
        out += Alphabet[triple & 0x3F];
    }
    if (i + 1 == hash.size()) {
        const std::uint32_t triple = hash[i] << 16;
        out += Alphabet[(triple >> 18) & 0x3F];
        out += Alphabet[(triple >> 12) & 0x3F];
    } else if (i + 2 == hash.size()) {
        const std::uint32_t triple = (hash[i] << 16) | (hash[i + 1] << 8);
        out += Alphabet[(triple >> 18) & 0x3F];
        out += Alphabet[(triple >> 12) & 0x3F];
        out += Alphabet[(triple >> 6) & 0x3F];
    }
    return out;
}

namespace
{

// The name and place repairArtwork() gives these image bytes as a file:
// SHA-256 cut to 20 bytes, the width Engine's own rows use.
fs::path artworkFileForBytes(const fs::path &artworkDir, const std::string &bytes, const std::string &extension)
{
    const auto full = hashing::Sha256::of(std::as_bytes(std::span(bytes)));
    const std::span<const std::uint8_t> hash(full.data(), 20);
    return artworkDir / pathFromUtf8(artworkFileName(hash) + extension);
}

}  // namespace

std::string artworkFileForImage(const std::string &engineLibraryPath, const std::string &imageFile)
{
    // An image that does not read whole has no name: a repair refuses it.
    return artworkFileForImageBytes(engineLibraryPath, readImageFile(pathFromUtf8(imageFile)));
}

std::string artworkFileForImageBytes(const std::string &engineLibraryPath, const std::string &bytes)
{
    const std::string extension = extensionForImage(bytes);
    if (bytes.empty() || extension.empty()) {
        return {};
    }
    return pathToUtf8(artworkFileForBytes(artworkDirectory(engineLibraryPath), bytes, extension));
}

std::string cachedArtworkFile(const std::string &artworkDirectory, std::span<const std::uint8_t> hash, bool *anyFile,
                              bool checkBytes, bool *couldNotRead)
{
    const std::string name = artworkFileName(hash);
    for (const char *extension : {".jpg", ".jpeg", ".png"}) {
        const fs::path cached = pathFromUtf8(artworkDirectory) / pathFromUtf8(name + extension);
        const Looked looked = lookAt(cached);
        if (!looked.isFile()) {
            if (looked.cannotTell() && couldNotRead != nullptr) {
                *couldNotRead = true;
            }
            continue;
        }
        if (anyFile != nullptr) {
            *anyFile = true;
        }
        // There being a file is not the question a player asks. An
        // unclean unplug leaves directory entries whose data is gone: the
        // name is right, the size is zero, and Engine draws its grey
        // placeholder. Counting those as "a player can read this" is how a
        // stick reports every cover art fixed while the player shows
        // blanks, so the bytes have to say JPEG or PNG.
        if (!checkBytes) {
            return pathToUtf8(cached);
        }
        const std::optional<bool> image = readsAsImage(cached);
        if (!image && couldNotRead != nullptr) {
            *couldNotRead = true;
        }
        if (image.value_or(false)) {
            return pathToUtf8(cached);
        }
    }
    return {};
}

AlbumArtImageHeads::~AlbumArtImageHeads()
{
    sqlite3_blob_close(m_blob);
}

std::optional<std::string> AlbumArtImageHeads::of(std::int64_t albumArtId)
{
    // One handle moved from row to row: opening one per row costs a
    // statement's worth of work each time.
    const bool positioned = m_blob != nullptr
        ? sqlite3_blob_reopen(m_blob, albumArtId) == SQLITE_OK
        : sqlite3_blob_open(m_handle, "main", "AlbumArt", "albumArt", albumArtId, 0, &m_blob) == SQLITE_OK;
    if (!positioned) {
        // A failed reopen leaves the handle unusable; the next row opens
        // a fresh one.
        sqlite3_blob_close(m_blob);
        m_blob = nullptr;
        return std::nullopt;
    }
    std::string head(static_cast<size_t>(std::min(sqlite3_blob_bytes(m_blob), 12)), '\0');
    if (sqlite3_blob_read(m_blob, head.data(), static_cast<int>(head.size()), 0) != SQLITE_OK) {
        return std::nullopt;
    }
    return head;
}

std::optional<std::string> albumArtImageHead(sqlite3 *handle, std::int64_t albumArtId)
{
    return AlbumArtImageHeads(handle).of(albumArtId);
}

ArtworkStorage classifyArtworkReference(std::string_view reference, ReferenceType type)
{
    if (reference.empty()) {
        return ArtworkStorage::None;
    }
    if (reference.starts_with(ImportedPrefix)) {
        return ArtworkStorage::ImportedPath;
    }
    // A hash. Whether its file, or its image in the row, is there is the
    // caller's to check.
    return type == ReferenceType::Text ? ArtworkStorage::InDatabase : ArtworkStorage::Cached;
}

// The stick's volume label, which is what Engine OS mounts it under
// (/media/<label>). The volume's own where the system knows it: of two
// sticks with one name, the second is mounted here as NAME1. Else the name
// of the folder it is in, as for a stick opened as a folder. A Windows
// drive's root has no such name.
std::string volumeLabelOf(const std::string &stickRoot)
{
    if (auto label = media::mountedVolumeLabel(stickRoot)) {
        return *label;
    }
#if defined(_WIN32)
    if (pathFromUtf8(stickRoot).relative_path().empty()) {
        return {};
    }
#endif
    fs::path root = pathFromUtf8(stickRoot).lexically_normal();
    if (!root.has_filename()) {
        root = root.parent_path();
    }
    return pathToUtf8(root.filename());
}

namespace
{

// Where the label sits in a link a Denon player wrote,
// "image://fileart//media/<label>/...": its offset and length in
// `reference`, or nothing when the reference is no such link.
std::optional<std::pair<std::size_t, std::size_t>> mountedLabelIn(std::string_view reference)
{
    if (!reference.starts_with(ImportedPrefix)) {
        return std::nullopt;
    }
    std::string_view path = reference.substr(ImportedPrefix.size());
    // "image://fileart//media/..." as Engine writes it: the scheme's own
    // "fileart/" first, then the absolute path.
    const std::string_view scheme = "fileart/";
    if (path.starts_with(scheme)) {
        path.remove_prefix(scheme.size());
    }
    const std::string_view media = "/media/";
    if (!path.starts_with(media)) {
        return std::nullopt;
    }
    path.remove_prefix(media.size());
    const auto slash = path.find('/');  // path-ok: the stick label in an image file reference
    if (slash == std::string_view::npos || slash == 0) {
        return std::nullopt;
    }
    return std::make_pair(reference.size() - path.size(), slash);
}


}  // namespace

// Whether an imported path is one a Denon player wrote for this very
// stick: "/media/<label>/..." with the stick's own label, compared
// without case since FAT keeps labels in capitals and a player may not.
bool sameStickLabel(std::string_view a, std::string_view b)
{
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

bool importedPathIsThisStickOnAPlayer(std::string_view reference, const std::string &label)
{
    if (label.empty()) {
        return false;
    }
    const auto at = mountedLabelIn(reference);
    return at && sameStickLabel(reference.substr(at->first, at->second), label);
}

namespace
{

// A label a player can mount a stick under: not empty, and one path
// component.
bool isMountableLabel(const std::string &label)
{
    return !label.empty() && label.find('/') == std::string::npos && label.find('\\') == std::string::npos;  // path-ok: a stick label is one file path component
}

// Opens `databaseFile` without ever creating it.
sqlite3 *openExisting(const std::string &databaseFile, int flags, std::string *error)
{
    sqlite3 *handle = nullptr;
    if (sqlite3_open_v2(databaseFile.c_str(), &handle, flags, nullptr) != SQLITE_OK) {
        *error = "could not open " + databaseFile + (handle ? std::string(": ") + sqlite3_errmsg(handle) : std::string());
        if (handle) {
            sqlite3_close(handle);
        }
        return nullptr;
    }
    sqlite3_busy_timeout(handle, 5000);
    return handle;
}

std::function<bool(const std::string &reference)> linkTo(const std::string &label)
{
    return [label](const std::string &reference) { return importedPathIsThisStickOnAPlayer(reference, label); };
}

// Whether a link names the stick a backup was made of, by the label the
// backup recorded. One made on Linux before #660 has "MY_STICK" where the
// player's links say "MY STICK".
bool linkNamesBackedUpStick(std::string_view reference, const std::string &recordedLabel)
{
    if (importedPathIsThisStickOnAPlayer(reference, recordedLabel)) {
        return true;
    }
    const auto at = mountedLabelIn(reference);
    return at && media::recordedLabelMayBe(recordedLabel, reference.substr(at->first, at->second), true);
}

// The AlbumArt rows whose link is `wanted`: id, the hash's storage
// class and its bytes. Compared in C++ on the bytes: the column holds
// blobs of text, which LIKE does not see as text. False with *error set
// when the table cannot be read.
struct LinkRow
{
    std::int64_t id = 0;
    bool isText = false;
    std::string hash;
};

bool linksThat(sqlite3 *handle, const std::function<bool(const std::string &reference)> &wanted, std::vector<LinkRow> &rows,
               std::string *error)
{
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(handle, "SELECT id, hash FROM AlbumArt WHERE hash IS NOT NULL;", -1, &stmt, nullptr)
        != SQLITE_OK) {
        *error = std::string("could not read the art rows: ") + sqlite3_errmsg(handle);
        return false;
    }
    int step = SQLITE_ROW;
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
        const int type = sqlite3_column_type(stmt, 1);
        if (type != SQLITE_BLOB && type != SQLITE_TEXT) {
            continue;
        }
        const void *bytes = sqlite3_column_blob(stmt, 1);
        const int size = sqlite3_column_bytes(stmt, 1);
        if (bytes == nullptr || size <= 0) {
            continue;
        }
        std::string hash(static_cast<const char *>(bytes), static_cast<size_t>(size));
        if (!wanted(hash)) {
            continue;
        }
        rows.push_back({sqlite3_column_int64(stmt, 0), type == SQLITE_TEXT, std::move(hash)});
    }
    sqlite3_finalize(stmt);
    if (step != SQLITE_DONE) {
        *error = std::string("could not read the art rows: ") + sqlite3_errmsg(handle);
        return false;
    }
    return true;
}

}  // namespace

std::string stickLabelForArtwork(const std::string &stickRoot)
{
    return volumeLabelOf(stickRoot);
}

namespace
{
// In the transaction `handle` is in. The links in `leave` keep their name.
// -1 with *error set.
int relabelLinksIn(sqlite3 *handle, const std::function<bool(const std::string &reference)> &wanted,
                   const std::string &newLabel, const std::set<std::string> &leave, std::string *error)
{
    std::vector<LinkRow> rows;
    if (!linksThat(handle, wanted, rows, error)) {
        return -1;
    }
    sqlite3_stmt *update = nullptr;
    if (sqlite3_prepare_v2(handle, "UPDATE AlbumArt SET hash = ? WHERE id = ?;", -1, &update, nullptr) != SQLITE_OK) {
        *error = std::string("could not rename the cover links: ") + sqlite3_errmsg(handle);
        return -1;
    }
    int renamed = 0;
    for (const LinkRow &row : rows) {
        const auto at = mountedLabelIn(row.hash);
        if (leave.count(row.hash) != 0 || row.hash.compare(at->first, at->second, newLabel) == 0) {
            continue;  // or already spelled the new name
        }
        const std::string hash = row.hash.substr(0, at->first) + newLabel + row.hash.substr(at->first + at->second);
        sqlite3_reset(update);
        // In the storage class it had: Engine's import writes blobs of
        // text, and a reader that asks for one must still find one.
        if (row.isText) {
            sqlite3_bind_text(update, 1, hash.data(), static_cast<int>(hash.size()), SQLITE_TRANSIENT);
        } else {
            sqlite3_bind_blob(update, 1, hash.data(), static_cast<int>(hash.size()), SQLITE_TRANSIENT);
        }
        sqlite3_bind_int64(update, 2, row.id);
        if (sqlite3_step(update) != SQLITE_DONE) {
            // The reason is read before the statement goes: finalize
            // resets the handle's error to its own result.
            *error = std::string("could not rename a cover link: ") + sqlite3_errmsg(handle);
            sqlite3_finalize(update);
            return -1;
        }
        ++renamed;
    }
    sqlite3_finalize(update);
    return renamed;
}

int relabelLinks(const std::string &databaseFile, const std::string &label, const std::string &newLabel, std::string *error)
{
    sqlite3 *handle = openExisting(databaseFile, SQLITE_OPEN_READWRITE, error);
    if (handle == nullptr) {
        return -1;
    }
    const auto fail = [&](const std::string &what) {
        *error = what + ": " + sqlite3_errmsg(handle);
        sqlite3_exec(handle, "ROLLBACK;", nullptr, nullptr, nullptr);
        sqlite3_close(handle);
        return -1;
    };
    // IMMEDIATE: the rows are read and written under one write lock, so
    // nothing commits between the list and the rewrite.
    if (sqlite3_exec(handle, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        return fail("could not begin renaming the cover links");
    }
    const int renamed = relabelLinksIn(handle, linkTo(label), newLabel, {}, error);
    if (renamed < 0) {
        sqlite3_exec(handle, "ROLLBACK;", nullptr, nullptr, nullptr);
        sqlite3_close(handle);
        return -1;
    }
    if (sqlite3_exec(handle, "COMMIT;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        return fail("could not commit the renamed cover links");
    }
    sqlite3_close(handle);
    return renamed;
}
}  // namespace

int relabelImportedArtworkLinks(const std::string &databaseFile, const std::string &oldLabel,
                                const std::string &newLabel, std::string *error)
{
    if (!isMountableLabel(oldLabel) || !isMountableLabel(newLabel)) {
        *error = "a cover link can only be renamed from one stick name to another, not from \"" + oldLabel
                 + "\" to \"" + newLabel + "\"";
        return -1;
    }
    return relabelLinks(databaseFile, oldLabel, newLabel, error);
}

int countImportedArtworkLinks(const std::string &databaseFile, const std::string &label, std::string *error)
{
    sqlite3 *handle = openExisting(databaseFile, SQLITE_OPEN_READONLY, error);
    if (handle == nullptr) {
        return -1;
    }
    std::vector<LinkRow> rows;
    const bool read = linksThat(handle, linkTo(label), rows, error);
    sqlite3_close(handle);
    return read ? static_cast<int>(rows.size()) : -1;
}

std::string imageOnStickFor(std::string_view reference, const std::string &stickRoot)
{
    bool windowsSpelling = false;
    auto at = reference.find(StickTail);
    if (at == std::string_view::npos) {
        at = reference.find(StickTailWindows);
        windowsSpelling = at != std::string_view::npos;
    }
    if (at == std::string_view::npos) {
        return {};
    }
    std::string tail(reference.substr(at));
    if (windowsSpelling) {
        // Only for the spelling that matched with backslashes. A backslash
        // inside a forward-slash reference is part of a file name -- legal
        // on Linux and on exFAT mounted there -- and turning it into a
        // separator would look up a file that does not exist and report the
        // track unrepairable.
        std::replace(tail.begin(), tail.end(), '\\', '/');
    }
    // One appended component, so the forward slashes inside `tail` stay
    // literal rather than being re-split -- the same care the Engine
    // reader's own artwork resolution takes, for the same Windows reason.
    //
    // And caught, for that same reason: `tail` is raw bytes out of a
    // database column, and on Windows pathFromUtf8() decodes them to
    // wide characters and can throw when they are not valid UTF-8.
    // libdjinterop_engine_reader.cpp catches the same throw per row,
    // after a real Windows run did exactly that. Uncaught here it would
    // leave runScanTask's outer handler to turn one unreadable artwork
    // path into "the Engine scan failed", costing the user every missing
    // file, junk cue and playlist tally for the format.
    try {
        return pathToUtf8((pathFromUtf8(stickRoot) / pathFromUtf8(tail)).make_preferred());
    } catch (const std::exception &) {
        return {};
    }
}

ArtworkAudit auditArtwork(const std::string &engineLibraryPath, const ArtworkSourceByTrackFile &sources,
                          const ArtworkSourceProbe &hasOtherSource, const application::CancellationToken &cancel,
                          application::ProgressReporter &progress)
{
    ArtworkAudit audit;
    const fs::path db = databaseFile(engineLibraryPath);
    const fs::path artwork = artworkDirectory(engineLibraryPath);
    const std::string stickRoot = pathToUtf8(pathFromUtf8(engineLibraryPath).parent_path());
    const std::string stickLabel = volumeLabelOf(stickRoot);
    audit.stickLabel = stickLabel;

    // From a copy when a read would write beside m.db (#110).
    std::optional<StickDatabaseRead> read;
    try {
        read.emplace(StickDatabaseRead::file(db));
    } catch (const std::exception &e) {
        audit.error = "could not read " + pathToUtf8(db) + ": " + e.what();
        return audit;
    }
    sqlite3 *handle = nullptr;
    if (sqlite3_open_v2(read->pathUtf8().c_str(), &handle, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        audit.error = "could not read " + pathToUtf8(db);
        if (handle) {
            sqlite3_close(handle);
        }
        return audit;
    }
    // A save committing holds the database for a moment: waited out, as in
    // the other connections to it, from the first statement on.
    sqlite3_busy_timeout(handle, 5000);

    // Every Engine library this ships against has Track.path, but an
    // older or hand-made schema without it must still get its art
    // checked: without the column there is simply no rekordbox track to
    // match, not a failed scan.
    bool hasTrackPath = false;
    // And a schema whose AlbumArt has no image column keeps no images in
    // the database: its art is all files.
    bool hasImageColumn = false;
    try {
        hasTrackPath = hasColumn(handle, "Track", "path");
        hasImageColumn = hasColumn(handle, "AlbumArt", "albumArt");
    } catch (const std::exception &e) {
        audit.error = e.what();
        sqlite3_close(handle);
        return audit;
    }

    if (const auto storage = keepsCoversInDatabase(handle, hasImageColumn)) {
        audit.coversInDatabase = *storage;
    } else {
        audit.error = std::string("could not tell how the library keeps its covers: ") + sqlite3_errmsg(handle);
        sqlite3_close(handle);
        return audit;
    }

    // One read transaction for the row list and the tracks below, so both
    // see the same state of a database a save may be writing.
    if (sqlite3_exec(handle, "BEGIN;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        audit.error = std::string("could not begin reading the database: ") + sqlite3_errmsg(handle);
        sqlite3_close(handle);
        return audit;
    }

    // The first bytes of every image kept in the database, once per row
    // rather than once per track pointing at it, through one blob handle.
    std::unordered_map<std::int64_t, std::optional<std::string>> imageHeadByRow;
    if (hasImageColumn) {
        sqlite3_stmt *images = nullptr;
        const std::string listSql = "SELECT id FROM AlbumArt WHERE " + byteLengthSql("albumArt") + " > 0;";
        if (sqlite3_prepare_v2(handle, listSql.c_str(), -1, &images, nullptr) != SQLITE_OK) {
            audit.error = std::string("could not read the AlbumArt table: ") + sqlite3_errmsg(handle);
            sqlite3_close(handle);
            return audit;
        }
        std::vector<std::int64_t> rows;
        int step;
        while ((step = sqlite3_step(images)) == SQLITE_ROW) {
            rows.push_back(sqlite3_column_int64(images, 0));
        }
        sqlite3_finalize(images);
        if (step != SQLITE_DONE) {
            audit.error = std::string("could not read the AlbumArt table: ") + sqlite3_errmsg(handle);
            sqlite3_close(handle);
            return audit;
        }
        AlbumArtImageHeads heads(handle);
        // Not announced when there are none (a library that keeps its
        // covers as files): a phase with nothing to count would sweep.
        if (!rows.empty()) {
            progress.start("Reading cover images", rows.size());
        }
        size_t headsRead = 0;
        for (const std::int64_t row : rows) {
            imageHeadByRow[row] = heads.of(row);
            progress.tick(++headsRead);
        }
    }

    // The row count first, inside the same read transaction as the rows,
    // so the bar below has a total from its first tick. Unknown (0, a
    // sweeping bar) if the count itself cannot be read; the audit below
    // says what went wrong with the table.
    size_t trackRows = 0;
    if (sqlite3_stmt *count = nullptr;
        sqlite3_prepare_v2(handle, "SELECT COUNT(*) FROM Track;", -1, &count, nullptr) == SQLITE_OK) {
        if (sqlite3_step(count) == SQLITE_ROW) {
            trackRows = static_cast<size_t>(std::max<sqlite3_int64>(0, sqlite3_column_int64(count, 0)));
        }
        sqlite3_finalize(count);
    }
    progress.start("Checking cover art", trackRows);
    size_t rowsChecked = 0;

    sqlite3_stmt *stmt = nullptr;
    const std::string sqlText =
        std::string("SELECT t.id, t.title, t.artist, a.hash, t.albumArtId, ")
        + (hasTrackPath ? "t.path" : "NULL")
        + " FROM Track t LEFT JOIN AlbumArt a ON a.id = t.albumArtId ORDER BY t.id";
    const char *sql = sqlText.c_str();
    if (sqlite3_prepare_v2(handle, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        audit.error = std::string("could not read the Track table: ") + sqlite3_errmsg(handle);
        sqlite3_close(handle);
        return audit;
    }

    // Where a fault's image can come back from, in the order of how
    // close the copy is to the track: the rekordbox catalog on this same
    // stick first, then the audio file's own tags -- which is where both
    // libraries took their copies from in the first place.
    const auto findASourceFor = [&sources, &hasOtherSource](ArtworkEntry &entry) {
        for (const std::string &cover : rekordboxPicturesOf(sources, entry.trackFile)) {
            if (isImageARepairCanName(pathFromUtf8(cover))) {
                entry.imageOnStick = cover;
                return;
            }
        }
        if (hasOtherSource) {
            entry.otherSource = hasOtherSource(entry);
        }
    };

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        // Per row: the page this runs for may be gone, and whoever left it
        // waits for this to stop before the stick is anyone else's.
        if (cancel.cancelled()) {
            sqlite3_finalize(stmt);
            sqlite3_close(handle);
            throw application::OperationCancelled();
        }
        // Rows finished before this one: every branch below ends the row
        // with a continue, so the count is taken on the way in.
        progress.tick(rowsChecked++);
        ArtworkEntry entry;
        entry.trackId = sqlite3_column_int64(stmt, 0);
        if (const unsigned char *title = sqlite3_column_text(stmt, 1)) {
            entry.title = reinterpret_cast<const char *>(title);
        }
        if (const unsigned char *artist = sqlite3_column_text(stmt, 2)) {
            entry.artist = reinterpret_cast<const char *>(artist);
        }
        if (const unsigned char *trackPath = sqlite3_column_text(stmt, 5)) {
            // Engine stores it relative to the library directory
            // ("../Contents/..."), which is where the rekordbox catalog's
            // own absolute paths meet it.
            std::error_code pathEc;
            const fs::path absolute = fs::weakly_canonical(
                pathFromUtf8(engineLibraryPath) / pathFromUtf8(reinterpret_cast<const char *>(trackPath)), pathEc);
            entry.trackFile = pathEc ? std::string() : pathToUtf8(absolute);
        }
        // Asked before the value is read: reading it may convert it.
        const ReferenceType referenceType =
            sqlite3_column_type(stmt, 3) == SQLITE_TEXT ? ReferenceType::Text : ReferenceType::Blob;
        const void *blob = sqlite3_column_blob(stmt, 3);
        const int size = sqlite3_column_bytes(stmt, 3);
        const bool pointsAtArt = sqlite3_column_type(stmt, 4) != SQLITE_NULL;
        const std::int64_t albumArtId = sqlite3_column_int64(stmt, 4);

        // A row holding bytes in albumArt is decided by them. A JPEG or
        // PNG is what a player shows, whatever the hash says. Anything else
        // (an image in another format, or bytes that are no picture) is
        // left alone: Seabass cannot tell a real cover from damage there,
        // so it neither writes over the row nor points a track away from
        // it, and does not count it as a fault. The one exception is a
        // file the row's blob hash names under Artwork/, which a player
        // finds whatever the column holds.
        if (const auto image = pointsAtArt ? imageHeadByRow.find(albumArtId) : imageHeadByRow.end();
            image != imageHeadByRow.end()) {
            audit.tracksWithArt++;
            const std::string_view hashBytes(static_cast<const char *>(blob), blob ? static_cast<size_t>(size) : 0);
            if (!image->second) {
                // Could not be read to see what it holds: not a verdict.
                entry.storage = ArtworkStorage::InDatabaseUnchecked;
                entry.reference = std::string(hashBytes);
                audit.unchecked.push_back(std::move(entry));
                continue;
            }
            if (!extensionForImage(*image->second).empty()) {
                audit.readableByAPlayer++;
                continue;
            }
            if (referenceType == ReferenceType::Blob && size > 0 && !hashBytes.starts_with(ImportedPrefix)
                && !cachedArtworkFile(pathToUtf8(artwork),
                                      std::span<const std::uint8_t>(static_cast<const std::uint8_t *>(blob),
                                                                    static_cast<size_t>(size)))
                        .empty()) {
                audit.readableByAPlayer++;
                continue;
            }
            entry.storage = ArtworkStorage::InDatabaseLeftAlone;
            entry.reference = std::string(hashBytes);
            audit.leftAlone.push_back(std::move(entry));
            continue;
        }
        if (blob == nullptr || size <= 0) {
            // Nothing to find the art by, which is two different things.
            //
            // Engine's way of saying "this track has no cover" is not a
            // missing albumArtId. It is a seeded row at id 1 with nothing
            // in it: Engine 2.x and 3.x write AlbumArt (1, NULL, NULL),
            // libdjinterop (1, '', NULL) (its schema_*.cpp, and the
            // firmware reference dumps under testdata/ref), and art-less
            // tracks point at it. An empty text hash with no image is the
            // same row wherever it sits. 0 names no row at all. All are "no
            // art asked for", and reporting them would put a permanent,
            // unfixable warning on every healthy library: most tracks on
            // most sticks have no cover. The seed is told by its id
            // because nothing else sets it apart; a library whose row 1
            // holds a hash or an image is decided by that content above.
            //
            // What is left -- a row of its own whose hash is NULL or an
            // empty blob -- is art asked for that nothing can resolve. The
            // committed fixture has two of those (two tracks at AlbumArt
            // 469, hash NULL), and counting them as "no art asked for"
            // left them out of every figure the page shows.
            constexpr std::int64_t SeededNoCoverRow = 1;
            if (!pointsAtArt || albumArtId == 0 || albumArtId == SeededNoCoverRow
                || referenceType == ReferenceType::Text) {
                continue;
            }
            entry.storage = ArtworkStorage::RowWithoutHash;
            audit.tracksWithArt++;
            // There is nothing to look the image up by, but there is
            // still a track, and a track has a file: the art can be
            // rebuilt from the same places as any other fault, and the
            // repair writes the row it never had.
            findASourceFor(entry);
            audit.unreadable.push_back(std::move(entry));
            continue;
        }
        const std::string reference(static_cast<const char *>(blob), static_cast<size_t>(size));
        entry.storage = classifyArtworkReference(reference, referenceType);
        audit.tracksWithArt++;

        if (entry.storage == ArtworkStorage::InDatabase && !hasImageColumn) {
            // A text hash on a schema whose rows cannot hold an image
            // names nothing a player can find: a row without a usable
            // hash, rebuilt like one.
            entry.storage = ArtworkStorage::RowWithoutHash;
            findASourceFor(entry);
            audit.unreadable.push_back(std::move(entry));
            continue;
        }
        if (entry.storage == ArtworkStorage::InDatabase) {
            // A text hash names the image in its own row, and that row
            // holds none.
            entry.storage = ArtworkStorage::InDatabaseUnreadable;
            entry.reference = reference;
            findASourceFor(entry);
            audit.unreadable.push_back(std::move(entry));
            continue;
        }

        if (entry.storage == ArtworkStorage::ImportedPath) {
            entry.reference = reference;
            // The picture this stick has under the link's number. rekordbox
            // numbers its pictures per export, so it is this song's only
            // when the link is of the export on this stick (#641).
            std::string numbered = imageOnStickFor(reference, stickRoot);
            std::error_code ec;
            if (!numbered.empty() && !fs::is_regular_file(pathFromUtf8(numbered), ec)) {
                numbered.clear();
            }
            // And a file that is there but is not an image a repair can
            // name (the written file's extension says JPEG or PNG, which
            // is all a player has to go on) is not repairable either. Told
            // here rather than at save time, so the count the page shows
            // and the button it offers are what a repair will actually do,
            // and so one odd file cannot stop a save of a thousand others.
            const std::vector<std::string> covers = rekordboxPicturesOf(sources, entry.trackFile);
            // The proof that it is: a row of rekordbox's for this same file
            // names the picture with that number too.
            const bool sameNumber = namesOneOf(reference, covers);
            // Opened only where the answer matters: not for a link to
            // another stick whose song has another picture in rekordbox.
            const bool ownLink = importedPathIsThisStickOnAPlayer(reference, stickLabel);
            if (!numbered.empty() && (ownLink || sameNumber || covers.empty())
                && !isImageARepairCanName(pathFromUtf8(numbered))) {
                numbered.clear();
            }
            // A path a Denon player wrote for this stick, with its image
            // here: every Engine OS player shows it. Not a fault, and
            // counted as readable; kept apart so a library can still be
            // made self-contained for Engine DJ on a computer.
            //
            // Unless it is of an older export of this stick: then the player
            // shows whatever has that number now. Rekordbox having another
            // picture for the song does not prove that, though: after a
            // restore the list here can be the older of the two, and what it
            // names another song's picture (#641). So a link that disagrees
            // with it stays, as does one with nothing to compare it with,
            // and the page says that Seabass cannot tell.
            if (ownLink && !numbered.empty()) {
                const std::optional<bool> right = sameNumber ? std::optional<bool>(true) : isOneOf(numbered, covers);
                entry.storage = ArtworkStorage::ImportedPathOnPlayer;
                if (right == std::optional<bool>(true)) {
                    entry.imageOnStick = std::move(numbered);
                } else {
                    // Never by the number: copied into the library, a wrong
                    // cover would be under a hash, and no later check could
                    // tell. The one inside the song is the song's, but a
                    // link that disagrees with rekordbox's list may well be
                    // right, and is not replaced by that one either.
                    audit.playerOnlyNotCompared++;
                    entry.otherSource = right != std::optional<bool>(false) && hasOtherSource && hasOtherSource(entry);
                }
                audit.readableByAPlayer++;
                audit.playerOnly.push_back(std::move(entry));
                continue;
            }
            // No player can follow the link. The cover rekordbox has for the
            // song here, then the one inside it; never the number alone.
            if (sameNumber && !numbered.empty()) {
                entry.imageOnStick = std::move(numbered);
            } else {
                entry.imageOnStick = bestOf(covers);
            }
            if (entry.imageOnStick.empty() && hasOtherSource) {
                entry.otherSource = hasOtherSource(entry);
            }
            if (entry.imageOnStick.empty() && !entry.otherSource && !numbered.empty()) {
                entry.storage = ArtworkStorage::ImportedPathCoverUnknown;
            }
            audit.unreadable.push_back(std::move(entry));
            continue;
        }

        const std::span<const std::uint8_t> hash(static_cast<const std::uint8_t *>(blob), static_cast<size_t>(size));
        bool anyFile = false;
        bool couldNotRead = false;
        const bool readable = !cachedArtworkFile(pathToUtf8(artwork), hash, &anyFile, true, &couldNotRead).empty();
        const std::string name = artworkFileName(hash);
        if (readable) {
            audit.readableByAPlayer++;
        } else if (couldNotRead) {
            // Not a fault: a repair would write over a cover that may be whole.
            entry.storage = ArtworkStorage::CachedFileUnchecked;
            entry.reference = name;
            audit.unchecked.push_back(std::move(entry));
        } else {
            entry.storage = anyFile ? ArtworkStorage::CachedFileUnreadable : ArtworkStorage::CachedFileMissing;
            entry.reference = name;
            findASourceFor(entry);
            audit.unreadable.push_back(std::move(entry));
        }
    }
    progress.tick(rowsChecked);
    sqlite3_finalize(stmt);
    sqlite3_exec(handle, "COMMIT;", nullptr, nullptr, nullptr);
    sqlite3_close(handle);

    for (ArtworkEntry &entry : audit.unreadable) {
        entry.libraryCoversInDatabase = audit.coversInDatabase;
    }
    std::stable_partition(audit.unreadable.begin(), audit.unreadable.end(),
                          [](const ArtworkEntry &entry) { return !entry.imageOnStick.empty(); });
    return audit;
}

ArtworkBytes artworkBytesOnStick(const std::vector<domain::Track> &tracks, const std::string &engineLibraryPath)
{
    // The copies the reader writes out of the database are on this
    // computer, not the stick: the images they copy are counted below. So
    // are the Engine library's own Artwork/ files, from its rows, so the
    // figure does not depend on the artwork stage having named them.
    const std::string localCopies = pathToUtf8(paths::localEngineArtworkDir());
    const std::string engineArtwork =
        engineLibraryPath.empty() ? std::string() : pathToUtf8(artworkDirectory(engineLibraryPath));
    std::uint64_t bytes = 0;
    std::set<std::string> counted;
    for (const auto &track : tracks) {
        if (track.artworkPath.empty() || track.artworkPath.rfind(localCopies, 0) == 0
            || (!engineArtwork.empty() && track.artworkPath.rfind(engineArtwork, 0) == 0)
            || !counted.insert(track.artworkPath).second) {
            continue;
        }
        bytes += application::fileSizeOnDisk(track.artworkPath).value_or(0);
    }
    if (engineLibraryPath.empty()) {
        return {bytes, false};
    }
    const fs::path db = databaseFile(engineLibraryPath);
    std::error_code ec;
    if (!fs::exists(db, ec) && !ec) {
        return {bytes, false};  // no Engine database here to count
    }
    sqlite3 *handle = nullptr;
    const auto giveUp = [&handle, &bytes]() {
        sqlite3_close(handle);
        return ArtworkBytes{bytes, true};
    };
    // From a copy when a read would write beside m.db (#110).
    std::optional<StickDatabaseRead> read;
    try {
        read.emplace(StickDatabaseRead::file(db));
    } catch (const std::exception &) {
        return giveUp();
    }
    if (sqlite3_open_v2(read->pathUtf8().c_str(), &handle, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        return giveUp();
    }
    sqlite3_busy_timeout(handle, 5000);
    bool hasImageColumn = false;
    try {
        hasImageColumn = hasColumn(handle, "AlbumArt", "albumArt");
    } catch (const std::exception &) {
        return giveUp();
    }
    sqlite3_stmt *stmt = nullptr;
    if (hasImageColumn) {
        const std::string sumSql = "SELECT coalesce(sum(" + byteLengthSql("albumArt") + "), 0) FROM AlbumArt;";
        if (sqlite3_prepare_v2(handle, sumSql.c_str(), -1, &stmt, nullptr) != SQLITE_OK
            || sqlite3_step(stmt) != SQLITE_ROW) {
            sqlite3_finalize(stmt);
            return giveUp();
        }
        bytes += static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 0));
        sqlite3_finalize(stmt);
    }
    // Each distinct file hash once, by a stat of the file it names.
    if (sqlite3_prepare_v2(handle,
                           "SELECT DISTINCT hash FROM AlbumArt WHERE typeof(hash) = 'blob' AND length(hash) > 0 "
                           "AND substr(hash, 1, 8) != 'image://';",
                           -1, &stmt, nullptr)
        != SQLITE_OK) {
        return giveUp();
    }
    std::vector<std::string> hashes;
    int step;
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
        hashes.emplace_back(static_cast<const char *>(sqlite3_column_blob(stmt, 0)),
                            static_cast<size_t>(sqlite3_column_bytes(stmt, 0)));
    }
    sqlite3_finalize(stmt);
    if (step != SQLITE_DONE) {
        return giveUp();
    }
    sqlite3_close(handle);
    for (const std::string &hash : hashes) {
        const std::string file = cachedArtworkFile(
            engineArtwork, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(hash.data()), hash.size()),
            nullptr, false);
        if (!file.empty() && counted.insert(file).second) {
            bytes += application::fileSizeOnDisk(file).value_or(0);
        }
    }
    return {bytes, false};
}

namespace
{

// The row libdjinterop writes for a track without art and Engine creates
// with every library: AlbumArt (1, '', NULL), named by
// djinterop::engine::v2/v3 ALBUM_ART_ID_NONE. A track added later is
// pointed at it, so it must be there whether or not anything uses it now.
constexpr std::int64_t AlbumArtIdNone = 1;

// Every (table, column) of the database that holds an AlbumArt id: the
// columns a foreign key declares onto AlbumArt, and any column called
// albumArtId or idAlbumArt, declared or not (Engine 1.x's music.Track
// names it so). Engine 2.x and 3.x have one, Track.albumArtId; reading the
// schema rather than naming it means a table a later Engine adds is asked
// too. No value when the schema cannot be read.
std::optional<std::vector<std::pair<std::string, std::string>>> albumArtReferences(sqlite3 *handle)
{
    sqlite3_stmt *stmt = nullptr;
    const char *sql = "SELECT m.name, f.\"from\" FROM sqlite_master m JOIN pragma_foreign_key_list(m.name) f "
                      "WHERE m.type = 'table' AND lower(f.\"table\") = 'albumart' "
                      "UNION "
                      "SELECT m.name, p.name FROM sqlite_master m JOIN pragma_table_info(m.name) p "
                      "WHERE m.type = 'table' AND lower(p.name) IN ('albumartid', 'idalbumart');";
    if (sqlite3_prepare_v2(handle, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    std::vector<std::pair<std::string, std::string>> out;
    int step = SQLITE_ROW;
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
        const auto *table = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
        const auto *column = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1));
        if (table == nullptr || column == nullptr) {
            sqlite3_finalize(stmt);
            return std::nullopt;
        }
        out.emplace_back(table, column);
    }
    sqlite3_finalize(stmt);
    if (step != SQLITE_DONE) {
        return std::nullopt;
    }
    return out;
}

// Whether table `table` of `handle` has column `column`; no value when the
// schema cannot be read. False for a table that is not there.
std::optional<bool> columnExists(sqlite3 *handle, const char *table, const char *column)
{
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(handle, "SELECT count(*) FROM pragma_table_info(?) WHERE lower(name) = lower(?);", -1,
                           &stmt, nullptr)
        != SQLITE_OK) {
        return std::nullopt;
    }
    sqlite3_bind_text(stmt, 1, table, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, column, -1, SQLITE_STATIC);
    std::optional<bool> out;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        out = sqlite3_column_int64(stmt, 0) > 0;
    }
    sqlite3_finalize(stmt);
    return out;
}

// Whether `handle` names the Artwork/ file of `hash` (`name` is its
// artworkFileName(), without extension) anywhere but AlbumArt row
// `exceptRow` (0 for none): an AlbumArt.hash equal to it, or a
// Track.albumArt text holding the name. No value when it could not be read.
std::optional<bool> namesArtworkFile(sqlite3 *handle, const std::vector<std::uint8_t> &hash, const std::string &name,
                                     std::int64_t exceptRow)
{
    const auto asks = [&](const char *sql, const auto &bind) -> std::optional<bool> {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(handle, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            return std::nullopt;
        }
        bind(stmt);
        const int step = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        if (step == SQLITE_ROW) {
            return true;
        }
        if (step == SQLITE_DONE) {
            return false;
        }
        return std::nullopt;
    };
    const std::optional<bool> rows = columnExists(handle, "AlbumArt", "hash");
    const std::optional<bool> tracks = columnExists(handle, "Track", "albumArt");
    if (!rows || !tracks) {
        return std::nullopt;
    }
    if (*rows) {
        const auto named = asks("SELECT 1 FROM AlbumArt WHERE hash = ? AND id != ? LIMIT 1;", [&](sqlite3_stmt *stmt) {
            sqlite3_bind_blob(stmt, 1, hash.data(), static_cast<int>(hash.size()), SQLITE_TRANSIENT);
            sqlite3_bind_int64(stmt, 2, exceptRow);
        });
        if (!named || *named) {
            return named;
        }
    }
    if (*tracks) {
        const auto named = asks("SELECT 1 FROM Track WHERE typeof(albumArt) = 'text' AND instr(albumArt, ?) > 0 "
                                "LIMIT 1;",
                                [&](sqlite3_stmt *stmt) { sqlite3_bind_text(stmt, 1, name.c_str(), -1, SQLITE_TRANSIENT); });
        if (!named || *named) {
            return named;
        }
    }
    return false;
}

// Whether any other database beside the library's m.db (hm.db, or any
// other *.db in Database2) names the Artwork/ file of `hash`. The live
// m.db and `writing` are skipped: the repair's own handle answers for
// them. A database that cannot be opened or read counts as naming it, so
// the file stays.
bool namedByAnotherDatabase(const fs::path &liveDatabase, const fs::path &writing,
                            const std::vector<std::uint8_t> &hash, const std::string &name)
{
    std::error_code ec;
    fs::directory_iterator it(liveDatabase.parent_path(), ec);
    if (ec) {
        return true;
    }
    for (; it != fs::directory_iterator(); it.increment(ec)) {
        const fs::path file = it->path();
        if (file.extension() != ".db") {
            continue;
        }
        const Looked looked = lookAt(file);
        if (looked.cannotTell()) {
            return true;
        }
        if (!looked.isFile()) {
            continue;
        }
        if (fs::equivalent(file, liveDatabase, ec) || (!writing.empty() && fs::equivalent(file, writing, ec))) {
            continue;
        }
        sqlite3 *other = nullptr;
        if (sqlite3_open_v2(pathToUtf8(file).c_str(), &other, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
            sqlite3_close(other);
            return true;
        }
        sqlite3_busy_timeout(other, 5000);
        const std::optional<bool> named = namesArtworkFile(other, hash, name, 0);
        sqlite3_close(other);
        if (!named || *named) {
            return true;
        }
    }
    // An increment that fails ends the loop: the rest was not asked.
    return static_cast<bool>(ec);
}

std::string quotedIdentifier(const std::string &name)
{
    std::string out = "\"";
    for (const char c : name) {
        out += c;
        if (c == '"') {
            out += '"';
        }
    }
    return out + "\"";
}

// The last call on `handle` was refused because another connection holds
// the database.
bool heldByAnother(sqlite3 *handle)
{
    const int code = sqlite3_errcode(handle) & 0xff;
    return code == SQLITE_BUSY || code == SQLITE_LOCKED;
}

}  // namespace

ArtworkRepair repairArtwork(const std::string &engineLibraryPath, const std::vector<ArtworkEntry> &entries,
                            const std::function<void(const std::string &)> &beforeWrite,
                            const std::string &databaseFileOverride,
                            const ArtworkSourceReader &readOtherSource)
{
    return repairArtwork(engineLibraryPath, entries, beforeWrite, databaseFileOverride, readOtherSource, {});
}

ArtworkRepair repairArtwork(const std::string &engineLibraryPath, const std::vector<ArtworkEntry> &entries,
                            const std::function<void(const std::string &)> &beforeWrite,
                            const std::string &databaseFileOverride,
                            const ArtworkSourceReader &readOtherSource, const LeftArtworkRows &leftRows,
                            infrastructure::DeferredDurableWrites *deferredImages, const AroundArtworkRepair *around)
{
    ArtworkRepair result;
    const fs::path db = databaseFileOverride.empty() ? databaseFile(engineLibraryPath) : pathFromUtf8(databaseFileOverride);
    const fs::path artwork = artworkDirectory(engineLibraryPath);

    sqlite3 *handle = nullptr;
    if (sqlite3_open_v2(pathToUtf8(db).c_str(), &handle, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
        result.error = "could not open " + pathToUtf8(db);
        if (handle) {
            sqlite3_close(handle);
        }
        return result;
    }
    // BEGIN is deferred, so the lock is taken at the first INSERT. Without
    // this, another connection holding the database for a moment (the
    // reader the same scan just used, a libdjinterop writer in the same
    // save) comes back as "database is locked" at once and fails the whole
    // save, rather than waiting the moment out.
    sqlite3_busy_timeout(handle, 5000);
    if (around != nullptr) {
        // Until this call has written: closing would otherwise take another
        // program's -wal into the database and away.
        sqlite3_db_config(handle, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr);
    }
    // Checked, like the COMMIT below: without a transaction every INSERT
    // and UPDATE autocommits, ROLLBACK does nothing, and a repair that
    // fails halfway leaves rows behind while reporting that it wrote
    // none -- the opposite of what this function promises.
    if (sqlite3_exec(handle, around != nullptr ? "BEGIN IMMEDIATE;" : "BEGIN;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        result.error = std::string("could not begin the art repair: ") + sqlite3_errmsg(handle);
        result.databaseInUse = heldByAnother(handle);
        sqlite3_close(handle);
        return result;
    }

    auto fail = [&](const std::string &message) {
        sqlite3_exec(handle, "ROLLBACK;", nullptr, nullptr, nullptr);
        sqlite3_close(handle);
        result.error = message;
        result.repaired = 0;
        return result;
    };

    if (around != nullptr) {
        if (const std::string why = around->begun(handle); !why.empty()) {
            return fail(why);
        }
    }
    std::error_code ec;
    if (!entries.empty()) {
        fs::create_directories(artwork, ec);
    }

    // A check of the database that cannot be read: the entry is given up,
    // counted with its reason, and nothing is written for it.
    const auto giveUp = [&](const ArtworkEntry &entry, const std::string &what) {
        result.failedReads++;
        result.failureReasons.push_back("track " + std::to_string(entry.trackId) + ": " + what + ": "
                                        + sqlite3_errmsg(handle));
    };
    // An image that opened but did not read whole (#296): nothing is
    // written for the track, and what happened is kept for the caller,
    // which says what to do next in its own terms. Part of an image
    // written as the cover would be a broken one a player shows.
    const auto notReadWhole = [&](const ArtworkEntry &entry, const std::string &why) {
        result.imagesNotReadWhole.push_back({entry.trackId, entry.imageOnStick, why});
    };

    bool hasImageColumn = false;
    try {
        hasImageColumn = hasColumn(handle, "AlbumArt", "albumArt");
    } catch (const std::exception &e) {
        return fail(e.what());
    }
    const std::string imageLength = hasImageColumn ? byteLengthSql("a.albumArt") : "0";
    // The library's kind of storage, for a track whose own row says none:
    // the audit's, carried on each entry, so one repair of a save cannot
    // change what the next writes. Read here only for an entry without it.
    std::optional<bool> libraryNow;

    // #120: the row a track was just pointed away from, deleted when
    // nothing references it any more. Every check that cannot be read
    // keeps the row: a leftover row costs a few bytes, a row deleted from
    // under a reference is a broken library. Read once, when first needed.
    std::optional<std::optional<std::vector<std::pair<std::string, std::string>>>> references;
    // Files only a deleted row named, removed once the transaction has
    // committed: before that the rows naming them may still come back.
    std::vector<std::string> filesToRemove;
    // Returns a message when the repair has to fail: only a backup that
    // could not be taken, or a delete that half happened.
    const auto removeIfLeftUnused = [&](std::int64_t row) -> std::optional<std::string> {
        if (row == AlbumArtIdNone || row <= 0) {
            return std::nullopt;
        }
        if (!references) {
            references = albumArtReferences(handle);
        }
        // Not knowing what names a row is not knowing it is unused. And a
        // schema where nothing seems to hold an AlbumArt id is not one
        // this understands: the track just written holds one.
        if (!*references || (*references)->empty()) {
            return std::nullopt;
        }
        for (const auto &[table, column] : **references) {
            sqlite3_stmt *uses = nullptr;
            const std::string sql =
                "SELECT 1 FROM " + quotedIdentifier(table) + " WHERE " + quotedIdentifier(column) + " = ? LIMIT 1;";
            if (sqlite3_prepare_v2(handle, sql.c_str(), -1, &uses, nullptr) != SQLITE_OK) {
                return std::nullopt;
            }
            sqlite3_bind_int64(uses, 1, row);
            const int step = sqlite3_step(uses);
            sqlite3_finalize(uses);
            if (step != SQLITE_DONE) {
                return std::nullopt;  // something uses it, or the answer could not be read
            }
        }
        // The row itself: one with image bytes of its own is data, not a
        // dead link, and stays used or not.
        sqlite3_stmt *current = nullptr;
        const std::string rowSql = "SELECT typeof(hash), hash, "
            + (hasImageColumn ? "coalesce(" + byteLengthSql("albumArt") + ", 0)" : std::string("0"))
            + " FROM AlbumArt WHERE id = ?;";
        if (sqlite3_prepare_v2(handle, rowSql.c_str(), -1, &current, nullptr) != SQLITE_OK) {
            return std::nullopt;
        }
        sqlite3_bind_int64(current, 1, row);
        if (sqlite3_step(current) != SQLITE_ROW || sqlite3_column_int64(current, 2) != 0) {
            sqlite3_finalize(current);
            return std::nullopt;
        }
        const bool blobHash = sqlite3_column_type(current, 1) == SQLITE_BLOB;
        const auto *hashBytes = static_cast<const std::uint8_t *>(sqlite3_column_blob(current, 1));
        const std::vector<std::uint8_t> hash(hashBytes, hashBytes + sqlite3_column_bytes(current, 1));
        sqlite3_finalize(current);

        // A blob hash names a file under Artwork/ (cachedArtworkFile). It
        // goes with the row only if nothing else names it, and never the
        // file a track of this repair now points at. A link ("image://...")
        // names a file outside the library, never touched.
        //
        // The invariant this rests on: a track only reaches the repair
        // when the audit found its art missing or unreadable, so the file
        // a left row names is one a player could not show anyway. Removing
        // it loses no picture; a file still named elsewhere stays all the
        // same, because "unreadable" was said of this row, not of theirs.
        std::vector<std::string> files;
        const std::string_view hashText(reinterpret_cast<const char *>(hash.data()), hash.size());
        if (blobHash && !hash.empty() && !hashText.starts_with(ImportedPrefix)) {
            const std::string name = artworkFileName(hash);
            // This database (the one being written, which may be a scratch
            // copy of m.db): another AlbumArt row with the hash, or a
            // Track.albumArt text naming the file.
            const std::optional<bool> namedHere = namesArtworkFile(handle, hash, name, row);
            if (!namedHere) {
                return std::nullopt;
            }
            if (!*namedHere && !namedByAnotherDatabase(databaseFile(engineLibraryPath), db, hash, name)) {
                std::error_code ec;
                for (const char *extension : {".jpg", ".jpeg", ".png"}) {
                    const std::string file = pathToUtf8(artwork / pathFromUtf8(name + extension));
                    if (fs::is_regular_file(pathFromUtf8(file), ec)
                        && std::find(result.artworkFiles.begin(), result.artworkFiles.end(), file)
                            == result.artworkFiles.end()) {
                        files.push_back(file);
                    }
                }
            }
        }

        // Backed up before the row goes, while the transaction can still
        // take the delete back. A backup that cannot be taken fails the
        // repair, as one before a write does.
        for (const std::string &file : files) {
            if (leftRows.beforeRemove) {
                try {
                    leftRows.beforeRemove(file);
                } catch (const std::exception &e) {
                    return "could not back up " + file + " before removing it: " + e.what();
                }
            }
        }
        // In a savepoint, so a delete that fails takes back nothing but
        // itself: the track's own repair stands.
        if (sqlite3_exec(handle, "SAVEPOINT left_row;", nullptr, nullptr, nullptr) != SQLITE_OK) {
            return std::nullopt;
        }
        sqlite3_stmt *remove = nullptr;
        bool removed = false;
        if (sqlite3_prepare_v2(handle, "DELETE FROM AlbumArt WHERE id = ?;", -1, &remove, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(remove, 1, row);
            removed = sqlite3_step(remove) == SQLITE_DONE && sqlite3_changes(handle) == 1;
        }
        sqlite3_finalize(remove);
        if (!removed) {
            sqlite3_exec(handle, "ROLLBACK TO left_row;", nullptr, nullptr, nullptr);
        }
        if (sqlite3_exec(handle, "RELEASE left_row;", nullptr, nullptr, nullptr) != SQLITE_OK) {
            return std::string("could not finish removing an unused art row: ") + sqlite3_errmsg(handle);
        }
        if (removed) {
            result.rowsRemoved++;
            filesToRemove.insert(filesToRemove.end(), files.begin(), files.end());
        }
        return std::nullopt;
    };

    // beforeWrite is SaveContext::protectForThisChange, which throws when
    // it cannot copy a file aside (no temporary space, say). Uncaught it
    // would unwind past an open write transaction and an open handle,
    // leaving a hot journal beside the database that the save's own
    // rollback then restores underneath a connection still holding it.
    try {
        for (const ArtworkEntry &entry : entries) {
            // The image for a track whose row it shares with others: given
            // a row of its own below, rather than written into theirs.
            std::string ownRowBytes;
            // The kind of row the track points at now, which its new row
            // keeps: 1 a text hash (the database), 2 a blob hash (a file),
            // 0 none usable, where the library's kind decides.
            int rowKind = 0;
            if (entry.storage == ArtworkStorage::InDatabaseUnreadable && !hasImageColumn) {
                result.noLongerInDatabase++;  // rows here cannot hold an image
                continue;
            }
            if (entry.storage == ArtworkStorage::InDatabaseUnreadable) {
                // Repaired in place, and only into a value that is positively
                // empty: NULL or no bytes, measured in SQL. Asked of the row
                // as it is now, and a check that cannot be read gives the
                // entry up rather than answer for it.
                sqlite3_stmt *current = nullptr;
                const std::string sql = "SELECT a.id, " + imageLength
                    + ", typeof(a.hash) = 'text' AND a.hash != '' AND substr(a.hash, 1, 8) != 'image://' "
                      "FROM Track t JOIN AlbumArt a ON a.id = t.albumArtId WHERE t.id = ?;";
                if (sqlite3_prepare_v2(handle, sql.c_str(), -1, &current, nullptr) != SQLITE_OK) {
                    giveUp(entry, "could not read its art row");
                    continue;
                }
                sqlite3_bind_int64(current, 1, entry.trackId);
                const int step = sqlite3_step(current);
                if (step == SQLITE_DONE) {
                    sqlite3_finalize(current);
                    result.tracksNoLongerThere++;
                    continue;
                }
                if (step != SQLITE_ROW) {
                    sqlite3_finalize(current);
                    giveUp(entry, "could not read its art row");
                    continue;
                }
                const std::int64_t row = sqlite3_column_int64(current, 0);
                const bool empty = sqlite3_column_type(current, 1) == SQLITE_NULL || sqlite3_column_int64(current, 1) == 0;
                const bool storedInDatabase = sqlite3_column_int(current, 2) != 0;
                sqlite3_finalize(current);
                if (!empty) {
                    result.keptInDatabase++;  // it holds something: never written over
                    continue;
                }
                if (!storedInDatabase) {
                    result.noLongerInDatabase++;
                    continue;
                }
                std::string bytes;
                if (!entry.imageOnStick.empty()) {
                    std::string why;
                    bytes = readImageFile(pathFromUtf8(entry.imageOnStick), &why);
                    if (bytes.empty() && !why.empty()) {
                        notReadWhole(entry, why);
                        continue;
                    }
                } else if (entry.otherSource && readOtherSource) {
                    bytes = readOtherSource(entry);
                }
                if (bytes.empty()) {
                    continue;
                }
                if (extensionForImage(bytes).empty()) {
                    result.notAnImage++;
                    continue;
                }
                // In place only for a track alone on its row: written into
                // a row other tracks share, one track's cover would become
                // theirs, and nothing here knows theirs is the same.
                sqlite3_stmt *sharing = nullptr;
                if (sqlite3_prepare_v2(handle, "SELECT count(*) FROM Track WHERE albumArtId = ?;", -1, &sharing,
                                       nullptr)
                    != SQLITE_OK) {
                    giveUp(entry, "could not count the tracks on its art row");
                    continue;
                }
                sqlite3_bind_int64(sharing, 1, row);
                if (sqlite3_step(sharing) != SQLITE_ROW) {
                    sqlite3_finalize(sharing);
                    giveUp(entry, "could not count the tracks on its art row");
                    continue;
                }
                const bool shared = sqlite3_column_int64(sharing, 0) > 1;
                sqlite3_finalize(sharing);
                if (shared) {
                    ownRowBytes = std::move(bytes);
                    rowKind = 1;
                } else {
                    sqlite3_stmt *write = nullptr;
                    if (sqlite3_prepare_v2(handle, "UPDATE AlbumArt SET albumArt = ? WHERE id = ?;", -1, &write,
                                           nullptr)
                        != SQLITE_OK) {
                        return fail(std::string("could not write the image into its row: ") + sqlite3_errmsg(handle));
                    }
                    sqlite3_bind_blob(write, 1, bytes.data(), static_cast<int>(bytes.size()), SQLITE_TRANSIENT);
                    sqlite3_bind_int64(write, 2, row);
                    if (sqlite3_step(write) != SQLITE_DONE) {
                        sqlite3_finalize(write);
                        return fail(std::string("could not write the image into its row: ") + sqlite3_errmsg(handle));
                    }
                    sqlite3_finalize(write);
                    result.repaired++;
                    continue;
                }
            }
            // Asked of the database as it is now, not of the audit: a
            // track whose row holds any bytes in albumArt, or names an
            // image by a text hash, keeps its art in the database and is
            // never pointed away from it. A check that cannot be read gives
            // the entry up.
            bool keepsImageInDatabase =
                entry.storage == ArtworkStorage::InDatabase || entry.storage == ArtworkStorage::InDatabaseLeftAlone;
            if (!keepsImageInDatabase && ownRowBytes.empty()) {
                sqlite3_stmt *current = nullptr;
                // Without the image column a text hash keeps nothing here.
                const std::string textHash = hasImageColumn
                    ? "typeof(a.hash) = 'text' AND a.hash != '' AND substr(a.hash, 1, 8) != 'image://'"
                    : "0";
                const std::string sql = "SELECT coalesce(" + imageLength + ", 0) > 0 OR " + textHash
                    + ", typeof(a.hash) = 'blob' AND length(a.hash) > 0 AND substr(a.hash, 1, 8) != 'image://'"
                      " FROM Track t JOIN AlbumArt a ON a.id = t.albumArtId WHERE t.id = ?;";
                if (sqlite3_prepare_v2(handle, sql.c_str(), -1, &current, nullptr) != SQLITE_OK) {
                    giveUp(entry, "could not read its art row");
                    continue;
                }
                sqlite3_bind_int64(current, 1, entry.trackId);
                const int step = sqlite3_step(current);
                if (step == SQLITE_ROW) {
                    keepsImageInDatabase = sqlite3_column_int(current, 0) != 0;
                    rowKind = sqlite3_column_int(current, 1) != 0 ? 2 : 0;
                }
                sqlite3_finalize(current);
                if (step != SQLITE_ROW && step != SQLITE_DONE) {
                    giveUp(entry, "could not read its art row");
                    continue;
                }
            }
            if (keepsImageInDatabase) {
                result.keptInDatabase++;
                continue;
            }
            std::string bytes = std::move(ownRowBytes);
            if (bytes.empty() && !entry.imageOnStick.empty()) {
                std::string why;
                bytes = readImageFile(pathFromUtf8(entry.imageOnStick), &why);
                if (bytes.empty() && !why.empty()) {
                    notReadWhole(entry, why);
                    continue;
                }
            } else if (bytes.empty() && entry.otherSource && readOtherSource) {
                bytes = readOtherSource(entry);
            }
            if (bytes.empty()) {
                continue;  // no source, or an unreadable one: a cover is not worth failing the save
            }
            const std::string extension = extensionForImage(bytes);
            if (extension.empty()) {
                result.notAnImage++;
                continue;  // neither JPEG nor PNG: nothing a player is promised to read
            }
            std::int64_t albumArtId = 0;
            if (rowKind == 0 && !entry.libraryCoversInDatabase && !libraryNow) {
                libraryNow = keepsCoversInDatabase(handle, hasImageColumn);
                if (!libraryNow) {
                    return fail(std::string("could not tell how the library keeps its covers: ")
                                + sqlite3_errmsg(handle));
                }
            }
            const bool libraryInDatabase = entry.libraryCoversInDatabase.value_or(libraryNow.value_or(false));
            if (rowKind == 1 || (rowKind == 0 && libraryInDatabase)) {
                // The library's own kind of row: a text hash and the image
                // in it, found again by that hash when a second track has
                // the same cover.
                const std::string textHash = databaseImageHash(bytes);
                sqlite3_stmt *find = nullptr;
                if (sqlite3_prepare_v2(handle,
                                       "SELECT id FROM AlbumArt WHERE typeof(hash) = 'text' AND hash = ? AND "
                                       "albumArt = ?;",
                                       -1, &find, nullptr)
                    != SQLITE_OK) {
                    return fail(std::string("could not look up the art row: ") + sqlite3_errmsg(handle));
                }
                sqlite3_bind_text(find, 1, textHash.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_blob(find, 2, bytes.data(), static_cast<int>(bytes.size()), SQLITE_TRANSIENT);
                if (sqlite3_step(find) == SQLITE_ROW) {
                    albumArtId = sqlite3_column_int64(find, 0);
                }
                sqlite3_finalize(find);
                if (albumArtId == 0) {
                    sqlite3_stmt *insert = nullptr;
                    if (sqlite3_prepare_v2(handle, "INSERT INTO AlbumArt (hash, albumArt) VALUES (?, ?);", -1, &insert,
                                           nullptr)
                        != SQLITE_OK) {
                        return fail(std::string("could not add the art row: ") + sqlite3_errmsg(handle));
                    }
                    sqlite3_bind_text(insert, 1, textHash.c_str(), -1, SQLITE_TRANSIENT);
                    sqlite3_bind_blob(insert, 2, bytes.data(), static_cast<int>(bytes.size()), SQLITE_TRANSIENT);
                    if (sqlite3_step(insert) != SQLITE_DONE) {
                        sqlite3_finalize(insert);
                        return fail(std::string("could not add the art row: ") + sqlite3_errmsg(handle));
                    }
                    sqlite3_finalize(insert);
                    albumArtId = sqlite3_last_insert_rowid(handle);
                }
            } else {
                const auto full = hashing::Sha256::of(std::as_bytes(std::span(bytes)));
                // 20 bytes, the width Engine's own rows use.
                const std::span<const std::uint8_t> hash(full.data(), 20);
                // artworkFileForImage() names it the same way, before the
                // save, for Undo.
                const fs::path destination = artworkFileForBytes(artwork, bytes, extension);
                // Not "is it there" but "is it an image": an empty file at
                // the right name is exactly what this repair exists to fix,
                // and skipping it because something is there would write the
                // row, report success, and leave the player showing nothing.
                // An image already in the batch is not at its name yet, and
                // is the same bytes (the name is their hash).
                const bool inBatch = deferredImages && deferredImages->pending(pathToUtf8(destination));
                if (!inBatch && (!fs::is_regular_file(destination, ec) || !isImageARepairCanName(destination))) {
                    if (beforeWrite) {
                        beforeWrite(pathToUtf8(destination));
                    }
                    // Durably, like every other write onto a stick: a bare
                    // ofstream leaves the bytes in the write-back cache, and a
                    // stick pulled after the save said Done would leave a
                    // truncated file sitting at exactly the name the audit
                    // looks for. The track would then count as readable from
                    // then on, the page would call the library healthy, the
                    // player would show a broken cover, and no rescan could
                    // ever surface it -- worse than not having copied it.
                    // Into the batch, the promise is the same, kept at its
                    // commit (DeferredDurableWrites).
                    const std::string destinationUtf8 = pathToUtf8(destination);
                    const bool written = deferredImages ? deferredImages->write(destinationUtf8, bytes)
                                                        : writeFileDurablyAtomic(destinationUtf8, bytes);
                    if (!written) {
                        return fail("could not write " + destinationUtf8 + lastReplaceNote());
                    }
                    result.filesWritten.push_back(destinationUtf8);
                }
                result.artworkFiles.push_back(pathToUtf8(destination));

                sqlite3_stmt *find = nullptr;
                if (sqlite3_prepare_v2(handle, "SELECT id FROM AlbumArt WHERE hash = ?;", -1, &find, nullptr)
                    != SQLITE_OK) {
                    return fail(std::string("could not look up the art row: ") + sqlite3_errmsg(handle));
                }
                sqlite3_bind_blob(find, 1, hash.data(), static_cast<int>(hash.size()), SQLITE_TRANSIENT);
                if (sqlite3_step(find) == SQLITE_ROW) {
                    albumArtId = sqlite3_column_int64(find, 0);
                }
                sqlite3_finalize(find);

                if (albumArtId == 0) {
                    sqlite3_stmt *insert = nullptr;
                    if (sqlite3_prepare_v2(handle, "INSERT INTO AlbumArt (hash) VALUES (?);", -1, &insert,
                                           nullptr) != SQLITE_OK) {
                        return fail(std::string("could not add the art row: ") + sqlite3_errmsg(handle));
                    }
                    sqlite3_bind_blob(insert, 1, hash.data(), static_cast<int>(hash.size()), SQLITE_TRANSIENT);
                    if (sqlite3_step(insert) != SQLITE_DONE) {
                        sqlite3_finalize(insert);
                        return fail(std::string("could not add the art row: ") + sqlite3_errmsg(handle));
                    }
                    sqlite3_finalize(insert);
                    albumArtId = sqlite3_last_insert_rowid(handle);
                }
            }

            // The row the track leaves, read in the same transaction as
            // the move. Unread, nothing is removed.
            std::optional<std::int64_t> leftRow;
            if (leftRows.remove) {
                sqlite3_stmt *was = nullptr;
                if (sqlite3_prepare_v2(handle, "SELECT albumArtId FROM Track WHERE id = ?;", -1, &was, nullptr)
                    == SQLITE_OK) {
                    sqlite3_bind_int64(was, 1, entry.trackId);
                    if (sqlite3_step(was) == SQLITE_ROW && sqlite3_column_type(was, 0) == SQLITE_INTEGER) {
                        leftRow = sqlite3_column_int64(was, 0);
                    }
                }
                sqlite3_finalize(was);
            }

            sqlite3_stmt *point = nullptr;
            if (sqlite3_prepare_v2(handle, "UPDATE Track SET albumArtId = ? WHERE id = ?;", -1, &point, nullptr)
                != SQLITE_OK) {
                return fail(std::string("could not point the track at its art: ") + sqlite3_errmsg(handle));
            }
            sqlite3_bind_int64(point, 1, albumArtId);
            sqlite3_bind_int64(point, 2, entry.trackId);
            if (sqlite3_step(point) != SQLITE_DONE) {
                sqlite3_finalize(point);
                return fail(std::string("could not point the track at its art: ") + sqlite3_errmsg(handle));
            }
            sqlite3_finalize(point);
            if (sqlite3_changes(handle) > 0) {
                result.repaired++;
                if (leftRow && *leftRow != albumArtId) {
                    if (const auto error = removeIfLeftUnused(*leftRow)) {
                        return fail(*error);
                    }
                }
            } else {
                // The image is in the library and the AlbumArt row is
                // written, but the track itself went between the audit and
                // the save. Counted apart, because gating `repaired` on
                // this alone let a repair that had done all its work report
                // that none of the images could be read.
                result.tracksNoLongerThere++;
            }
        }
    } catch (const std::exception &e) {
        return fail(std::string("could not set aside a file before writing it: ") + e.what());
    }

    if (around != nullptr) {
        if (const std::string why = around->beforeCommit(handle); !why.empty()) {
            return fail(why);
        }
    }
    if (sqlite3_exec(handle, "COMMIT;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        // One that only reads lets the transaction begin and stops it here.
        result.databaseInUse = heldByAnother(handle);
        return fail(std::string("could not commit the art repair: ") + sqlite3_errmsg(handle));
    }
    if (around != nullptr) {
        sqlite3_db_config(handle, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 0, nullptr);
        around->committed(handle);
    }
    sqlite3_close(handle);
    // The rows naming these are gone for good now, so the files go too. One
    // that will not go stays where it is, named, and fails nothing: no row
    // names it any more.
    for (const std::string &file : filesToRemove) {
        std::error_code ec;
        // false without an error is a file already gone: what was wanted.
        fs::remove(pathFromUtf8(file), ec);
        if (!ec) {
            result.filesRemoved.push_back(file);
        } else {
            result.filesNotRemoved.push_back(file);
        }
    }
    return result;
}

namespace
{

// The tracks pointing at a player's link, to whichever stick, with the link.
bool tracksOnPlayerLinks(sqlite3 *handle, std::vector<std::pair<std::int64_t, std::string>> &out, std::string *error)
{
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(handle,
                           "SELECT t.id, a.hash FROM Track t JOIN AlbumArt a ON a.id = t.albumArtId "
                           "WHERE a.hash IS NOT NULL;",
                           -1, &stmt, nullptr)
        != SQLITE_OK) {
        *error = std::string("could not read the tracks' covers: ") + sqlite3_errmsg(handle);
        return false;
    }
    int step = SQLITE_ROW;
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
        const int type = sqlite3_column_type(stmt, 1);
        const void *bytes = sqlite3_column_blob(stmt, 1);
        const int size = sqlite3_column_bytes(stmt, 1);
        if ((type != SQLITE_BLOB && type != SQLITE_TEXT) || bytes == nullptr || size <= 0) {
            continue;
        }
        std::string hash(static_cast<const char *>(bytes), static_cast<size_t>(size));
        if (mountedLabelIn(hash)) {
            out.emplace_back(sqlite3_column_int64(stmt, 0), std::move(hash));
        }
    }
    sqlite3_finalize(stmt);
    if (step != SQLITE_DONE) {
        *error = std::string("could not read the tracks' covers: ") + sqlite3_errmsg(handle);
        return false;
    }
    return true;
}

}  // namespace

namespace
{

// Each track's audio file, from the path the library keeps relative to
// itself. None at all in a library without the column.
bool audioFilesOf(sqlite3 *handle, const std::string &engineLibraryPath, std::map<std::int64_t, std::string> &out,
                  std::string *error)
{
    if (!hasColumn(handle, "Track", "path")) {
        return true;
    }
    sqlite3_stmt *stmt = nullptr;
    int step = SQLITE_ERROR;
    if (sqlite3_prepare_v2(handle, "SELECT id, path FROM Track WHERE path IS NOT NULL;", -1, &stmt, nullptr) == SQLITE_OK) {
        while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
            const char *path = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1));
            if (path == nullptr) {
                continue;
            }
            try {
                out.emplace(sqlite3_column_int64(stmt, 0), pathToUtf8(pathFromUtf8(engineLibraryPath) / pathFromUtf8(path)));
            } catch (const std::exception &) {
                // Bytes Windows makes no path of: a song nothing is known of.
            }
        }
    }
    sqlite3_finalize(stmt);
    if (step != SQLITE_DONE) {
        *error = std::string("could not read the tracks: ") + sqlite3_errmsg(handle);
    }
    return step == SQLITE_DONE;
}

// PRAGMA data_version: another number once another connection committed.
std::int64_t dataVersion(sqlite3 *handle)
{
    std::int64_t version = -1;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(handle, "PRAGMA data_version;", -1, &stmt, nullptr) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW) {
        version = sqlite3_column_int64(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return version;
}

// What the set holds now, when no other connection has committed since
// `version`.
std::optional<stick_backup::DbSetContents> contentsSince(sqlite3 *handle, const std::string &db, std::int64_t version)
{
    std::optional<stick_backup::DbSetContents> contents = stick_backup::readDbSetContents(pathFromUtf8(db), handle);
    if (version < 0 || dataVersion(handle) != version) {
        contents.reset();
    }
    return contents;
}

constexpr const char *NotReadBack = "the library could not be read again after it was restored";

}  // namespace

LabelProofArtwork makeArtworkLinksLabelProof(const std::string &engineLibraryPath, const LinksSource &source,
                                             const std::string &newLabel, std::uint64_t freeBytes, std::uint64_t marginBytes,
                                             const std::optional<stick_backup::DbSetContents> &expected)
{
    LabelProofArtwork result;
    const std::string db = pathToUtf8(databaseFile(engineLibraryPath));
    const std::string stickRoot = pathToUtf8(pathFromUtf8(engineLibraryPath).parent_path());

    std::optional<stick_backup::DbSetContents> wanted = expected;
    if (wanted && wanted->journal) {
        // The library's own -journal: whoever opens the database plays it
        // back, which changes the main file and takes the log away. Done
        // here first, so that what it leaves is what is looked for below.
        const std::optional<stick_backup::DbSetContents> now = stick_backup::readDbSetContents(pathFromUtf8(db));
        if (!now) {
            result.notCompared = true;
            result.error = NotReadBack;
            return result;
        }
        if (now != wanted) {
            result.notAsExpected = true;
            return result;
        }
        sqlite3 *handle = openExisting(db, SQLITE_OPEN_READWRITE, &result.error);
        if (handle == nullptr) {
            return result;
        }
        std::vector<std::pair<std::int64_t, std::string>> unused;
        const bool read = tracksOnPlayerLinks(handle, unused, &result.error);
        bool another = false;
        if (read) {
            const std::int64_t version = dataVersion(handle);
            sqlite3_wal_checkpoint_v2(handle, nullptr, SQLITE_CHECKPOINT_TRUNCATE, nullptr, nullptr);
            result.written = contentsSince(handle, db, version);
            another = dataVersion(handle) != version;
        } else {
            result.inUse = heldByAnother(handle);
        }
        sqlite3_close(handle);
        if (!read) {
            return result;
        }
        if (!result.written) {
            result.notAsExpected = another;
            result.notCompared = !another;
            result.error = another ? "" : NotReadBack;
            return result;
        }
        wanted = result.written;
    }

    std::vector<std::pair<std::int64_t, std::string>> linked;
    std::map<std::int64_t, std::string> trackFiles;
    std::vector<LinkRow> exactLinks;
    {
        sqlite3 *handle = openExisting(db, SQLITE_OPEN_READONLY, &result.error);
        if (handle == nullptr) {
            return result;
        }
        const bool read = tracksOnPlayerLinks(handle, linked, &result.error)
            && (!source.rekordboxPictures || audioFilesOf(handle, engineLibraryPath, trackFiles, &result.error))
            && linksThat(handle, linkTo(source.label), exactLinks, &result.error);
        result.inUse = !read && heldByAnother(handle);
        sqlite3_close(handle);
        if (!read) {
            return result;
        }
    }
    // Only a link to the source itself names a picture known to be the one
    // its number has here. One to a third stick names a picture of that
    // stick's export (#641), and renamed to this stick it would look like
    // this stick's own: it stays as it is, and is counted.
    // A link with the recorded name exactly: that is the stick's real one,
    // and one to "MY STICK" is then another stick's.
    const auto namesSource = [&, isRealName = !exactLinks.empty()](const std::string &reference) {
        return isRealName ? importedPathIsThisStickOnAPlayer(reference, source.label)
                          : linkNamesBackedUpStick(reference, source.label);
    };
    // A backup back on its own stick whose name it recorded with "_" for a
    // space: the links there name this stick already, and rightly.
    const auto isRightAlready = [&](const std::string &reference) {
        return importedPathIsThisStickOnAPlayer(reference, newLabel) && !importedPathIsThisStickOnAPlayer(reference, source.label)
            && namesSource(reference);
    };
    const auto isOfSource = [&](const std::string &reference) {
        return namesSource(reference) && !isRightAlready(reference);
    };
    std::erase_if(linked, [&](const std::pair<std::int64_t, std::string> &link) {
        const bool ofSource = isOfSource(link.second);
        if (!ofSource) {
            if (!importedPathIsThisStickOnAPlayer(link.second, newLabel)) {
                result.otherSticks++;
            } else if (!source.again && !isRightAlready(link.second)) {
                result.namesThisStick++;
            }
        }
        return !ofSource;
    });
    result.linkedTracks = static_cast<int>(linked.size());
    if (linked.empty()) {
        return result;
    }

    // Only the link rows, each with its image on this stick: the repair
    // decides per track from the database as it is, and is handed nothing
    // that is not a link to the source.
    std::vector<ArtworkEntry> entries;
    std::set<std::string> images;
    // Links whose number has a picture here that is not the source's.
    std::set<std::string> notTheSources;
    // Tracks whose cover could not be compared with rekordbox's list.
    std::set<std::int64_t> notCompared;
    const RekordboxCovers rekordbox = source.rekordboxPictures ? source.rekordboxPictures() : RekordboxCovers{};
    const auto isSources = [&](const fs::path &picture) {
        std::error_code missing;
        const std::uintmax_t size = fs::file_size(picture, missing);
        return !missing && source.hasPicture
            && source.hasPicture(pathToGenericUtf8(picture.lexically_normal().lexically_relative(pathFromUtf8(stickRoot).lexically_normal())),
                  size);
    };
    for (const auto &[trackId, reference] : linked) {
        ArtworkEntry entry;
        entry.trackId = trackId;
        entry.storage = ArtworkStorage::ImportedPath;
        entry.reference = reference;
        entry.imageOnStick = imageOnStickFor(reference, stickRoot);
        std::error_code ec;
        if (entry.imageOnStick.empty() || !fs::is_regular_file(pathFromUtf8(entry.imageOnStick), ec)) {
            continue;  // renamed below, when this stick has a name to rename it to
        }
        const std::uintmax_t size = fs::file_size(pathFromUtf8(entry.imageOnStick), ec);
        if (ec || !source.hasPicture
            || !source.hasPicture(pathToGenericUtf8(pathFromUtf8(entry.imageOnStick).lexically_relative(pathFromUtf8(stickRoot))),
                                  size)) {
            notTheSources.insert(reference);
            continue;
        }
        if (!isImageARepairCanName(pathFromUtf8(entry.imageOnStick))) {
            continue;  // renamed below, as one whose picture is not here
        }
        // The source's picture, and still maybe not the song's.
        const auto file = trackFiles.find(trackId);
        const std::string song = file == trackFiles.end() ? std::string() : file->second;
        const std::vector<std::string> covers = rekordboxPicturesOf(rekordbox.pictures, song);
        // Whether that is all rekordbox's list has for it.
        const bool allKnown = rekordbox.whole && !rekordbox.unread.contains(artworkSourceKey(song));
        std::uintmax_t toCopy = size;
        if (covers.empty() ? !allKnown : !namesOneOf(reference, covers)) {
            std::string rekordboxs;
            const std::optional<bool> right = isOneOfTheSources(entry.imageOnStick, covers, isSources, rekordboxs);
            if (right == std::optional<bool>(false) && allKnown && !rekordboxs.empty()) {
                entry.imageOnStick = rekordboxs;
                toCopy = fs::file_size(pathFromUtf8(entry.imageOnStick), ec);
            } else if (right != std::optional<bool>(true)) {
                notCompared.insert(trackId);
                continue;  // renamed below: a link can still be checked, a copy cannot
            }
            if (ec) {
                continue;
            }
        }
        if (images.insert(entry.imageOnStick).second) {
            result.bytesNeeded += toCopy;
        }
        entries.push_back(std::move(entry));
    }
    if (freeBytes != 0 && result.bytesNeeded + marginBytes > freeBytes) {
        result.noRoom = true;
        entries.clear();
    }

    // With a slash in it, a name no link can have: as without one.
    const bool nameForLinks = isMountableLabel(newLabel);
    // The copies and the rename in one transaction: nothing of another
    // program's comes between them.
    int renamed = 0;
    int left = 0;
    int otherPicture = 0;
    int couldNotCompare = 0;
    std::int64_t version = -1;
    AroundArtworkRepair around;
    around.begun = [&](sqlite3 *handle) -> std::string {
        if (wanted) {
            const std::optional<stick_backup::DbSetContents> now = stick_backup::readDbSetContents(pathFromUtf8(db), handle);
            if (!now) {
                result.notCompared = true;
                return NotReadBack;
            }
            if (now != wanted) {
                result.notAsExpected = true;
                return "the library was written by another program";
            }
        }
        if (coverLinksHookForTesting) {
            coverLinksHookForTesting(db, CoverLinksStep::Checked);
        }
        return {};
    };
    around.beforeCommit = [&](sqlite3 *handle) -> std::string {
        // Whatever still points at a link to the source, counted before the
        // rename that follows it.
        std::string error;
        std::vector<std::pair<std::int64_t, std::string>> still;
        if (!tracksOnPlayerLinks(handle, still, &error)) {
            return error;
        }
        for (const auto &[trackId, reference] : still) {
            if (!isOfSource(reference)) {
                continue;
            }
            (notTheSources.count(reference) != 0 ? otherPicture : nameForLinks ? renamed : left)++;
            couldNotCompare += static_cast<int>(notCompared.count(trackId));
        }
        // A stick without a name: there is nothing to rename a link to, and
        // what a player mounts such a stick as is not known here. On any
        // other every link row to the source, also the ones no track points
        // at any more, except where the number has another picture here.
        if (nameForLinks) {
            if (coverLinksHookForTesting) {
                coverLinksHookForTesting(db, CoverLinksStep::BeforeRename);
            }
            if (relabelLinksIn(handle, isOfSource, newLabel, notTheSources, &error) < 0) {
                return error;
            }
        }
        version = dataVersion(handle);
        return {};
    };
    around.committed = [&](sqlite3 *handle) {
        if (coverLinksHookForTesting) {
            coverLinksHookForTesting(db, CoverLinksStep::Committed);
        }
        // A -wal goes into the database now, as closing would do it anyway:
        // what is read next is then what stays.
        sqlite3_wal_checkpoint_v2(handle, nullptr, SQLITE_CHECKPOINT_TRUNCATE, nullptr, nullptr);
        result.written = contentsSince(handle, db, version);
    };
    const ArtworkRepair repair = repairArtwork(engineLibraryPath, entries, {}, {}, {}, {}, nullptr, &around);
    if (result.notAsExpected) {
        return result;
    }
    if (!repair.error.empty()) {
        result.inUse = repair.databaseInUse;
        result.error = "could not prepare the covers in the Engine library: " + repair.error;
        return result;
    }
    result.copied = repair.repaired;
    result.artworkFiles = repair.artworkFiles;
    result.renamed = renamed;
    result.left = left;
    result.otherPicture = otherPicture;
    result.couldNotCompare = couldNotCompare;
    return result;
}

}  // namespace seabass::infrastructure::engine
