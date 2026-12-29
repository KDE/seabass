// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/metadata_store.hpp"

#include "domain/matching_policy.hpp"

#include <sqlite3.h>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <process.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <set>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <map>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

#include "application/library_file_name.hpp"
#include "application/genre_spelling.hpp"
#include "application/path_key.hpp"
#include "domain/cue_origins.hpp"
#include "domain/junk_cue.hpp"
#include "domain/metadata_backup_plan.hpp"
#include "domain/metadata_merge.hpp"
#include "domain/track_matching.hpp"
#include "infrastructure/compression/zlib_compressor.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/local/analysis_backup.hpp"
#include "infrastructure/local/cue_origins_file.hpp"
#include "infrastructure/local/kept_engine_analysis_file.hpp"
#include "infrastructure/local/sqlite_statement.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_analysis_merge.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/stick_backup/library_catalog_mtime.hpp"
#include "infrastructure/whole_file.hpp"

namespace seabass::infrastructure::local
{

namespace fs = std::filesystem;
using domain::CuePoint;
using domain::PlaylistMembership;
using domain::Track;

namespace
{

constexpr const char *Context = "metadata store";
// 2 added two columns. fallback_key, so a row first stored under a
// filename (because the catalog had no artist and title yet) is still
// found once those arrive, instead of being filed a second time as a new
// track. authored_at, so the merge rule can ask when the DJ last changed
// a field rather than when a backup run last looked at the row.
// 3 deleted the phantom memory cues before 0:00.
// 4 added cue_engine_shift_ms (#50): for a row whose cues came from an
// Engine catalog, the shift the reader had put on them
// (Track::cueTimelineShiftMs); NULL for cues from anywhere else. Rows
// earlier versions took in from Engine are marked 0: Engine's own
// positions, which is what the reader returned before the shift existed.
// Cues from an Engine row that carries the mark of Engine's rekordbox
// import (Track::engineCuesOnRekordboxTimeline) are on rekordbox's
// timeline as stored, and are NULL like any other catalog's.
// The analyses tables (#149) came later without a version of their own:
// they are only added (CREATE TABLE IF NOT EXISTS), so every Seabass at 4
// opens a store that has them, and this one gives them to a store that
// has not. A new version would have every shipped Seabass move the store
// aside.
constexpr int SchemaVersion = 4;
// The beat grid and waveform tables' own version (#149). Builds before
// it had none, and their tables are rebuilt (see the constructor).
// Version 2 added analyses.seabass_grid, analysis_sha, parts_held, stick and
// stick_label, with the stick in what makes a record unique; tables of
// version 1 are made anew with their records kept.
constexpr int AnalysisTablesVersion = 2;
constexpr const char *AnalysesTable = R"sql(
    CREATE TABLE IF NOT EXISTS analyses (
        id INTEGER PRIMARY KEY,
        track_id INTEGER NOT NULL REFERENCES tracks(id) ON DELETE CASCADE,
        library TEXT NOT NULL,
        content_sha TEXT NOT NULL,
        audio_bytes INTEGER NOT NULL DEFAULT 0,
        row_tempo INTEGER,
        engine_rekordbox_timeline INTEGER NOT NULL DEFAULT 0,
        source_stamp TEXT NOT NULL DEFAULT '',
        parts_not_kept TEXT NOT NULL DEFAULT '',
        stick_file TEXT NOT NULL DEFAULT '',
        first_seen TEXT NOT NULL,
        last_seen TEXT NOT NULL,
        seen_order INTEGER NOT NULL,
        seabass_grid INTEGER,
        analysis_sha TEXT NOT NULL DEFAULT '',
        parts_held TEXT NOT NULL DEFAULT '',
        stick TEXT NOT NULL DEFAULT '',
        stick_label TEXT NOT NULL DEFAULT '',
        UNIQUE (track_id, library, stick, stick_file, content_sha, audio_bytes)
    );
        )sql";
constexpr const char *AnalysisPartsTable = R"sql(
    CREATE TABLE IF NOT EXISTS analysis_parts (
        analysis_id INTEGER NOT NULL REFERENCES analyses(id) ON DELETE CASCADE,
        name TEXT NOT NULL,
        sha TEXT NOT NULL,
        file_bytes INTEGER NOT NULL DEFAULT 0,
        PRIMARY KEY (analysis_id, name)
    );
        )sql";

// A block is a few hundred bytes, so it is in its row, not a part file.
// format is the block's (CueOriginsFormatVersion).
constexpr const char *CueOriginsTable = R"sql(
    CREATE TABLE IF NOT EXISTS cue_origins (
        track_id INTEGER NOT NULL REFERENCES tracks(id) ON DELETE CASCADE,
        stick TEXT NOT NULL,
        path_key TEXT NOT NULL,
        format INTEGER NOT NULL,
        block TEXT NOT NULL,
        kept_order INTEGER NOT NULL,
        PRIMARY KEY (track_id, stick, path_key)
    );
    CREATE TABLE IF NOT EXISTS cue_origins_newer_named (stick TEXT PRIMARY KEY);
        )sql";

// Whether `table` has `column`, so a migration adds it only once: a
// store whose version was put back by hand (or by a test) may have it.
bool hasColumn(sqlite3 *db, const char *table, const char *column)
{
    const std::string sql = "PRAGMA table_info(" + std::string(table) + ")";
    Statement info(db, sql.c_str(), Context);
    while (info.step()) {
        if (info.columnText(1) == column) {
            return true;
        }
    }
    return false;
}

// The shared RAII statement and exec() with this store's error-message
// context bound in, so call sites stay two arguments.
struct Stmt : Statement
{
    Stmt(sqlite3 *db, const char *sql) : Statement(db, sql, Context) {}
};

void exec(sqlite3 *db, const char *sql)
{
    local::exec(db, sql, Context);
}

// Adds the tables that came without a schema version of their own, a
// statement at a time (none has a ';' inside). A store that cannot be written
// still opens, to be read: a table it lacks is then an empty one of this
// connection only, so every reader finds nothing kept. Any other failure (a
// full disk, a damaged file) throws. Returns whether the store was read-only.
bool addTables(sqlite3 *db, const std::string &sql)
{
    bool readOnly = false;
    std::size_t end = 0;
    for (std::size_t at = 0; (end = sql.find(';', at)) != std::string::npos; at = end + 1) {
        std::string one = sql.substr(at, end + 1 - at);
        try {
            exec(db, one.c_str());
        } catch (const std::runtime_error &) {
            if ((sqlite3_errcode(db) & 0xff) != SQLITE_READONLY) {
                throw;
            }
            readOnly = true;
            if (const auto create = one.find("CREATE TABLE"); create != std::string::npos) {
                exec(db, one.insert(create + 7, "TEMP ").c_str());
            }
        }
    }
    return readOnly;
}

// Which stick each value of a row was taken from (#460), beside field_dates
// and by the same rule: it holds only while the row has the authored_at it was
// written beside. Empty is not known.
constexpr const char *FieldSourcesTable = R"sql(
    CREATE TABLE IF NOT EXISTS field_sources (
        track_id INTEGER PRIMARY KEY REFERENCES tracks(id) ON DELETE CASCADE,
        authored_at TEXT NOT NULL,
        cues_from TEXT NOT NULL,
        engine_cues_from TEXT NOT NULL,
        rating_from TEXT NOT NULL,
        comment_from TEXT NOT NULL,
        play_count_from TEXT NOT NULL
    );
        )sql";

// Fills the table of a store that comes without it, with what its rows can
// prove. Once, as it is made: later a second stick's rows look the same as
// those of one the store has always had.
//
// - A store that has only ever seen one stick has every value from it, however
//   often it was backed up. Its rows all name that stick, and so do the
//   analyses and cue records kept by stick. A stick before it leaves no trace
//   where this one has since stored every row again. That is let pass: this
//   one is then its successor, and its value was weighed against each of the
//   other's.
// - Otherwise a row stored once has every value from the stick it names; one
//   stored again names the last stick, whichever its values came from.
//
// By the library id, never the label, and only one that is a stick's alone.
void fillFieldSources(sqlite3 *db)
{
    std::set<std::string> sticks;
    const auto collect = [&](const char *sql) {
        Stmt named(db, sql);
        while (named.step()) {
            sticks.insert(named.columnText(0));
        }
    };
    // With '' for whatever names none, which may be another stick's. No
    // released Seabass left an analysis so, only development builds.
    collect("SELECT DISTINCT coalesce(library_id, '') FROM tracks");
    for (const char *table : {"analyses", "cue_origins"}) {
        if (hasColumn(db, table, "stick")) {
            collect(("SELECT DISTINCT stick FROM " + std::string(table)).c_str());
        }
    }
    const bool onlyOne = sticks.size() == 1;
    for (const std::string &stick : sticks) {
        if (stick.empty() || application::isLabelKeyedLibraryId(stick)) {
            continue;
        }
        Stmt fill(db, "INSERT OR IGNORE INTO field_sources SELECT id, authored_at, library_id, library_id, library_id, "
                      "library_id, library_id FROM tracks WHERE library_id = ? AND (? OR first_seen = updated_at)");
        fill.bind(1, stick);
        fill.bind(2, onlyOne ? 1 : 0);
        fill.run();
    }
}

// How a track is spelled for display once it is off the stick.
//
// Stick-relative, because an absolute path is a claim about a mount
// point that will not be there next time. Display only: it is not what
// tracks are matched on. Purely lexical -- lexically_relative rather
// than fs::relative -- so it never touches the filesystem and gives the
// same answer for a stick that is no longer plugged in.
std::string stickRelativePath(const std::string &filePath, const fs::path &stickRoot)
{
    if (filePath.empty()) {
        return {};
    }
    if (!stickRoot.empty()) {
        fs::path relative = pathFromUtf8(filePath).lexically_normal().lexically_relative(stickRoot.lexically_normal());
        const std::string text = pathToGenericUtf8(relative);
        // lexically_relative walks up with ".." when the path is not
        // under the root at all; such an answer says nothing about the
        // stick and must not become a key.
        if (!text.empty() && text != "." && text.rfind("..", 0) != 0) {
            return text;
        }
    }
    // A path we cannot place on the stick still has a filename, and a
    // filename is a weaker key rather than no key. Losing the track
    // entirely would be worse.
    return pathToGenericUtf8(pathFromUtf8(filePath).filename());
}

// What two rows have to agree on to be the same track: artist, title
// and length, the same rule domain::matchTracks() uses everywhere else
// in Seabass, with the filename as the fallback matchTracks also uses.
//
// Not the file path. A path is the strongest signal when both sides are
// looking at one stick, and the weakest thing to key a store on: the
// whole point of this store is that it outlives the stick, and a
// re-export renames folders, a rebuilt library moves Contents/ around,
// and the same track bought again lands somewhere else entirely.
// Artist and title travel with the recording.
//
// Length is not part of the key, because two readings of one file differ
// by rounding; it is a guard applied to the candidates the key finds,
// with the same tolerance and the same "only when both readings are
// real" rule matchTracks uses. A zero duration means unreadable, not a
// zero-length track, and gating on it would split one track into two
// rows the moment one catalog failed to report a length.
// Preferences sets this, but never upwards -- see
// MatchingPolicy::backupIdentitySeconds().

// "2026-09-11T21:55:00Z" as seconds since the epoch, 0 for anything
// that is not that shape.
//
// Hand-parsed rather than via std::get_time, which needs a locale-bound
// stream to read a format this store writes itself, and timegm(), which
// is not portable. The format is fixed at the one call site that
// produces it (isoTimestampUtc), so there is nothing here to be liberal
// about.
std::int64_t epochFromIsoTimestamp(const std::string &text)
{
    int year = 0;
    unsigned month = 0;
    unsigned day = 0;
    unsigned hour = 0;
    unsigned minute = 0;
    unsigned second = 0;
    if (std::sscanf(text.c_str(), "%d-%2u-%2uT%2u:%2u:%2uZ", &year, &month, &day, &hour, &minute, &second) != 6) {
        return 0;
    }
    if (year < 1970 || month < 1 || month > 12 || day < 1 || day > 31) {
        return 0;
    }
    // Days since 1970-01-01 by Howard Hinnant's days_from_civil, the
    // standard branch-free form of the calculation std::chrono's own
    // year_month_day uses. Shifting the year to start in March makes
    // the leap day the last day of the year, which is what removes
    // every special case from the arithmetic.
    const int y = static_cast<int>(year) - (month <= 2 ? 1 : 0);
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153u * (month + (month > 2 ? -3 : 9)) + 2u) / 5u + day - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    const std::int64_t days = static_cast<std::int64_t>(era) * 146097 + static_cast<std::int64_t>(doe) - 719468;
    return days * 86400 + static_cast<std::int64_t>(hour) * 3600 + static_cast<std::int64_t>(minute) * 60 + second;
}

// A date kept here, for comparing: 0, not known, where a player without a
// clock wrote the stick it is of (#658). It stays in the store as it is.
std::int64_t knownChangeTime(std::int64_t at)
{
    using namespace std::chrono;
    const std::int64_t now = duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
    return stick_backup::canBeTimeOfChange(at, now) ? at : 0;
}

// The inverse of epochFromIsoTimestamp, for writing a date that came
// from a file's mtime rather than from the clock.
std::string isoTimestampFromEpoch(std::int64_t seconds)
{
    const std::time_t asTime = static_cast<std::time_t>(seconds);
    std::tm tm{};
#if defined(_WIN32)
    gmtime_s(&tm, &asTime);
#else
    gmtime_r(&asTime, &tm);
#endif
    char buffer[32];
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buffer;
}

// The strong key: normalized artist and title, or empty when the track
// does not have both.
std::string titleArtistMatchKey(const Track &track)
{
    if (auto key = domain::titleArtistKey(track)) {
        return "ta:" + *key;
    }
    return {};
}

// The weak one, kept alongside rather than instead of the strong one.
//
// Storing only whichever key happened to be available was the bug: a
// track catalogued without an artist got filed under its filename, and
// when the DJ later fixed the tags the next backup looked it up under
// "ta:" only, found nothing, and stored a second row -- with the first
// row still holding the cues. Two keys per row, either of which can
// find it, is what makes that one track instead of two.
std::string filenameMatchKey(const Track &track)
{
    const std::string filename = domain::normalizeFilename(track.filename);
    return filename.empty() ? std::string() : "fn:" + filename;
}

// Two real lengths within tolerance. A length that could not be read (0)
// agrees with nothing here; whether it may stand aside is decided by the
// lookup in store(), which knows how many rows the key names -- the same
// rule domain::matchTracks applies.
bool durationsAgree(double a, double b)
{
    if (a <= 0.0 || b <= 0.0) {
        return false;
    }
    return std::abs(a - b) <= domain::MatchingPolicy::backupIdentitySeconds();
}

std::string lowercased(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

std::string kindToText(CuePoint::Kind kind)
{
    return kind == CuePoint::Kind::Hot ? "hot" : "memory";
}

CuePoint::Kind kindFromText(const std::string &text)
{
    return text == "hot" ? CuePoint::Kind::Hot : CuePoint::Kind::Memory;
}

// What a kept .DAT list is tied to (#377): the cues stored beside it,
// by place, number and kind, in a fixed order. Colour and comment take
// no part: they do not move a cue. Places go in as their bits, not as
// text, which LC_NUMERIC would spell with a comma under some locales.
std::string cueListKey(const std::vector<CuePoint> &cues)
{
    const auto bits = [](double value) {
        std::uint64_t pattern = 0;
        std::memcpy(&pattern, &value, sizeof pattern);
        return static_cast<unsigned long long>(pattern);
    };
    std::vector<std::string> lines;
    lines.reserve(cues.size());
    for (const CuePoint &cue : cues) {
        char line[128];
        std::snprintf(line, sizeof line, "%s %d %016llx %d %016llx", kindToText(cue.kind).c_str(), cue.hotCueNumber,
                      bits(cue.positionMs), cue.isLoop ? 1 : 0, bits(cue.loopEndMs));
        lines.emplace_back(line);
    }
    std::sort(lines.begin(), lines.end());
    std::string all;
    for (const std::string &line : lines) {
        all += line;
        all += '\n';
    }
    return hashing::toHex(hashing::Sha256::of(all));
}

std::string readWholeFile(const fs::path &path)
{
    std::ifstream in(infrastructure::longPathSafe(path), std::ios::binary);
    if (!in) {
        return {};
    }
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

}  // namespace

// ---- construction ---------------------------------------------------

MetadataStore::MetadataStore(fs::path databasePath) : m_databasePath(std::move(databasePath))
{
    openAndMigrate();
}

MetadataStore::~MetadataStore()
{
    if (m_db) {
        sqlite3_close(m_db);
    }
}

fs::path MetadataStore::defaultDatabasePath()
{
    return paths::localMetadataDir() / "metadata.db";
}

int MetadataStore::storedTrackCountIfPresent(fs::path databasePath)
{
    std::error_code ec;
    if (!fs::exists(databasePath, ec)) {
        return 0;
    }
    sqlite3 *db = nullptr;
    // READONLY and no CREATE: the point of this function is that asking
    // costs nothing and changes nothing.
    if (sqlite3_open_v2(pathToUtf8(databasePath).c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        sqlite3_close(db);
        return 0;
    }
    int count = 0;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM tracks", -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            count = sqlite3_column_int(stmt, 0);
        }
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return count;
}

bool MetadataStore::canTakeArtwork(const std::string &path)
{
    if (path.empty()) {
        return false;
    }
    // intakeArtwork() reads the whole file and takes nothing from an
    // empty one; this asks the same question without reading it.
    std::error_code ec;
    const fs::path file = pathFromUtf8(path);
    return fs::is_regular_file(file, ec) && fs::file_size(file, ec) > 0 && !ec;
}

fs::path MetadataStore::artworkDir() const
{
    return m_databasePath.parent_path() / "artwork";
}

// The version an existing database was written with, or 0 when it has
// none (no file, or one written before schema_version existed).
namespace
{

int schemaVersionOf(const fs::path &databasePath)
{
    std::error_code ec;
    if (!fs::exists(databasePath, ec)) {
        return 0;
    }
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(pathToUtf8(databasePath).c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        sqlite3_close(db);
        return -1;  // there is a file, and it is not a database we can read
    }
    int version = 0;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT version FROM schema_version", -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            version = sqlite3_column_int(stmt, 0);
        }
    } else if (sqlite3_errcode(db) == SQLITE_NOTADB) {
        // The open above cannot tell: SQLite opens any file and reads it
        // only when asked something. A file that is not a database is
        // found out here, and it is the case the -1 above is for. Taken
        // for "no schema_version table" instead, it was opened in place
        // and every launch refused the store with "file is not a
        // database" for as long as the file was there.
        version = -1;
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return version;
}

}  // namespace

void MetadataStore::openAndMigrate()
{
    std::error_code ec;
    fs::create_directories(m_databasePath.parent_path(), ec);

    // A database from a different schema is moved aside rather than
    // migrated or deleted.
    //
    // Seabass is pre-1.0 and does not pay back-compatibility tax, so
    // there is no migration to write. But this store is the one place
    // that may hold cues no stick has any more, so deleting it is not
    // available either: "we changed the schema" is not a reason to lose
    // a DJ's work. Renaming costs nothing, leaves the file where a
    // person can find it, and CREATE TABLE IF NOT EXISTS then builds a
    // clean one -- which a single Back Up Now refills from the stick.
    //
    // 1 -> 2 is the exception, and the reason the exception exists is
    // the paragraph above. Moving a version-1 store aside would be
    // correct and would still lose exactly the cues this feature is for:
    // a stick that has been reformatted since the backup cannot refill
    // it. The change is one added column, so it is migrated in place
    // once the database is open, below.
    const int existing = schemaVersionOf(m_databasePath);
    // Every version so far has been migrated in place rather than moved
    // aside: 1 -> 2 added two columns (see above), 2 -> 3 deletes noise
    // that was never data. Neither can fail to produce a store that is
    // still worth having, which is the test for doing it in place.
    const bool migrateInPlace = existing >= 1 && existing < SchemaVersion;
    if (!migrateInPlace && existing != 0 && existing != SchemaVersion) {
        // isoTimestampUtc()'s colons (the "T14:23:45Z" part) are fine as
        // a stored value -- every other call site uses it that way --
        // but not as part of a filename: NTFS reads a colon there as the
        // start of an Alternate Data Stream name, so fs::rename() failed
        // to find any such "file", set ec, and this correctly-but-
        // needlessly threw "could not move it aside" on every Windows
        // run that ever hit this path.
        std::string timestamp = isoTimestampUtc();
        std::replace(timestamp.begin(), timestamp.end(), ':', '-');
        fs::path superseded = m_databasePath;
        superseded += ".superseded-" + std::to_string(existing) + "-" + timestamp;
        fs::rename(m_databasePath, superseded, ec);
        if (ec) {
            throw std::runtime_error(std::string(Context) + ": found a database written by another version of "
                                      "Seabass and could not move it aside: " + ec.message());
        }
    }

    if (sqlite3_open(pathToUtf8(m_databasePath).c_str(), &m_db) != SQLITE_OK) {
        const std::string message = m_db ? sqlite3_errmsg(m_db) : "could not open database";
        sqlite3_close(m_db);
        m_db = nullptr;
        throw std::runtime_error(std::string(Context) + ": " + message);
    }

    // No destructor runs for a constructor that throws, so from here on
    // every throw closes the connection on its way out. Without this a
    // migration that failed, or a file that is not a database, left one
    // connection (and its file descriptor) open for the life of the
    // process, one more every time the store was asked for again.
    struct CloseOnThrow
    {
        sqlite3 *&db;
        bool armed = true;
        ~CloseOnThrow()
        {
            if (armed) {
                sqlite3_close(db);
                db = nullptr;
            }
        }
    } closeOnThrow{m_db};

    // Two connections exist in the running app: the one the browse view
    // reads through and the one a backup writes through. A reader that
    // arrives mid-transaction should wait rather than fail the page.
    sqlite3_busy_timeout(m_db, 5000);
    exec(m_db, "PRAGMA foreign_keys = ON;");

    // In place, before the CREATE TABLEs below: they are all IF NOT
    // EXISTS, so they would leave a version-1 tracks table exactly as it
    // is and the added columns would never appear.
    //
    // In one transaction, and the reason is that ALTER TABLE ADD COLUMN
    // is not idempotent. Run as three autocommitted statements, a
    // process killed between the ALTER and the version bump would leave
    // a database that still reads as version 1 and now has the column:
    // the next launch re-enters this branch, the ALTER throws "duplicate
    // column name" out of the constructor, and because the move-aside
    // path deliberately skips version 1 there is nothing to recover it.
    // The store this feature exists to protect would be unopenable, for
    // good. A transaction makes the whole step happen or none of it.
    if (migrateInPlace) {
        // A copy first. Every earlier version was migrated in place with
        // nothing to lose (1 -> 2 only added columns), but 3 deletes
        // rows, and this database is the one place that may hold cues no
        // stick has any more. The copy is the same move-aside the
        // unknown-version path makes, minus the part where the store
        // itself goes away.
        std::error_code existsEc;
        fs::path beside = m_databasePath;
        beside += ".before-schema-" + std::to_string(SchemaVersion);
        if (!fs::exists(beside, existsEc)) {
            std::error_code copyEc;
            fs::copy_file(m_databasePath, beside, copyEc);
            if (copyEc) {
                // The copy failing used to be ignored, and the migration
                // below -- which deletes rows -- ran anyway. A safety net
                // that is allowed to not be there is not one: the
                // move-aside path a paragraph up throws for exactly this,
                // and this path is the one protecting cues no stick has
                // any more.
                //
                // The database is already open at this point and the
                // destructor does not run for a constructor that throws,
                // so it is closed here, the same as every other throw in
                // this function.
                sqlite3_close(m_db);
                m_db = nullptr;
                throw std::runtime_error(std::string(Context) + ": could not copy the store aside before migrating it "
                                          "to schema " + std::to_string(SchemaVersion) + ", so the migration was not "
                                          "run: " + copyEc.message());
            }
        }
        exec(m_db, "BEGIN IMMEDIATE");
        struct RollbackGuard
        {
            sqlite3 *db;
            bool committed = false;
            ~RollbackGuard()
            {
                if (!committed) {
                    sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
                }
            }
        } guard{m_db};
        if (existing == 1) {
            exec(m_db, "ALTER TABLE tracks ADD COLUMN fallback_key TEXT NOT NULL DEFAULT '';");
            exec(m_db, "ALTER TABLE tracks ADD COLUMN authored_at TEXT NOT NULL DEFAULT '';");
            // Every version-1 row carries one key, in a column that
            // says which kind it is. A row keyed by filename already has
            // its fallback key; it just has it in the other column, and
            // copying it across is what lets the strong key replace it
            // later without the row losing the only way it can still be
            // found.
            exec(m_db, "UPDATE tracks SET fallback_key = match_key WHERE match_key LIKE 'fn:%';");
            // The best guess available for rows written before the two
            // dates were told apart. It is an upper bound on when the
            // authored fields were really written, which is the
            // direction that makes an old backup lose to a stick rather
            // than beat it.
            exec(m_db, "UPDATE tracks SET authored_at = updated_at;");
        }
        if (existing < 3) {
            // The noise this store took in before it knew better: memory
            // cues at or before 0:00. Engine records "no main cue" as a
            // sample offset of -1, which the reader turned into a cue a
            // fraction of a millisecond before the track starts, and one
            // real store here held 958 of them -- a phantom cue on every
            // un-cued track, shown in the browse list as "Memory cue at
            // --:--", counted in every cue count, and offered back by a
            // restore. They were never anyone's work, so there is
            // nothing to weigh up: they go.
            // Loops are spared: a loop is a real thing someone set, and
            // rekordbox memory loops read back as Kind::Memory with
            // isLoop, so an intro loop on the first bar lives exactly
            // here. Deleting one would take a DJ's own work out of the
            // one place that may hold it after the stick is gone.
            //
            // Negative only, not the whole first second. The paragraph
            // above describes Engine's -1 sentinel read back as a
            // position a fraction of a millisecond BEFORE the track,
            // and that is what the 958 were. `position_ms < 1000` also
            // took every cue in the first second -- which is a
            // judgement call the user owns, not noise. domain::isJunkCue
            // treats a negative position as junk "whatever the user
            // prefers" and everything in [0, 1000) only when
            // MatchingPolicy::ignoreCuesAtStart() is on, and this ran
            // without asking.
            //
            // So a DJ who keeps a "track start" pad and turned that
            // preference off had those cues deleted out of the one place
            // that may still hold them after the stick is gone -- by a
            // migration, once, with no way back. The write path already
            // applies the preference (withoutJunkCues below), so nothing
            // new arrives that should not be here; this only ever needed
            // to clean out what predates that filter.
            exec(m_db, "DELETE FROM cues WHERE position_ms < 0 AND is_loop = 0;");
        }
        if (existing < 4 && !hasColumn(m_db, "tracks", "cue_engine_shift_ms")) {
            exec(m_db, "ALTER TABLE tracks ADD COLUMN cue_engine_shift_ms REAL;");
            // The last stick a row was read from is the best guess for
            // where its cues came from: source_format moves on every run,
            // the cues only when they won. A row last read from Engine
            // whose cues came from a rekordbox stick is read as Engine's
            // positions, and a restore then moves them by a lead-in shift
            // that was never on them; nothing in an older store tells
            // the two apart.
            exec(m_db, "UPDATE tracks SET cue_engine_shift_ms = 0 WHERE source_format = 'engine';");
        }
        exec(m_db, ("UPDATE schema_version SET version = " + std::to_string(SchemaVersion) + ";").c_str());
        exec(m_db, "COMMIT");
        guard.committed = true;
    }

    // cue_engine_shift_ms: where the cues came from an Engine catalog
    // (#50), the shift the reader had added to them, so the Engine
    // position is position_ms minus this; NULL for cues on rekordbox's
    // timeline. See SchemaVersion. (Its comment lives here rather than in
    // the SQL: SQLite keeps the CREATE text, and a comment after the last
    // column is in the way of an ALTER TABLE ... DROP COLUMN.)
    exec(m_db, R"sql(
        CREATE TABLE IF NOT EXISTS tracks (
            id INTEGER PRIMARY KEY,
            match_key TEXT NOT NULL,
            fallback_key TEXT NOT NULL DEFAULT '',
            relative_path TEXT NOT NULL,
            filename TEXT NOT NULL,
            title TEXT NOT NULL DEFAULT '',
            artist TEXT NOT NULL DEFAULT '',
            duration_seconds REAL NOT NULL DEFAULT 0,
            bpm REAL NOT NULL DEFAULT 0,
            music_key TEXT NOT NULL DEFAULT '',
            rating INTEGER,
            comment TEXT NOT NULL DEFAULT '',
            play_count INTEGER,
            last_played_at TEXT NOT NULL DEFAULT '',
            artwork_sha TEXT NOT NULL DEFAULT '',
            artwork_extension TEXT NOT NULL DEFAULT '',
            library_id TEXT NOT NULL DEFAULT '',
            stick_label TEXT NOT NULL DEFAULT '',
            source_format TEXT NOT NULL DEFAULT '',
            first_seen TEXT NOT NULL,
            updated_at TEXT NOT NULL,
            -- When an authored field was last actually written, which is
            -- not the same fact as updated_at and must not be confused
            -- with it. updated_at moves every time a backup run touches
            -- the row, including runs that decided nothing; this moves
            -- only when a cue, rating, comment or play count changed.
            -- The merge rule's last step compares this against a stick's
            -- catalog mtime, and using updated_at for it meant a routine
            -- re-run over an untouched stick silently dated the store
            -- later than work done elsewhere in between.
            authored_at TEXT NOT NULL DEFAULT '',
            cue_engine_shift_ms REAL
        );
    )sql");
    exec(m_db, R"sql(
        CREATE TABLE IF NOT EXISTS cues (
            track_id INTEGER NOT NULL REFERENCES tracks(id) ON DELETE CASCADE,
            kind TEXT NOT NULL,
            hot_number INTEGER NOT NULL DEFAULT 0,
            position_ms REAL NOT NULL DEFAULT 0,
            color TEXT NOT NULL DEFAULT '',
            comment TEXT NOT NULL DEFAULT '',
            is_loop INTEGER NOT NULL DEFAULT 0,
            loop_end_ms REAL NOT NULL DEFAULT 0
        );
    )sql");
    // Track::engineCues, with no version of its own: 1.0 moves a database of
    // a newer version aside, and the DJ's backup with it. It leaves this
    // table alone.
    bool readOnly = addTables(m_db, R"sql(
        CREATE TABLE IF NOT EXISTS engine_cues (
            track_id INTEGER NOT NULL REFERENCES tracks(id) ON DELETE CASCADE,
            kind TEXT NOT NULL,
            hot_number INTEGER NOT NULL DEFAULT 0,
            position_ms REAL NOT NULL,
            color TEXT NOT NULL DEFAULT '',
            comment TEXT NOT NULL DEFAULT '',
            is_loop INTEGER NOT NULL DEFAULT 0,
            loop_end_ms REAL NOT NULL DEFAULT 0
        );
        CREATE INDEX IF NOT EXISTS engine_cues_track ON engine_cues(track_id);
    )sql");
    // Track::datCues (#377), with no version of their own either, for the
    // same reason. A track with a row in dat_cue_lists had its .DAT list
    // kept, empty or not; one without (every backup made before) did not,
    // and its restore goes without the comparison. cues_key ties the list
    // to the cues stored beside it: a build that does not know these
    // tables (a 1.0.x sharing the store) can write other cues and leave
    // the list, which is then no longer theirs and is not read.
    readOnly |= addTables(m_db, R"sql(
        CREATE TABLE IF NOT EXISTS dat_cue_lists (
            track_id INTEGER PRIMARY KEY REFERENCES tracks(id) ON DELETE CASCADE,
            analysis_file TEXT NOT NULL,
            cues_key TEXT NOT NULL
        );
        CREATE TABLE IF NOT EXISTS dat_cues (
            track_id INTEGER NOT NULL REFERENCES tracks(id) ON DELETE CASCADE,
            kind TEXT NOT NULL,
            hot_number INTEGER NOT NULL DEFAULT 0,
            position_ms REAL NOT NULL,
            color TEXT NOT NULL DEFAULT '',
            comment TEXT NOT NULL DEFAULT '',
            is_loop INTEGER NOT NULL DEFAULT 0,
            loop_end_ms REAL NOT NULL DEFAULT 0
        );
        CREATE INDEX IF NOT EXISTS dat_cues_track ON dat_cues(track_id);
    )sql");
    // Track::storedDates (#441), with no version of its own either. A row is
    // in it while its fields are not all as old as its authored_at, the date of
    // the newest stick any was taken from. Holds only while the row still has
    // the authored_at it was written beside: a build that does not know this
    // table can change the row, and authored_at speaks for all of it again.
    // Dates in seconds.
    readOnly |= addTables(m_db, R"sql(
        CREATE TABLE IF NOT EXISTS field_dates (
            track_id INTEGER PRIMARY KEY REFERENCES tracks(id) ON DELETE CASCADE,
            authored_at TEXT NOT NULL,
            cues_at INTEGER NOT NULL,
            engine_cues_at INTEGER NOT NULL,
            rating_at INTEGER NOT NULL,
            comment_at INTEGER NOT NULL,
            play_count_at INTEGER NOT NULL
        );
    )sql");
    // Track::genre (#368), with no version of its own either: 1.0 reads only
    // the columns it names, so it leaves this table alone, and as it has
    // foreign keys on, a track it deletes takes its genre along. No row: no
    // genre was backed up; "" one backed up as none. genre_at and genre_from
    // (StoredDates::genre, ValueOrigins::genre) always hold, as no other build
    // writes this table: a genre has its own date, and never moves the row's
    // authored_at, which 1.0 takes for the date of its cues, rating, comment
    // and play count. A genre backed up would otherwise date cues from
    // January as new, and 1.0 offer them over the ones a stick has from March.
    readOnly |= addTables(m_db, R"sql(
        CREATE TABLE IF NOT EXISTS genres (
            track_id INTEGER PRIMARY KEY REFERENCES tracks(id) ON DELETE CASCADE,
            genre TEXT NOT NULL,
            genre_at INTEGER NOT NULL,
            genre_from TEXT NOT NULL
        );
    )sql");
    exec(m_db, R"sql(
        CREATE TABLE IF NOT EXISTS playlists (
            track_id INTEGER NOT NULL REFERENCES tracks(id) ON DELETE CASCADE,
            name TEXT NOT NULL,
            position INTEGER NOT NULL DEFAULT -1
        );
    )sql");
    // Beat grids and waveforms (#149): the tables carry a version of their
    // own (beat_grid_tables_version), since CREATE TABLE IF NOT EXISTS
    // leaves a table of an older shape as it is and every query on it then
    // fails. Tables of version 1 are migrated in place. Tables without a
    // version (a development build before it; no released Seabass wrote
    // them) are rebuilt: their records go, and the next run's sweep takes
    // the parts they named.
    // Tables of a newer version are a newer Seabass's: left exactly as they
    // are, and this build neither backs up nor restores beat grids and
    // waveforms with them (analysisTablesFromNewerBuild()).
    readOnly |= addTables(m_db, "CREATE TABLE IF NOT EXISTS beat_grid_tables_version (version INTEGER NOT NULL);");
    const auto analysisTablesVersion = [&]() {
        Stmt v(m_db, "SELECT version FROM beat_grid_tables_version");
        return v.step() ? v.columnInt(0) : 0;
    };
    if (analysisTablesVersion() < AnalysisTablesVersion) {
        exec(m_db, "BEGIN IMMEDIATE");
        try {
            // Checked again under the write lock: another handle may have
            // rebuilt them meanwhile, or a newer Seabass made them.
            if (const int from = analysisTablesVersion(); from < AnalysisTablesVersion) {
                if (from < 1) {
                    exec(m_db, "DROP TABLE IF EXISTS analysis_parts;");
                    exec(m_db, "DROP TABLE IF EXISTS analyses;");
                } else if (hasColumn(m_db, "analyses", "id")) {
                    // Without the table (a first open cut short after the
                    // version) it is made below, columns and all.
                    // Renamed, the parts follow their table; the parts
                    // go before the records, so no drop cascades into
                    // what was copied.
                    const bool parts = hasColumn(m_db, "analysis_parts", "sha");
                    exec(m_db, "ALTER TABLE analyses RENAME TO analyses_before;");
                    if (parts) {
                        exec(m_db, "ALTER TABLE analysis_parts RENAME TO analysis_parts_before;");
                    }
                    exec(m_db, AnalysesTable);
                    exec(m_db, AnalysisPartsTable);
                    const std::string columns =
                        "id, track_id, library, content_sha, audio_bytes, row_tempo, engine_rekordbox_timeline, "
                        "source_stamp, parts_not_kept, stick_file, first_seen, last_seen, seen_order";
                    exec(m_db, ("INSERT INTO analyses (" + columns + ") SELECT " + columns + " FROM analyses_before;")
                                   .c_str());
                    if (parts) {
                        exec(m_db, "INSERT INTO analysis_parts (analysis_id, name, sha, file_bytes) "
                                   "SELECT analysis_id, name, sha, file_bytes FROM analysis_parts_before;");
                        exec(m_db, "DROP TABLE analysis_parts_before;");
                    }
                    exec(m_db, "DROP TABLE analyses_before;");
                }
                exec(m_db, "DELETE FROM beat_grid_tables_version;");
                Stmt insert(m_db, "INSERT INTO beat_grid_tables_version (version) VALUES (?)");
                insert.bind(1, AnalysisTablesVersion);
                insert.run();
            }
            exec(m_db, "COMMIT");
        } catch (...) {
            sqlite3_exec(m_db, "ROLLBACK", nullptr, nullptr, nullptr);
            throw;
        }
    }
    m_analysisTablesNewer = analysisTablesVersion() > AnalysisTablesVersion;
    if (!m_analysisTablesNewer) {
        // One record per distinct analysis of a library seen for a track; content_sha is the
        // SHA-256 of its parts' names and shas and of the row tempo and the
        // mark beside them (row_tempo: hundredths of a BPM, NULL unknown;
        // engine_rekordbox_timeline: Engine's grid on rekordbox's timeline);
        // audio_bytes the audio file's size (0 unknown); seen_order says which
        // was seen last (larger is later, across the whole table);
        // source_stamp what the run compares to skip unchanged files;
        // seabass_grid whether Seabass's own analysis made the grid (NULL
        // not known); analysis_sha the analysis without the DJ's work in it
        // (analysisShaOf()), parts_held what the record holds of it
        // (partsHeldText()); both '' in a record of version 1 until a run
        // meets the same content again or a cut (of three records or more)
        // works them out; stick whose record it is (stickKeyOf(); ''
        // in one of version 1) and stick_label that stick's name then.
        for (const char *sql : {AnalysesTable, AnalysisPartsTable, CueOriginsTable,
                                "CREATE INDEX IF NOT EXISTS analyses_by_track ON analyses(track_id, library, seen_order);",
                                "CREATE INDEX IF NOT EXISTS analysis_parts_by_sha ON analysis_parts(sha);"}) {
            readOnly |= addTables(m_db, sql);
        }
    }
    // Made and filled in one, or the next open would find it made and empty.
    // A store that cannot be written has none, and knows of no value where it
    // came from.
    if (!hasColumn(m_db, "field_sources", "authored_at")) {
        exec(m_db, "BEGIN");
        try {
            if (addTables(m_db, FieldSourcesTable)) {
                readOnly = true;
            } else {
                fillFieldSources(m_db);
            }
            exec(m_db, "COMMIT");
        } catch (...) {
            sqlite3_exec(m_db, "ROLLBACK", nullptr, nullptr, nullptr);
            throw;
        }
    }
    exec(m_db, "CREATE INDEX IF NOT EXISTS tracks_by_match_key ON tracks(match_key);");
    exec(m_db, "CREATE INDEX IF NOT EXISTS tracks_by_fallback_key ON tracks(fallback_key);");
    exec(m_db, "CREATE INDEX IF NOT EXISTS cues_by_track ON cues(track_id);");
    exec(m_db, "CREATE INDEX IF NOT EXISTS playlists_by_track ON playlists(track_id);");
    exec(m_db, "CREATE TABLE IF NOT EXISTS schema_version (version INTEGER NOT NULL);");

    Stmt version(m_db, "SELECT version FROM schema_version");
    if (!version.step()) {
        Stmt insert(m_db, "INSERT INTO schema_version (version) VALUES (?)");
        insert.bind(1, SchemaVersion);
        insert.run();
    }

    // Match keys stored with "|" between title and artist (#329): a build
    // before this one wrote a "ta:" key so, and stable 1.0.x does again on
    // its backups when it opens the same file. On every open, a row whose
    // match_key is exactly the old packing of its own stored title and
    // artist gets the new key, so the next backup finds it instead of
    // adding a second row beside it. Any other "ta:" key was built from
    // values the row no longer holds (the title refreshed while the artist
    // read empty keeps the key, see store()) and is left as it is: it is
    // still found the way it was before. Looked for with a read first; the
    // write lock is taken only when a row is to move, and then in one
    // transaction. If the move cannot be made (read-only file, a writer
    // holding the lock past the timeout), the store opens with its keys
    // unmoved: lookups fall back to the filename, as they did before.
    try {
        const auto findRekeys = [&]() {
            std::vector<std::pair<sqlite3_int64, std::string>> rekey;
            Stmt select(m_db, "SELECT id, title, artist, match_key FROM tracks "
                              "WHERE match_key LIKE 'ta:%' AND instr(match_key, '|') > 0");
            while (select.step()) {
                Track row;
                row.title = select.columnText(1);
                row.artist = select.columnText(2);
                const std::string stored = select.columnText(3);
                const auto old = domain::pipeJoinedTitleArtistKey(row);
                const std::string key = titleArtistMatchKey(row);
                if (old && stored == "ta:" + *old && !key.empty() && key != stored) {
                    rekey.emplace_back(select.columnInt64(0), key);
                }
            }
            return rekey;
        };
        if (!findRekeys().empty()) {
            bool inTransaction = false;
            try {
                exec(m_db, "BEGIN IMMEDIATE");
                inTransaction = true;
                // Asked again under the write lock: another handle may
                // have moved the rows meanwhile.
                for (const auto &[id, key] : findRekeys()) {
                    Stmt update(m_db, "UPDATE tracks SET match_key = ? WHERE id = ?");
                    update.bind(1, key);
                    update.bindInt64(2, id);
                    update.run();
                }
                exec(m_db, "COMMIT");
                inTransaction = false;
            } catch (...) {
                if (inTransaction) {
                    sqlite3_exec(m_db, "ROLLBACK", nullptr, nullptr, nullptr);
                }
                throw;
            }
        }
    } catch (const std::exception &e) {
        std::cerr << "metadata store: left the match keys as they are (" << e.what() << ")\n";
    }
    // Nor written later on this connection, should the store become writable:
    // what goes into its own tables would be gone with it.
    if (readOnly) {
        exec(m_db, "PRAGMA query_only = ON;");
    }
    closeOnThrow.armed = false;
}

// ---- artwork --------------------------------------------------------

namespace
{

struct ArtworkIntake
{
    std::string sha;
    std::string extension;
    bool copied = false;
    std::uint64_t bytes = 0;
    // Why an image that is there was not kept: it did not read whole.
    std::string problem;
};

// Copies a cover image next to the database under its own SHA-256, and
// answers with the hash the row should keep.
//
// Content-addressed rather than one copy per track: a library where 1500
// tracks share 300 album covers stores 300 files, and a second backup run
// over the same stick writes none of them again. The extension is kept
// alongside the hash so a viewer can be handed a path with a type on it;
// the hash alone would leave every image extensionless.
ArtworkIntake intakeArtwork(const std::string &sourcePath, const fs::path &artworkDir)
{
    ArtworkIntake intake;
    if (sourcePath.empty()) {
        return intake;
    }
    // Whole or not at all (#296): part of a cover kept under the hash of
    // that part would pass for the track's cover, and is never fetched
    // again, since a row with a cover keeps it.
    std::string why;
    bool opened = false;
    const std::optional<std::string> read = infrastructure::readWholeFile(pathFromUtf8(sourcePath), &why, &opened);
    if (!read) {
        if (opened) {
            intake.problem = "The cover " + sourcePath + " could not be read: " + why
                             + ". It is not backed up this time; check the stick (a damaged one reads short), "
                               "and the next backup tries it again.";
        }
        return intake;
    }
    const std::string &bytes = *read;
    if (bytes.empty()) {
        return intake;
    }

    intake.sha = hashing::toHex(hashing::Sha256::of(bytes));
    intake.extension = lowercased(pathToGenericUtf8(pathFromUtf8(sourcePath).extension()));
    if (intake.extension.empty()) {
        intake.extension = ".jpg";
    }

    std::error_code ec;
    fs::create_directories(infrastructure::longPathSafe(artworkDir), ec);
    const fs::path destination = artworkDir / pathFromUtf8(intake.sha + intake.extension);
    if (fs::exists(infrastructure::longPathSafe(destination), ec)) {
        return intake;
    }

    std::ofstream out(infrastructure::longPathSafe(destination), std::ios::binary | std::ios::trunc);
    if (!out) {
        // A cover we cannot copy is not a reason to lose the track's
        // cues. Drop the image, keep the row.
        intake.sha.clear();
        intake.extension.clear();
        return intake;
    }
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.close();
    if (!out) {
        fs::remove(infrastructure::longPathSafe(destination), ec);
        intake.sha.clear();
        intake.extension.clear();
        return intake;
    }

    intake.copied = true;
    intake.bytes = bytes.size();
    return intake;
}

// For MetadataSource::libraryUnread: another track of each key may be there.
void countOneMore(std::map<std::string, int> &countByKey)
{
    for (auto &[key, count] : countByKey) {
        ++count;
    }
}

}  // namespace

std::uint64_t MetadataStore::artworkBytesOnDisk() const
{
    std::error_code ec;
    std::uint64_t total = 0;
    for (const auto &entry : fs::directory_iterator(artworkDir(), ec)) {
        if (entry.is_regular_file(ec)) {
            total += entry.file_size(ec);
        }
    }
    return total;
}

// ---- writing --------------------------------------------------------

std::optional<MetadataStore::StoredRow> MetadataStore::findStoredRow(const Track &track, const std::string &relativePath,
                                                                    const std::map<std::string, int> &countByMatchKey,
                                                                    const std::map<std::string, int> &countByFallbackKey)
{
    // Two keys, so a row first stored under a filename is found
    // again once the DJ fixes the tags -- and a row stored with
    // full tags is still found by a catalog that has since lost
    // them. Both spellings of one track reach one row.
    //
    // The strong key is asked first, and the filename is only
    // consulted when artist and title recognised NOTHING -- not
    // merely when they failed to produce a length-compatible
    // row. The distinction is the whole safety of the fallback.
    //
    // Say the store holds a radio edit of "One Track" and some
    // unrelated recording that happens to share the basename
    // mix.mp3, and the extended mix of "One Track" arrives. The
    // strong key finds the radio edit and rejects it on length,
    // correctly: this is a different mix and wants a row of its
    // own. If that counted as "found nothing", the filename pass
    // would then run, land on the unrelated recording whose
    // length happens to agree, and the UPDATE below would stamp
    // that row with this track's title and artist -- another
    // track's cues, silently relabelled. A strong-key hit is
    // therefore decisive even when it ends in no match.
    static constexpr const char *ByMatchKey =
        "SELECT id, rating, comment, play_count, artwork_sha, duration_seconds, authored_at, updated_at, "
        "relative_path, bpm FROM tracks WHERE match_key = ? ORDER BY id";
    static constexpr const char *ByFallbackKey =
        "SELECT id, rating, comment, play_count, artwork_sha, duration_seconds, authored_at, updated_at, "
        "relative_path, bpm FROM tracks WHERE fallback_key = ? ORDER BY id";

    struct Row
    {
        StoredRow stored;
        double durationSeconds = 0.0;
        std::string relativePath;
    };
    std::optional<StoredRow> found;

    // Returns whether the key named any row at all, and sets the
    // stored-row variables above when one of them is this track.
    //
    // A row is this track when both lengths are real and agree.
    // When either length cannot be read, the row is this track only
    // if nothing else could be: the key names that one row and no
    // other track in this batch carries the key. The same rule
    // domain::matchTracks applies; see its comment for why it is
    // not stricter.
    const auto lookUp = [&](const char *sql, const std::string &key, const std::map<std::string, int> &counts) {
        if (key.empty()) {
            return false;
        }
        const auto counted = counts.find(key);
        const int batchCount = counted == counts.end() ? 0 : counted->second;
        std::vector<Row> rows;
        Stmt find(m_db, sql);
        find.bind(1, key);
        while (find.step()) {
            Row row;
            row.stored.id = find.columnInt64(0);
            row.stored.rating = find.columnOptionalInt(1);
            row.stored.comment = find.columnText(2);
            row.stored.playCount = find.columnOptionalInt(3);
            row.stored.artworkSha = find.columnText(4);
            row.durationSeconds = find.columnDouble(5);
            // authored_at, falling back to updated_at for a row
            // migrated from version 1, which did not tell the
            // two apart.
            const std::string authored = find.columnText(6);
            row.stored.modifiedAt = knownChangeTime(epochFromIsoTimestamp(authored.empty() ? find.columnText(7) : authored));
            row.relativePath = find.columnText(8);
            row.stored.bpm = find.columnDouble(9);
            rows.push_back(std::move(row));
        }
        const Row *chosen = nullptr;
        for (const Row &row : rows) {
            if (durationsAgree(row.durationSeconds, track.durationSeconds)) {
                chosen = &row;
                break;
            }
        }
        // Lengths could not decide. The same file on the same
        // stick is still this track: a re-backup of a radio edit
        // and an extended mix that both lack a length would
        // otherwise match neither row and insert both again on
        // every run, piling up rows that never merge.
        //
        // Only a tie-breaker between rows the key already named.
        // A path is never how a track is found -- a backup from a
        // rebuilt or different stick still matches on artist and
        // title -- so this cannot pair a row with some other
        // track; it only says which of the named rows is this one.
        if (!chosen && !relativePath.empty()) {
            for (const Row &row : rows) {
                if ((row.durationSeconds <= 0.0 || track.durationSeconds <= 0.0)
                    && row.relativePath == relativePath) {
                    chosen = &row;
                    break;
                }
            }
        }
        if (!chosen && rows.size() == 1 && batchCount == 1
            && (rows.front().durationSeconds <= 0.0 || track.durationSeconds <= 0.0)) {
            chosen = &rows.front();
        }
        if (chosen) {
            found = chosen->stored;
        }
        return !rows.empty();
    };

    const bool strongKeyNamedARow = lookUp(ByMatchKey, titleArtistMatchKey(track), countByMatchKey);
    if (!found && !strongKeyNamedARow) {
        lookUp(ByFallbackKey, filenameMatchKey(track), countByFallbackKey);
    }
    return found;
}

std::vector<std::int64_t> MetadataStore::rowIdsFor(const std::vector<Track> &tracks, const MetadataSource &source)
{
    std::map<std::string, int> countByMatchKey;
    std::map<std::string, int> countByFallbackKey;
    for (const Track &incoming : source.wholeStick.empty() ? tracks : source.wholeStick) {
        if (const std::string key = titleArtistMatchKey(incoming); !key.empty()) {
            countByMatchKey[key]++;
        }
        if (const std::string key = filenameMatchKey(incoming); !key.empty()) {
            countByFallbackKey[key]++;
        }
    }
    if (source.libraryUnread) {
        countOneMore(countByMatchKey);
        countOneMore(countByFallbackKey);
    }
    std::vector<std::int64_t> ids(tracks.size(), 0);
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        const Track &track = tracks[i];
        if (!track.streamingSource.empty()
            || (titleArtistMatchKey(track).empty() && filenameMatchKey(track).empty())) {
            continue;
        }
        if (const auto row = findStoredRow(track, stickRelativePath(track.filePath, source.stickRoot), countByMatchKey,
                                           countByFallbackKey)) {
            ids[i] = row->id;
        }
    }
    return ids;
}


MetadataBackupSummary MetadataStore::store(const std::vector<Track> &tracks, const MetadataSource &source,
                                            application::ProgressReporter &progress,
                                            const application::CancellationToken &cancel)
{
    MetadataBackupSummary summary;
    const std::string now = isoTimestampUtc();
    // What an authored field written by this run is dated with, and it
    // is NOT "now".
    //
    // It answers "when did the DJ last change this?", and the
    // answer travels with the value rather than with the run that
    // copied it. Stamping the clock would date everything this backup
    // learned to today: read stick A today and its months-old cues
    // would then beat stick B's, written last week, purely because A was
    // the one plugged in. Carrying the source stick's catalog mtime
    // forward keeps the comparison stick-date against stick-date.
    //
    // A stick whose date is not known (a player without a clock wrote it)
    // is dated 1970, which reads as not known here and as old in 1.0. Not
    // the clock: what it has would beat what was really changed later on
    // another stick, unasked (#658).
    const std::int64_t stickAt = knownChangeTime(source.catalogModifiedAt);
    const std::string authoredNow = isoTimestampFromEpoch(stickAt);
    const fs::path artwork = artworkDir();

    progress.start("Storing metadata", tracks.size());
    summary.rowIds.assign(tracks.size(), 0);
    exec(m_db, "BEGIN IMMEDIATE");
    // Any throw between here and COMMIT must not leave the database in a
    // transaction; a ROLLBACK on an already-finished transaction is
    // harmless, one that never runs is not.
    struct RollbackGuard
    {
        sqlite3 *db;
        bool committed = false;
        ~RollbackGuard()
        {
            if (!committed) {
                sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
            }
        }
    } guard{m_db};

    // How many tracks on the stick share each key. An incoming track whose
    // length cannot be read may only land on an existing row when nothing
    // else on the stick could be that row -- two unknown-length tracks
    // under one artist and title are the radio edit and the extended mix,
    // and letting both merge into one row is the mix-up.
    //
    // Counted over the whole stick when the caller has it, because what
    // was ticked is not a fact about the track: counted over the batch, a
    // copy stored alone merged into its recording's row and rewrote its
    // file and playlists, and the same copy stored beside the other got a
    // row of its own. The names below still say "batch"; they count the
    // stick whenever the source carries it.
    std::map<std::string, int> batchCountByMatchKey;
    std::map<std::string, int> batchCountByFallbackKey;
    for (const Track &incoming : source.wholeStick.empty() ? tracks : source.wholeStick) {
        if (const std::string key = titleArtistMatchKey(incoming); !key.empty()) {
            batchCountByMatchKey[key]++;
        }
        if (const std::string key = filenameMatchKey(incoming); !key.empty()) {
            batchCountByFallbackKey[key]++;
        }
    }
    if (source.libraryUnread) {
        countOneMore(batchCountByMatchKey);
        countOneMore(batchCountByFallbackKey);
    }

    std::set<std::int64_t> writtenNow;
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        if (cancel.cancelled()) {
            summary.cancelled = true;
            break;
        }
        progress.tick(i);

        const Track &track = tracks[i];
        summary.tracksSeen++;

        // A streaming link names no file on any stick -- its path
        // points into a cache on whatever computer manages playback --
        // so there is nothing a restore could ever put back on it.
        if (!track.streamingSource.empty()) {
            summary.tracksWithoutIdentity++;
            continue;
        }
        const std::string matchKey = titleArtistMatchKey(track);
        const std::string fallbackKey = filenameMatchKey(track);
        if (matchKey.empty() && fallbackKey.empty()) {
            // No artist and title, and no filename either. There is
            // nothing to recognise this row by later, so storing it
            // would only ever produce a row nothing can match.
            summary.tracksWithoutIdentity++;
            continue;
        }
        const std::string relativePath = stickRelativePath(track.filePath, source.stickRoot);

        std::int64_t id = 0;
        bool exists = false;
        std::optional<int> storedRating;
        std::optional<int> storedPlayCount;
        std::string storedComment;
        std::string storedArtworkSha;
        std::int64_t storedModifiedAt = 0;
        double storedBpm = 0.0;
        if (const auto row = findStoredRow(track, relativePath, batchCountByMatchKey, batchCountByFallbackKey)) {
            exists = true;
            id = row->id;
            storedRating = row->rating;
            storedComment = row->comment;
            storedPlayCount = row->playCount;
            storedArtworkSha = row->artworkSha;
            storedModifiedAt = row->modifiedAt;
            storedBpm = row->bpm;
        }

        std::vector<CuePoint> storedCues;
        std::vector<CuePoint> storedEngineCues;
        // Each field is compared by its own date.
        domain::StoredDates dates = domain::StoredDates::all(storedModifiedAt);
        if (exists) {
            storedCues = cuesFor(id);
            storedEngineCues = engineCuesFor(id, storedCues, storedBpm);
            dates = fieldDatesFor(id).value_or(dates);
        }

        // A memory cue sitting at 0:00 is a stray press, not authored
        // work (domain/junk_cue.hpp). An incoming one does not come in
        // here: not into what is stored, not into the incoming count that
        // decides which side has more, and so never back out onto a stick
        // through a restore -- which would put back exactly what Library
        // Health had just cleaned off. storedCues is the row as stored,
        // which may still hold strays an older build took in: the merge
        // rule compares it as it is; the cue timing correction below
        // leaves them out.
        const domain::CueSplit split = domain::splitCues(track, storedCues, storedEngineCues);
        const std::vector<CuePoint> &incomingCues = split.cues;

        // The shared merge rule, per authored field group: a blank is
        // filled, more cues wins, otherwise the later edit wins. The
        // stick is the incoming side here and the store the existing
        // one; the restore path runs the same rule with the two the
        // other way round, which is the whole point of it living in the
        // domain rather than here.
        //
        // Cues compare within half a beat when the stick and the store
        // agree on the tempo, else the fallback, and a loop only ever
        // equals a loop: the same comparison Sync makes.
        const double cueToleranceMs = domain::cueToleranceMsFor(track.bpm, storedBpm);
        // Where the dates do not tell which is newer, only what the person
        // was shown is replaced; without that the store keeps its own.
        const bool shown = exists && i < source.replacesAsShown.size();
        // What another copy of the song on this stick brought stays, in this
        // run or as the plan found each value: no question of which is newer.
        const bool mayAsk = shown && !writtenNow.contains(id);
        const auto among = shown ? source.replacesAsShown[i].amongCopies : domain::AmongCopies{};
        bool unsure = false;
        const auto takesAsOf = [&](std::int64_t incomingAt, std::int64_t storedFieldAt, bool amongCopies, const auto &rule) {
            const bool asks = mayAsk && !amongCopies;
            const domain::Weighed weighed = domain::weigh(incomingAt, storedFieldAt, rule);
            unsure = unsure || (weighed.unsure && asks);
            return weighed.takes && (!weighed.unsure || asks);
        };
        const auto takes = [&](std::int64_t storedFieldAt, bool amongCopies, const auto &rule) {
            return takesAsOf(stickAt, storedFieldAt, amongCopies, rule);
        };
        // The same look at the analysis files as the page's plan takes.
        // Without a row shown to anybody the store keeps its own either way.
        domain::CuesMayBeLater mayBeLater;
        if (shown) {
            mayBeLater = [&](const std::string &analysisFile) {
                return cuesMayBeLaterThan(stickAt, source.stickRoot / "PIONEER", analysisFile);
            };
        }
        const std::int64_t cuesAt =
            domain::cuesChangedAt(track, incomingCues, storedCues, stickAt, dates.cues, cueToleranceMs, mayBeLater);
        const bool writeCues = takesAsOf(cuesAt, dates.cues, among.cues, [&](std::int64_t at, std::int64_t storedAt) {
            return domain::backupTakesCues(track, incomingCues, storedCues, at, storedAt, cueToleranceMs);
        });
        const bool writeEngineCues = takes(dates.engineCues, among.engineCues, [&](std::int64_t at, std::int64_t storedAt) {
            return domain::backupTakesEngineCues(track, split.engine, storedEngineCues, at, storedAt, cueToleranceMs);
        });
        const bool writeRating = takes(dates.rating, among.rating, [&](std::int64_t at, std::int64_t storedAt) {
            return domain::takeIncomingRating(track.rating, storedRating, at, storedAt);
        });
        const bool writeComment = takes(dates.comment, among.comment, [&](std::int64_t at, std::int64_t storedAt) {
            return domain::takeIncomingComment(track.comment, storedComment, at, storedAt);
        });
        const bool writePlayCount =
            domain::takeIncomingPlayCount(track.playCount, storedPlayCount, stickAt, dates.playCount);
        // Compared as Sync compares it, case and outer blanks aside (#368);
        // the spelling stored stays where the two are one.
        const domain::GenreSame sameGenre = [](std::string_view a, std::string_view b) { return application::sameGenre(a, b); };
        const std::optional<std::string> incomingGenre = domain::genreForBackup(track);
        const std::optional<std::string> storedGenre = exists ? storedGenreFor(id) : std::nullopt;
        const bool writeGenre = incomingGenre
            && takes(dates.genre, among.genre, [&](std::int64_t at, std::int64_t storedAt) {
                   return domain::takeIncomingGenre(*incomingGenre, storedGenre.value_or(std::string()), at, storedAt, sameGenre);
               });

        // The person agreed to what the row said would go (#460). Another
        // window or another stick's backup may have changed the store since,
        // so what goes is asked again, here where nothing can come between.
        if (shown) {
            domain::Track stored;
            stored.sourceId = std::to_string(id);
            stored.bpm = storedBpm;
            stored.cues = storedCues;
            stored.engineCues = storedEngineCues;
            stored.rating = storedRating;
            stored.comment = storedComment;
            stored.playCount = storedPlayCount;
            stored.genre = storedGenre.value_or(std::string());
            const domain::ReplacedValues now =
                domain::replacedByBackup(track, split, stored,
                                         {.cues = writeCues,
                                          .engineCues = writeEngineCues,
                                          .rating = writeRating,
                                          .comment = writeComment,
                                          .playCount = writePlayCount,
                                          .genre = writeGenre,
                                          .unsure = unsure},
                                         {source.strongId, {{stored.sourceId, valueOriginsFor(id)}}, {}}, sameGenre);
            if (now.goesBeyond(source.replacesAsShown[i])) {
                summary.leftAlone.push_back(i);
                continue;
            }
        }
        summary.cuesAtStartLeftOut += static_cast<int>(track.cues.size() - domain::withoutJunkCues(track.cues).size());

        // Cues an earlier build misread on a row Engine's rekordbox import
        // left unplayed (domain::cuesWithMisreadTimingCorrected()): the
        // rule keeps the stored copy, which compares equal, and a restore
        // to Engine would put it back late. Only the places and the shift
        // are taken from this reading (NULL, on rekordbox's timeline);
        // every label and colour stays as stored. Not authored work, so
        // authored_at does not move. The backup plan offers such a track
        // by the same function (MetadataBackupProposal::cueTimingCorrected).
        std::optional<double> storedShift;
        if (exists) {
            Stmt shiftNow(m_db, "SELECT cue_engine_shift_ms IS NOT NULL, cue_engine_shift_ms FROM tracks WHERE id = ?");
            shiftNow.bindInt64(1, id);
            if (shiftNow.step() && shiftNow.columnInt(0) != 0) {
                storedShift = shiftNow.columnDouble(1);
            }
        }
        std::optional<std::vector<CuePoint>> retimedCues;
        if (storedShift && !writeCues && track.format == "engine" && track.engineCuesOnRekordboxTimeline) {
            // Strays left out of the stored side as of the incoming one
            // (an older build stored them): they are not compared, and
            // not written back, as a cue write never writes them.
            retimedCues = domain::cuesWithMisreadTimingCorrected(track, incomingCues, domain::withoutJunkCues(storedCues),
                                                                 *storedShift, cueToleranceMs);
        }

        // A track the rule decided against on at least one group: the
        // stick offered something, the store already had something else,
        // and what was stored won.
        const bool cuesConflict = !storedCues.empty() && !incomingCues.empty() &&
                                   !domain::cueSetsEqual(storedCues, incomingCues, cueToleranceMs);
        const bool ratingConflict = storedRating.has_value() && track.rating.has_value() &&
                                     *storedRating != *track.rating;
        const bool commentConflict = !storedComment.empty() && !track.comment.empty() &&
                                      storedComment != track.comment;
        const bool playCountConflict = storedPlayCount.has_value() && track.playCount.has_value() &&
                                        *storedPlayCount != *track.playCount;
        const bool genreConflict = storedGenre && !storedGenre->empty() && incomingGenre && !incomingGenre->empty()
            && !sameGenre(*storedGenre, *incomingGenre);

        // Artwork is only fetched when the row has none: a cover is not
        // authored data, so a stored one is as good as an incoming one
        // and re-hashing every image on every run would make a second
        // backup cost as much as the first.
        ArtworkIntake artworkIntake;
        if (storedArtworkSha.empty() && !track.artworkPath.empty()) {
            artworkIntake = intakeArtwork(track.artworkPath, artwork);
            if (!artworkIntake.problem.empty()) {
                summary.artworkProblems.push_back(artworkIntake.problem);
            }
            if (artworkIntake.copied) {
                summary.artworkFilesAdded++;
                summary.artworkBytesAdded += artworkIntake.bytes;
            }
        }

        std::string lastPlayed;
        if (track.lastPlayedAt) {
            const std::time_t asTime = std::chrono::system_clock::to_time_t(*track.lastPlayedAt);
            std::tm tm{};
#if defined(_WIN32)
            gmtime_s(&tm, &asTime);
#else
            gmtime_r(&asTime, &tm);
#endif
            char buffer[32];
            std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &tm);
            lastPlayed = buffer;
        }

        if (!exists) {
            Stmt insert(m_db, R"sql(
                INSERT INTO tracks (match_key, fallback_key, relative_path, filename, title, artist,
                                    duration_seconds, bpm, music_key, rating, comment,
                                    play_count, last_played_at, artwork_sha, artwork_extension,
                                    library_id, stick_label, source_format, first_seen, updated_at,
                                    authored_at)
                VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)
            )sql");
            insert.bind(1, matchKey);
            insert.bind(2, fallbackKey);
            insert.bind(3, relativePath);
            insert.bind(4, track.filename);
            insert.bind(5, track.title);
            insert.bind(6, track.artist);
            insert.bind(7, track.durationSeconds);
            insert.bind(8, track.bpm);
            insert.bind(9, track.key);
            insert.bind(10, track.rating);
            insert.bind(11, track.comment);
            insert.bind(12, track.playCount);
            insert.bind(13, lastPlayed);
            insert.bind(14, artworkIntake.sha);
            insert.bind(15, artworkIntake.extension);
            insert.bind(16, source.libraryId);
            insert.bind(17, source.stickLabel);
            insert.bind(18, track.format);
            insert.bind(19, now);
            insert.bind(20, now);
            insert.bind(21, authoredNow);
            insert.run();
            id = sqlite3_last_insert_rowid(m_db);
            keepValueOrigins(id, authoredNow, domain::ValueOrigins::all(source.strongId));
            if (incomingGenre) {
                keepGenre(id, *incomingGenre, stickAt, source.strongId);
            }
            summary.tracksAdded++;
        }

        // Identity fields (title, artist, duration, bpm, key, where it
        // was last seen) always refresh: they are what the software
        // wrote, not what the DJ authored, and the freshest reading of
        // them is the best one.
        if (exists) {
            Stmt update(m_db, R"sql(
                UPDATE tracks SET match_key = CASE WHEN ? <> '' THEN ? ELSE match_key END,
                                  fallback_key = CASE WHEN ? <> '' THEN ? ELSE fallback_key END,
                                  relative_path = CASE WHEN ? <> '' THEN ? ELSE relative_path END,
                                  filename = CASE WHEN ? <> '' THEN ? ELSE filename END,
                                  title = CASE WHEN ? <> '' THEN ? ELSE title END,
                                  artist = CASE WHEN ? <> '' THEN ? ELSE artist END,
                                  duration_seconds = CASE WHEN ? > 0 THEN ? ELSE duration_seconds END,
                                  bpm = CASE WHEN ? > 0 THEN ? ELSE bpm END,
                                  music_key = CASE WHEN ? <> '' THEN ? ELSE music_key END,
                                  library_id = ?, stick_label = ?, source_format = ?, updated_at = ?
                WHERE id = ?
            )sql");
            // Both keys refresh with the rest: a title corrected on the
            // stick has to be findable under the corrected spelling, or
            // the next backup files it as a second track.
            //
            // Every identity field is guarded the same way, and it is
            // the same guarantee the merge rule's first step makes about
            // authored fields: a reading that is empty is not a reading.
            // A catalog that has lost a track's tags reports no title
            // and no artist, and writing that straight through would
            // blank the title on a row that has one and clear the strong
            // key off it -- leaving the entry findable by filename
            // alone, or by nothing, and showing as a bare filename in
            // the list. A zero duration or bpm means unreadable rather
            // than a zero-length track, so those are guarded on > 0 for
            // exactly the same reason.
            //
            // Where a reading does have a value it still wins outright:
            // these are what the software wrote rather than what the DJ
            // authored, so the freshest real reading of them is the best
            // one, and no date needs consulting.
            update.bind(1, matchKey);
            update.bind(2, matchKey);
            update.bind(3, fallbackKey);
            update.bind(4, fallbackKey);
            update.bind(5, relativePath);
            update.bind(6, relativePath);
            update.bind(7, track.filename);
            update.bind(8, track.filename);
            update.bind(9, track.title);
            update.bind(10, track.title);
            update.bind(11, track.artist);
            update.bind(12, track.artist);
            update.bind(13, track.durationSeconds);
            update.bind(14, track.durationSeconds);
            update.bind(15, track.bpm);
            update.bind(16, track.bpm);
            update.bind(17, track.key);
            update.bind(18, track.key);
            update.bind(19, source.libraryId);
            update.bind(20, source.stickLabel);
            update.bind(21, track.format);
            update.bind(22, now);
            update.bindInt64(23, id);
            update.run();

            if (writeRating) {
                Stmt set(m_db, "UPDATE tracks SET rating = ? WHERE id = ?");
                set.bind(1, track.rating);
                set.bindInt64(2, id);
                set.run();
            }
            if (writeComment) {
                Stmt set(m_db, "UPDATE tracks SET comment = ? WHERE id = ?");
                set.bind(1, track.comment);
                set.bindInt64(2, id);
                set.run();
            }
            if (writePlayCount) {
                Stmt set(m_db, "UPDATE tracks SET play_count = ?, last_played_at = ? WHERE id = ?");
                set.bind(1, track.playCount);
                set.bind(2, lastPlayed);
                set.bindInt64(3, id);
                set.run();
            }
            if (!artworkIntake.sha.empty() && storedArtworkSha.empty()) {
                Stmt set(m_db, "UPDATE tracks SET artwork_sha = ?, artwork_extension = ? WHERE id = ?");
                set.bind(1, artworkIntake.sha);
                set.bind(2, artworkIntake.extension);
                set.bindInt64(3, id);
                set.run();
            }

            // Only when an authored field actually moved, which is the
            // whole point of keeping this apart from updated_at.
            //
            // Cover art is not in the list: it is not the DJ's work, and
            // a cover arriving from a stick must not date the row's cues
            // to today. Neither is anything in the UPDATE above, which
            // is what the software wrote rather than what a person did.
            //
            // Nor is the genre (#368): it keeps its own date, beside it.
            if (writeGenre) {
                dates.genre = stickAt;
                keepGenre(id, *incomingGenre, dates.genre, source.strongId);
            }
            if (writeRating || writeComment || writePlayCount || writeCues || writeEngineCues) {
                // What was taken is as old as this stick, the rest stays as
                // old as it was, also where the stick has the same: its date
                // is its whole library's, so it may be new for something
                // else, and would then refuse a value the DJ set on another
                // stick in between. Cues that may be newer than their library
                // are of no known date. The row's own date never goes back: an
                // older stick can fill a gap in a newer row.
                const std::int64_t takenAt = stickAt;
                dates = {writeCues ? cuesAt : dates.cues, writeEngineCues ? takenAt : dates.engineCues,
                         writeRating ? takenAt : dates.rating, writeComment ? takenAt : dates.comment,
                         writePlayCount ? takenAt : dates.playCount, dates.genre};
                const std::int64_t newest = std::max(takenAt, storedModifiedAt);
                const std::string authored = isoTimestampFromEpoch(newest);
                // Whose each value is (#460): read before the row's
                // authored_at moves, which is what it holds by.
                domain::ValueOrigins from = valueOriginsFor(id);
                from = {writeCues ? source.strongId : from.cues, writeEngineCues ? source.strongId : from.engineCues,
                        writeRating ? source.strongId : from.rating, writeComment ? source.strongId : from.comment,
                        writePlayCount ? source.strongId : from.playCount, from.genre};
                Stmt set(m_db, "UPDATE tracks SET authored_at = ? WHERE id = ?");
                set.bind(1, authored);
                set.bindInt64(2, id);
                set.run();
                Stmt clear(m_db, "DELETE FROM field_dates WHERE track_id = ?");
                clear.bindInt64(1, id);
                clear.run();
                // The genre's date is kept with the genre, not here.
                domain::StoredDates others = dates;
                others.genre = newest;
                if (others != domain::StoredDates::all(newest)) {
                    Stmt keep(m_db, "INSERT INTO field_dates (track_id, authored_at, cues_at, engine_cues_at, rating_at, comment_at, "
                                    "play_count_at) VALUES (?, ?, ?, ?, ?, ?, ?)");
                    keep.bindInt64(1, id);
                    keep.bind(2, authored);
                    int at = 3;
                    for (const std::int64_t date : {dates.cues, dates.engineCues, dates.rating, dates.comment, dates.playCount}) {
                        keep.bindInt64(at++, date);
                    }
                    keep.run();
                }
                keepValueOrigins(id, authored, from);
            }
        }

        std::optional<double> newShift = storedShift;
        if (writeCues) {
            Stmt shift(m_db, "UPDATE tracks SET cue_engine_shift_ms = ? WHERE id = ?");
            // Cues from a row Engine's rekordbox import left unplayed are
            // on rekordbox's timeline as stored: recorded as such (NULL),
            // not as Engine's own positions (0), which a restore would
            // write back unmoved onto a row that no longer has the mark.
            if (track.format == "engine" && !track.engineCuesOnRekordboxTimeline) {
                newShift = track.cueTimelineShiftMs;
                shift.bind(1, *newShift);
            } else {
                newShift.reset();
                shift.bindNull(1);
            }
            shift.bindInt64(2, id);
            shift.run();
            replaceCues(id, incomingCues);
            // The .DAT's list goes with the cues it was read beside, and
            // only with them: cues from anywhere else leave none, as a
            // list from an older reading would say the DJ moved what
            // differs between two sources.
            replaceDatCues(id, track.datCues, track.datCuesFile);
            summary.cuesStored += static_cast<int>(incomingCues.size());
        }

        if (retimedCues) {
            Stmt shift(m_db, "UPDATE tracks SET cue_engine_shift_ms = NULL WHERE id = ?");
            shift.bindInt64(1, id);
            shift.run();
            replaceCues(id, *retimedCues);
            newShift.reset();
            replaceDatCues(id, std::nullopt, {});
        }

        // A reading that finds the stored cues as they are (within the
        // 1 ms of a cue origin, not the merge rule's half beat) brings the
        // .DAT list of those very cues: kept, so a backup made before the
        // list was kept gets one without a cue having to change first.
        // A reading the stored cues only resemble leaves the list alone.
        if (!writeCues && !retimedCues && track.datCues && !incomingCues.empty() &&
            domain::cueSetsEqual(domain::withoutJunkCues(storedCues), incomingCues, domain::CueOriginWithinMs)) {
            replaceDatCues(id, track.datCues, track.datCuesFile);
        }

        // cue_engine_shift_ms is for both lists, so Engine's own cues go
        // along when it changes, and come in by it. Unset, the shift is the
        // file's, which an Engine row with cues knows.
        double fileShift = storedShift.value_or(0.0);
        for (const domain::CatalogRowRef &row : track.catalogRows) {
            if (row.format == "engine" && !row.cues.empty()) {
                fileShift = track.format == "engine" && track.engineCuesOnRekordboxTimeline ? track.engineCueWriteShiftMs
                                                                                            : row.cueTimelineShiftMs;
            }
        }
        const double moved = newShift.value_or(fileShift) - (writeEngineCues ? fileShift : storedShift.value_or(fileShift));
        if (writeEngineCues || (moved != 0.0 && !storedEngineCues.empty())) {
            std::vector<CuePoint> own = writeEngineCues ? split.engine : storedEngineCues;
            for (CuePoint &cue : own) {
                cue.positionMs += moved;
                cue.loopEndMs += cue.isLoop ? moved : 0.0;
            }
            replaceCues(id, own, "engine_cues");
        }

        // Playlist membership is authored but not conflicting: it is a
        // set, the freshest reading of it is the right one, and there is
        // no case where a stale membership is worth keeping over a
        // current one. Only replaced when the incoming reading has any,
        // so a catalog that does not report playlists cannot erase what
        // another one did.
        if (!track.playlists.empty()) {
            Stmt clear(m_db, "DELETE FROM playlists WHERE track_id = ?");
            clear.bindInt64(1, id);
            clear.run();
            Stmt insert(m_db, "INSERT INTO playlists (track_id, name, position) VALUES (?,?,?)");
            for (const auto &playlist : track.playlists) {
                insert.reset();
                insert.bindInt64(1, id);
                insert.bind(2, playlist.name);
                insert.bind(3, playlist.position);
                insert.run();
            }
        }

        summary.rowIds[i] = id;
        writtenNow.insert(id);

        if (exists) {
            // Mutually exclusive, so the four counts add up to the
            // tracks seen. A track that both took something new and kept
            // something old counts as updated: "skipped" reads as
            // "nothing of yours was replaced", and it has to stay true.
            // The cue timing corrected is a change to the row, if not an
            // authored one.
            const bool wroteSomething =
                writeCues || writeRating || writeComment || writePlayCount || writeGenre || retimedCues.has_value();
            const bool keptSomething = (cuesConflict && !writeCues) || (ratingConflict && !writeRating) ||
                (commentConflict && !writeComment) || (playCountConflict && !writePlayCount) || (genreConflict && !writeGenre);
            if (wroteSomething) {
                summary.tracksUpdated++;
            } else if (keptSomething) {
                summary.tracksSkipped++;
            } else {
                summary.tracksUnchanged++;
            }
        }
    }

    exec(m_db, "COMMIT");
    guard.committed = true;
    progress.finish();
    return summary;
}

// ---- reading --------------------------------------------------------

void MetadataStore::replaceCues(std::int64_t trackId, const std::vector<CuePoint> &cues, const std::string &table)
{
    Stmt clear(m_db, ("DELETE FROM " + table + " WHERE track_id = ?").c_str());
    clear.bindInt64(1, trackId);
    clear.run();
    Stmt insert(m_db, ("INSERT INTO " + table
                       + " (track_id, kind, hot_number, position_ms, color, comment, is_loop, loop_end_ms) "
                         "VALUES (?,?,?,?,?,?,?,?)")
                          .c_str());
    for (const auto &cue : cues) {
        insert.reset();
        insert.bindInt64(1, trackId);
        insert.bind(2, kindToText(cue.kind));
        insert.bind(3, cue.hotCueNumber);
        insert.bind(4, cue.positionMs);
        insert.bind(5, cue.color);
        insert.bind(6, cue.comment);
        insert.bind(7, cue.isLoop ? 1 : 0);
        insert.bind(8, cue.loopEndMs);
        insert.run();
    }
}

std::optional<domain::StoredDates> MetadataStore::fieldDatesFor(std::int64_t trackId)
{
    // The row's own date, as readAll() takes it, for whatever has none kept.
    const auto rowDate = [](Stmt &row, int column) {
        const std::string authored = row.columnText(column);
        return knownChangeTime(epochFromIsoTimestamp(authored.empty() ? row.columnText(column + 1) : authored));
    };
    std::optional<domain::StoredDates> dates;
    Stmt kept(m_db, "SELECT k.cues_at, k.engine_cues_at, k.rating_at, k.comment_at, k.play_count_at, t.authored_at, t.updated_at "
                    "FROM field_dates k JOIN tracks t ON t.id = k.track_id "
                    "WHERE k.track_id = ? AND k.authored_at = t.authored_at");
    kept.bindInt64(1, trackId);
    if (kept.step()) {
        const auto at = [&](int column) { return knownChangeTime(kept.columnInt64(column)); };
        dates = domain::StoredDates{at(0), at(1), at(2), at(3), at(4), rowDate(kept, 5)};
    }
    Stmt genre(m_db, "SELECT g.genre_at, t.authored_at, t.updated_at FROM genres g JOIN tracks t ON t.id = g.track_id "
                     "WHERE g.track_id = ?");
    genre.bindInt64(1, trackId);
    if (genre.step()) {
        const std::int64_t row = rowDate(genre, 1);
        const std::int64_t genreAt = knownChangeTime(genre.columnInt64(0));
        if (!dates && genreAt != row) {
            dates = domain::StoredDates::all(row);
        }
        if (dates) {
            dates->genre = genreAt;
        }
    }
    return dates;
}

std::optional<std::string> MetadataStore::storedGenreFor(std::int64_t trackId)
{
    Stmt kept(m_db, "SELECT genre FROM genres WHERE track_id = ?");
    kept.bindInt64(1, trackId);
    if (!kept.step()) {
        return std::nullopt;
    }
    return kept.columnText(0);
}

void MetadataStore::keepGenre(std::int64_t trackId, const std::string &genre, std::int64_t genreAt, const std::string &from)
{
    Stmt keep(m_db, "INSERT OR REPLACE INTO genres (track_id, genre, genre_at, genre_from) VALUES (?, ?, ?, ?)");
    keep.bindInt64(1, trackId);
    keep.bind(2, genre);
    keep.bindInt64(3, genreAt);
    keep.bind(4, from);
    keep.run();
}

domain::ValueOrigins MetadataStore::valueOriginsFor(std::int64_t trackId)
{
    Stmt kept(m_db, "SELECT k.cues_from, k.engine_cues_from, k.rating_from, k.comment_from, k.play_count_from "
                    "FROM field_sources k JOIN tracks t ON t.id = k.track_id "
                    "WHERE k.track_id = ? AND k.authored_at = t.authored_at");
    kept.bindInt64(1, trackId);
    domain::ValueOrigins origins;
    if (kept.step()) {
        origins = {kept.columnText(0), kept.columnText(1), kept.columnText(2), kept.columnText(3), kept.columnText(4)};
    }
    Stmt genre(m_db, "SELECT genre_from FROM genres WHERE track_id = ?");
    genre.bindInt64(1, trackId);
    if (genre.step()) {
        origins.genre = genre.columnText(0);
    }
    return origins;
}

std::map<std::string, domain::ValueOrigins> MetadataStore::valueOriginsBySourceId()
{
    std::map<std::string, domain::ValueOrigins> origins;
    Stmt kept(m_db, "SELECT k.track_id, k.cues_from, k.engine_cues_from, k.rating_from, k.comment_from, k.play_count_from "
                    "FROM field_sources k JOIN tracks t ON t.id = k.track_id WHERE k.authored_at = t.authored_at");
    while (kept.step()) {
        origins.emplace(std::to_string(kept.columnInt64(0)),
                        domain::ValueOrigins{kept.columnText(1), kept.columnText(2), kept.columnText(3), kept.columnText(4),
                                             kept.columnText(5)});
    }
    Stmt genres(m_db, "SELECT track_id, genre_from FROM genres WHERE genre_from <> ''");
    while (genres.step()) {
        origins[std::to_string(genres.columnInt64(0))].genre = genres.columnText(1);
    }
    return origins;
}

domain::KnownOrigins MetadataStore::knownOriginsFor(const std::string &strongId)
{
    domain::KnownOrigins origins{strongId, valueOriginsBySourceId(), {}};
    if (!strongId.empty()) {
        Stmt last(m_db, "SELECT id FROM tracks WHERE library_id = ?");
        last.bind(1, strongId);
        while (last.step()) {
            origins.lastFromThisStick.insert(std::to_string(last.columnInt64(0)));
        }
    }
    return origins;
}

void MetadataStore::keepValueOrigins(std::int64_t trackId, const std::string &authoredAt, const domain::ValueOrigins &origins)
{
    Stmt clear(m_db, "DELETE FROM field_sources WHERE track_id = ?");
    clear.bindInt64(1, trackId);
    clear.run();
    if (origins == domain::ValueOrigins{}) {
        return;
    }
    Stmt keep(m_db, "INSERT INTO field_sources (track_id, authored_at, cues_from, engine_cues_from, rating_from, "
                    "comment_from, play_count_from) VALUES (?, ?, ?, ?, ?, ?, ?)");
    keep.bindInt64(1, trackId);
    keep.bind(2, authoredAt);
    int at = 3;
    for (const std::string &from : {origins.cues, origins.engineCues, origins.rating, origins.comment, origins.playCount}) {
        keep.bind(at++, from);
    }
    keep.run();
}

void MetadataStore::replaceDatCues(std::int64_t trackId, const std::optional<std::vector<CuePoint>> &cues,
                                   const std::string &analysisFile)
{
    // A list whose file is not known is not kept: nothing could tell
    // which .DAT to compare it with.
    const bool keep = cues && !analysisFile.empty();
    replaceCues(trackId, keep ? *cues : std::vector<CuePoint>{}, "dat_cues");
    Stmt clear(m_db, "DELETE FROM dat_cue_lists WHERE track_id = ?");
    clear.bindInt64(1, trackId);
    clear.run();
    if (keep) {
        // Keyed on the cues as stored (read back, so the key is of what a
        // later read finds), which every caller has written by now.
        Stmt mark(m_db, "INSERT INTO dat_cue_lists (track_id, analysis_file, cues_key) VALUES (?, ?, ?)");
        mark.bindInt64(1, trackId);
        mark.bind(2, analysisFile);
        mark.bind(3, cueListKey(cuesFor(trackId)));
        mark.run();
    }
}

std::optional<std::vector<CuePoint>> MetadataStore::datCuesFor(std::int64_t trackId, std::string *analysisFile)
{
    Stmt kept(m_db, "SELECT analysis_file, cues_key FROM dat_cue_lists WHERE track_id = ?");
    kept.bindInt64(1, trackId);
    // A list whose cues were since replaced by a build that does not
    // keep lists is not theirs: read as none.
    if (!kept.step() || kept.columnText(1) != cueListKey(cuesFor(trackId))) {
        if (analysisFile) {
            analysisFile->clear();
        }
        return std::nullopt;
    }
    if (analysisFile) {
        *analysisFile = kept.columnText(0);
    }
    return cuesFor(trackId, "dat_cues");
}

std::vector<CuePoint> MetadataStore::cuesFor(std::int64_t trackId, const std::string &table)
{
    std::vector<CuePoint> cues;
    Stmt stmt(m_db,
              ("SELECT kind, hot_number, position_ms, color, comment, is_loop, loop_end_ms FROM " + table
               + " WHERE track_id = ? ORDER BY position_ms")
                  .c_str());
    stmt.bindInt64(1, trackId);
    while (stmt.step()) {
        CuePoint cue;
        cue.kind = kindFromText(stmt.columnText(0));
        cue.hotCueNumber = stmt.columnInt(1);
        cue.positionMs = stmt.columnDouble(2);
        cue.color = stmt.columnText(3);
        cue.comment = stmt.columnText(4);
        cue.isLoop = stmt.columnInt(5) != 0;
        cue.loopEndMs = stmt.columnDouble(6);
        cues.push_back(std::move(cue));
    }
    return cues;
}

std::vector<CuePoint> MetadataStore::engineCuesFor(std::int64_t trackId, const std::vector<CuePoint> &cues, double bpm)
{
    // What has since come into `cues` is no longer Engine's alone.
    std::vector<CuePoint> own = cuesFor(trackId, "engine_cues");
    std::erase_if(own, [&](const CuePoint &cue) {
        return domain::everyCueIn({cue}, cues, domain::cueToleranceMsFor(bpm, bpm));
    });
    return own;
}

std::vector<PlaylistMembership> MetadataStore::playlistsFor(std::int64_t trackId)
{
    std::vector<PlaylistMembership> playlists;
    Stmt stmt(m_db, "SELECT name, position FROM playlists WHERE track_id = ? ORDER BY name");
    stmt.bindInt64(1, trackId);
    while (stmt.step()) {
        PlaylistMembership membership;
        membership.name = stmt.columnText(0);
        membership.position = stmt.columnInt(1);
        playlists.push_back(std::move(membership));
    }
    return playlists;
}

int MetadataStore::removeTracks(const std::vector<std::int64_t> &trackIds)
{
    if (trackIds.empty()) {
        return 0;
    }
    exec(m_db, "BEGIN IMMEDIATE");
    struct RollbackGuard
    {
        sqlite3 *db;
        bool committed = false;
        ~RollbackGuard()
        {
            if (!committed) {
                sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
            }
        }
    } guard{m_db};

    int removed = 0;
    for (const std::int64_t id : trackIds) {
        // The cues and playlist rows go with it: both reference
        // tracks(id) ON DELETE CASCADE, and PRAGMA foreign_keys is on
        // for every connection this store opens, so one statement is
        // genuinely enough. Deleting the track row alone with the
        // pragma off would leave cues nothing owns.
        Stmt remove(m_db, "DELETE FROM tracks WHERE id = ?");
        remove.bindInt64(1, id);
        remove.run();
        removed += sqlite3_changes(m_db);
    }
    exec(m_db, "COMMIT");
    guard.committed = true;
    return removed;
}

std::map<std::int64_t, std::string> MetadataStore::stickLabelsByTrackId()
{
    std::map<std::int64_t, std::string> labels;
    Stmt stmt(m_db, "SELECT id, stick_label FROM tracks WHERE stick_label <> ''");
    while (stmt.step()) {
        labels.emplace(stmt.columnInt64(0), stmt.columnText(1));
    }
    return labels;
}

std::map<std::int64_t, MetadataStore::StickSource> MetadataStore::stickSourcesByTrackId()
{
    std::map<std::int64_t, StickSource> sources;
    Stmt stmt(m_db,
              "SELECT id, coalesce(library_id, ''), coalesce(stick_label, '') FROM tracks "
              "WHERE coalesce(library_id, '') <> '' OR coalesce(stick_label, '') <> ''");
    while (stmt.step()) {
        sources.emplace(stmt.columnInt64(0), StickSource{stmt.columnText(1), stmt.columnText(2)});
    }
    return sources;
}

// ---- beat grids and waveforms (#149) --------------------------------

fs::path MetadataStore::analysisDir() const
{
    return m_databasePath.parent_path() / "analysis";
}

namespace
{

// A part bigger than this is not one: an .EXT of an hour-long track is a
// few MB. Checked before a damaged header asks for gigabytes.
constexpr std::size_t MaxPartBytes = AnalysisPartLimit;

bool isSha(const std::string &sha)
{
    return sha.size() == 64
           && std::all_of(sha.begin(), sha.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

// A part's file: <sha>.z in a folder named by the sha's first two digits,
// holding the part's length in bytes on the first line and then the bytes
// deflated (zlib). Named by the SHA-256 of the bytes as they were, so a
// part read back is checked against its own name. Throws on a name that is
// not a sha: it goes into a path. Every file call on a part, and on the
// temporary it is written under, goes through longPathSafe(): the
// temporary's name runs past MAX_PATH under a Windows profile folder even
// where the part's does not.
fs::path analysisPartPath(const fs::path &dir, const std::string &sha)
{
    if (!isSha(sha)) {
        throw std::runtime_error(std::string(Context) + ": \"" + sha + "\" does not name an analysis part");
    }
    return dir / pathFromUtf8(sha.substr(0, 2)) / pathFromUtf8(sha + ".z");
}

// The part's bytes, checked against its name; nullopt with *why where it
// is not there or does not read back whole.
std::optional<std::string> readAnalysisPart(const fs::path &dir, const std::string &sha, std::string *why)
{
    if (!isSha(sha)) {
        *why = "a part named \"" + sha + "\", which is no sha";
        return std::nullopt;
    }
    const fs::path path = analysisPartPath(dir, sha);
    std::error_code ec;
    if (!fs::exists(infrastructure::longPathSafe(path), ec)) {
        *why = "part " + sha + " is missing";
        return std::nullopt;
    }
    const std::string file = readWholeFile(path);
    const std::size_t newline = file.find('\n');
    if (newline == std::string::npos || newline == 0 || newline > 9) {
        *why = "part " + sha + " has no length it could hold";
        return std::nullopt;
    }
    std::size_t size = 0;
    for (std::size_t i = 0; i < newline; ++i) {
        if (file[i] < '0' || file[i] > '9') {
            *why = "part " + sha + " has no length it could hold";
            return std::nullopt;
        }
        size = size * 10 + static_cast<std::size_t>(file[i] - '0');
    }
    if (size > MaxPartBytes) {
        *why = "part " + sha + " says it is " + std::to_string(size) + " bytes, more than any part is";
        return std::nullopt;
    }
    std::string bytes;
    try {
        bytes = size == 0 ? std::string() : compression::decompress(file.substr(newline + 1), size);
    } catch (const std::exception &e) {
        *why = "part " + sha + " cannot be inflated (" + e.what() + ")";
        return std::nullopt;
    }
    if (bytes.size() != size || hashing::toHex(hashing::Sha256::of(bytes)) != sha) {
        *why = "part " + sha + " does not read back as its name says";
        return std::nullopt;
    }
    return bytes;
}

// Makes the file's bytes durable where the filesystem as a whole cannot be
// flushed (Windows).
bool syncFile(const fs::path &path)
{
#if defined(_WIN32)
    const int fd = ::_wopen(path.wstring().c_str(), _O_RDWR | _O_BINARY);
    if (fd < 0) {
        return false;
    }
    const bool ok = ::_commit(fd) == 0;
    ::_close(fd);
    return ok;
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    const bool ok = ::fsync(fd) == 0;
    ::close(fd);
    return ok;
#endif
}

// The part name of Engine's columns.
constexpr const char *EnginePart = "engine";
// What the kept Engine analysis format asks of an entry it holds, which
// says nothing here: the store keeps the columns, not a stick's entry.
constexpr const char *EnginePartKey = "metadata-store";

// The analysis's parts as named bytes, in a fixed order.
std::vector<std::pair<std::string, std::string>> partsOf(const BackedUpAnalysis &analysis)
{
    std::vector<std::pair<std::string, std::string>> parts;
    for (const auto &[extension, bytes] : analysis.anlzFiles) {
        parts.emplace_back(extension, bytes);
    }
    if (analysis.engineColumns) {
        application::KeptEngineAnalysis entry;
        entry.pathKey = EnginePartKey;
        entry.original = *analysis.engineColumns;
        // The row's place for its overview file is the row's, not the
        // analysis's: kept, the same analysis of another row would be a
        // record of its own.
        entry.original.overviewFileRelativePath.clear();
        parts.emplace_back(EnginePart, serializeKeptEngineAnalysis(entry));
    }
    return parts;
}

// The parts left out of a record on purpose, as the table keeps them:
// "EXT,2EX".
std::string partsNotKeptText(const BackedUpAnalysis &analysis)
{
    std::string text;
    for (const std::string &part : analysis.partsNotKept) {
        text += (text.empty() ? "" : ",") + part;
    }
    return text;
}

std::vector<std::string> partsNotKeptOf(const std::string &text)
{
    std::vector<std::string> parts;
    std::size_t at = 0;
    while (at < text.size()) {
        const std::size_t comma = text.find(',', at);
        const std::size_t end = comma == std::string::npos ? text.size() : comma;
        if (end > at) {
            parts.push_back(text.substr(at, end - at));
        }
        at = end + 1;
    }
    return parts;
}

std::string contentShaOf(const std::vector<std::pair<std::string, std::string>> &named,
                         const BackedUpAnalysis &analysis)
{
    std::string identity;
    for (const auto &[name, sha] : named) {
        identity += name + "=" + sha + "\n";
    }
    identity += "tempo=" + (analysis.rowTempo ? std::to_string(*analysis.rowTempo) : std::string("-")) + "\n";
    identity += std::string("rekordboxTimeline=") + (analysis.engineOnRekordboxTimeline ? "1" : "0");
    if (!analysis.partsNotKept.empty()) {
        identity += "\nnotKept=" + partsNotKeptText(analysis);
    }
    return hashing::toHex(hashing::Sha256::of(identity));
}

// An Engine blob's content: what its zlib stream (after a four-byte
// big-endian length) holds, so one written anew by another zlib is the same
// analysis. Bytes that are no such blob count as they are.
std::string unpackedEngineBlob(const std::string &bytes)
{
    constexpr std::size_t Limit = std::size_t(16) << 20;
    if (bytes.size() <= 4) {
        return bytes;
    }
    std::size_t size = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        size = size << 8 | static_cast<unsigned char>(bytes[i]);
    }
    if (size == 0 || size > Limit) {
        return bytes;
    }
    try {
        std::string content = compression::decompress(bytes.substr(4), size);
        return content.size() == size ? content : bytes;
    } catch (const std::exception &) {
        return bytes;
    }
}

// What an analysis is, without the DJ's own work beside it and without
// what a poorer copy of it may lack: two records of one are the same
// analysis to the history (DifferentAnalysesKeptBesideTheFirst). Of a set,
// the .DAT's sections but the cue lists and the audio file's path (PPTH);
// the .EXT and .2EX come from the same analysis. Of an Engine row, the beat
// data, the track data, the overview column and the timeline the beats are
// on (#50), not the bpm, key and lock the DJ sets, nor the overview file.
// Nor bpmAnalyzed, as the writer's analysisColumnParts(): a Denon player
// writes its grid's first stretch tempo over it when it loads the track
// (#242). An Engine one starts with EngineAnalysisShaPrefix, which those
// worked out with bpmAnalyzed have not. A file that does not parse counts
// whole.
constexpr const char *EngineAnalysisShaPrefix = "engine 2 ";

std::string analysisShaOf(const BackedUpAnalysis &analysis)
{
    constexpr std::uint32_t Ppth = 0x50505448;  // "PPTH"
    BackedUpAnalysis bare;
    bare.engineOnRekordboxTimeline = analysis.engineOnRekordboxTimeline;
    for (const auto &[extension, bytes] : analysis.anlzFiles) {
        if (extension != "DAT" && analysis.anlzFiles.count("DAT")) {
            continue;
        }
        std::string &left = bare.anlzFiles[extension];
        try {
            for (const auto &section : rekordbox::AnlzFile::fromBytes(bytes, extension).sections) {
                if (section.fourcc != Ppth && !rekordbox::isCueListSection(section.fourcc)) {
                    left += section.rawBytes;
                }
            }
        } catch (const std::exception &) {
            left = bytes;
        }
    }
    if (analysis.engineColumns) {
        bare.engineColumns.emplace();
        bare.engineColumns->beatData = analysis.engineColumns->beatData;
        bare.engineColumns->trackData = analysis.engineColumns->trackData;
        bare.engineColumns->overviewWaveFormData = analysis.engineColumns->overviewWaveFormData;
        for (auto *blob : {&bare.engineColumns->beatData, &bare.engineColumns->trackData,
                           &bare.engineColumns->overviewWaveFormData}) {
            blob->bytes = unpackedEngineBlob(blob->bytes);
        }
    }
    std::vector<std::pair<std::string, std::string>> named;
    for (const auto &[name, bytes] : partsOf(bare)) {
        named.emplace_back(name, hashing::toHex(hashing::Sha256::of(bytes)));
    }
    const std::string sha = contentShaOf(named, bare);
    return analysis.engineColumns ? EngineAnalysisShaPrefix + sha : sha;
}

// What a record holds of its analysis, as the table keeps it: "2EX,DAT,EXT",
// "engine,overview".
std::string partsHeldText(const BackedUpAnalysis &analysis)
{
    std::string text;
    for (const auto &[extension, bytes] : analysis.anlzFiles) {
        text += (text.empty() ? "" : ",") + extension;
    }
    if (analysis.engineColumns) {
        text += std::string(text.empty() ? "" : ",") + EnginePart
                + (analysis.engineColumns->overviewFile ? ",overview" : "");
    }
    return text;
}

// The record `id` read back, its parts checked.
MetadataStore::AnalysisLookup lookupRecord(sqlite3 *db, const fs::path &dir, std::int64_t id,
                                           const std::string &library, Stmt &row)
{
    using Status = MetadataStore::AnalysisLookup::Status;
    MetadataStore::AnalysisLookup lookup;
    lookup.recordId = id;
    lookup.analysis.library = library;
    lookup.analysis.audioBytes = static_cast<std::uint64_t>(row.columnInt64(1));
    if (!row.columnIsNull(2)) {
        lookup.analysis.rowTempo = row.columnInt64(2);
    }
    lookup.analysis.engineOnRekordboxTimeline = row.columnInt(3) != 0;
    lookup.analysis.partsNotKept = partsNotKeptOf(row.columnText(4));
    lookup.analysis.stickFile = row.columnText(5);
    lookup.analysis.stick = row.columnText(7);
    lookup.analysis.stickLabel = row.columnText(8);
    if (!row.columnIsNull(6)) {
        lookup.analysis.seabassGrid = row.columnInt(6) != 0;
    }
    const auto damaged = [&](const std::string &why) {
        lookup.status = Status::Damaged;
        lookup.error = why;
        return lookup;
    };
    Stmt parts(db, "SELECT name, sha FROM analysis_parts WHERE analysis_id = ? ORDER BY name");
    parts.bindInt64(1, id);
    bool any = false;
    while (parts.step()) {
        any = true;
        const std::string name = parts.columnText(0);
        std::string why;
        const auto bytes = readAnalysisPart(dir, parts.columnText(1), &why);
        if (!bytes) {
            return damaged(name + ": " + why);
        }
        if (name == EnginePart) {
            const auto found = parseKeptEngineAnalysis(*bytes);
            if (found.status != application::KeptEngineAnalysisLookup::Status::Found) {
                return damaged(name + ": the columns kept cannot be read");
            }
            lookup.analysis.engineColumns = found.entry.original;
        } else {
            lookup.analysis.anlzFiles[name] = *bytes;
        }
    }
    if (!any) {
        return damaged("the record names no part");
    }
    lookup.status = Status::Found;
    return lookup;
}

// What the record `id` lacks and another of the same analysis has
// (MetadataStore::analysisRecord()). A record of version 1 whose analysis is
// not worked out yet has no such other.
#define SEABASS_SAME_ANALYSIS                                                                                          \
    "FROM analyses a JOIN analyses b ON b.track_id = a.track_id AND b.library = a.library "                            \
    "AND b.stick_file = a.stick_file AND b.stick = a.stick AND b.audio_bytes = a.audio_bytes "                         \
    "AND b.analysis_sha = a.analysis_sha AND b.id <> a.id "
std::vector<MetadataStore::NewestAnalysis::Part> partsOfFullerRecords(sqlite3 *db, const MetadataStore &store,
                                                                      std::int64_t id, std::set<std::string> held)
{
    std::vector<MetadataStore::NewestAnalysis::Part> found;
    if (held.count(EnginePart) || (held.count("EXT") && held.count("2EX"))) {
        return found;
    }
    Stmt parts(db, "SELECT p.name, p.sha, p.file_bytes " SEABASS_SAME_ANALYSIS
                   "JOIN analysis_parts p ON p.analysis_id = b.id WHERE a.id = ? AND a.analysis_sha <> '' "
                   "ORDER BY b.seen_order DESC");
    parts.bindInt64(1, id);
    while (parts.step()) {
        const MetadataStore::NewestAnalysis::Part part{parts.columnText(0), parts.columnText(1),
                                                       static_cast<std::uint64_t>(parts.columnInt64(2))};
        MetadataStore::NewestAnalysis alone;
        alone.parts = {part};
        if (!held.count(part.name) && store.partsOnDisk(alone)) {
            held.insert(part.name);
            found.push_back(part);
        }
    }
    return found;
}
// The same for Engine's overview file, which is inside the one part: the
// record that has it, or 0.
std::int64_t recordWithOverview(sqlite3 *db, std::int64_t id)
{
    Stmt fuller(db, "SELECT b.id " SEABASS_SAME_ANALYSIS
                    "WHERE a.id = ? AND a.analysis_sha <> '' AND a.parts_held = 'engine' "
                    "AND b.parts_held = 'engine,overview' ORDER BY b.seen_order DESC LIMIT 1");
    fuller.bindInt64(1, id);
    return fuller.step() ? fuller.columnInt64(0) : 0;
}
#undef SEABASS_SAME_ANALYSIS

// The columns lookupRecord() reads, in its order.
const std::string AnalysisColumns =
    "id, audio_bytes, row_tempo, engine_rekordbox_timeline, parts_not_kept, stick_file, seabass_grid, stick, "
    "stick_label";

// Cuts one stick's history of one file's analyses in one library to what
// DifferentAnalysesKeptBesideTheFirst says. Kept: the first record ever;
// and of the first analysis, the newest one and the other ones that get a
// place, the newest record each, with the fullest one beside it where the
// newest lacks a part an older one has. Inside the caller's write
// transaction; the parts only a dropped record named are left to the sweep.
void cutAnalysisHistory(sqlite3 *db, const fs::path &dir, std::int64_t trackId, const std::string &library,
                        const std::string &stickFile, const std::string &stick)
{
    struct Record
    {
        std::int64_t id = 0;
        std::set<std::string> held;
        bool unreadable = false;  // worked out again in this cut and could not be read
    };
    struct Analysis
    {
        std::string key;  // analysis_sha and the audio size
        std::vector<Record> records;  // newest first
        bool seabassGrid = false;
        bool unreadable = true;  // only records that could not be read
    };
    struct Row
    {
        Record record;
        std::string sha;
        std::string audio;
        bool seabassGrid = false;
        bool unreadable = false;  // worked out again and could not be read
        std::string olderSha;     // the sha it had, where it could not be read
    };
    std::vector<Row> rows;  // newest first
    std::vector<Analysis> analyses;  // the one seen last first
    std::int64_t firstId = 0;
    std::vector<std::tuple<std::int64_t, std::string, std::string>> workedOut;  // id, analysis_sha, parts_held
    std::map<std::string, std::string> olderToNow;  // an older sha, the one a readable record of it has now
    {
        Stmt count(db, "SELECT COUNT(*) FROM analyses WHERE track_id = ? AND library = ? AND stick_file = ? "
                       "AND stick = ?");
        count.bindInt64(1, trackId);
        count.bind(2, library);
        count.bind(3, stickFile);
        count.bind(4, stick);
        // One record is the first; two are the first and the newest, and
        // both stay. Two are still worked out and marked: an Engine record
        // whose analysis was worked out before #242 matches no record this
        // build keeps.
        if (!count.step() || count.columnInt(0) <= 1) {
            return;
        }
        const std::string sql = "SELECT " + AnalysisColumns
                                + ", analysis_sha, content_sha, parts_held FROM analyses WHERE track_id = ? "
                                  "AND library = ? AND stick_file = ? AND stick = ? ORDER BY seen_order DESC";
        Stmt all(db, sql.c_str());
        all.bindInt64(1, trackId);
        all.bind(2, library);
        all.bind(3, stickFile);
        all.bind(4, stick);
        while (all.step()) {
            Row row;
            const std::int64_t id = all.columnInt64(0);
            std::string sha = all.columnText(9);
            std::string held = all.columnText(11);
            if (sha.empty() || (library == AnalysisLibraryEngine && !sha.starts_with(EngineAnalysisShaPrefix))) {
                // A record of the tables' version 1, or an Engine one worked
                // out with bpmAnalyzed (before #242), which would split one
                // analysis in two. One that cannot be read keeps the sha it
                // had, which the readable records of it are mapped from
                // below; one with none is told by its content.
                const auto lookup = lookupRecord(db, dir, id, library, all);
                if (lookup.status == MetadataStore::AnalysisLookup::Status::Found) {
                    const std::string older = sha;
                    sha = analysisShaOf(lookup.analysis);
                    held = partsHeldText(lookup.analysis);
                    workedOut.emplace_back(id, sha, held);
                    if (!older.empty()) {
                        olderToNow.emplace(older, sha);
                    }
                } else {
                    row.unreadable = true;
                    row.olderSha = sha;
                    if (sha.empty()) {
                        sha = all.columnText(10);
                    }
                }
            }
            const auto parts = partsNotKeptOf(held);
            row.record = {id, {parts.begin(), parts.end()}, row.unreadable};
            row.sha = sha;
            row.audio = all.columnText(1);
            row.seabassGrid = !all.columnIsNull(6) && all.columnInt(6) != 0;
            rows.push_back(std::move(row));
            firstId = firstId == 0 ? id : std::min(firstId, id);
        }
    }
    for (Row &row : rows) {
        if (row.unreadable && !row.olderSha.empty()) {
            if (const auto now = olderToNow.find(row.olderSha); now != olderToNow.end()) {
                row.sha = now->second;
                workedOut.emplace_back(row.record.id, row.sha, std::string());
            }
        }
        const std::string key = row.sha + " " + row.audio;
        auto analysis = std::find_if(analyses.begin(), analyses.end(), [&](const Analysis &a) { return a.key == key; });
        if (analysis == analyses.end()) {
            analyses.push_back({key, {}, false, true});
            analysis = std::prev(analyses.end());
        }
        analysis->records.push_back(row.record);
        analysis->seabassGrid = analysis->seabassGrid || row.seabassGrid;
        analysis->unreadable = analysis->unreadable && row.unreadable;
    }
    // Once worked out it is stored: a part damaged later does not make it
    // another analysis. An unreadable record keeps what it holds.
    for (const auto &[id, sha, held] : workedOut) {
        Stmt store(db, held.empty() ? "UPDATE analyses SET analysis_sha = ? WHERE id = ?"
                                    : "UPDATE analyses SET analysis_sha = ?, parts_held = ? WHERE id = ?");
        store.bind(1, sha);
        if (held.empty()) {
            store.bindInt64(2, id);
        } else {
            store.bind(2, held);
            store.bindInt64(3, id);
        }
        store.run();
    }

    // Who gets a place beside the first: the newest, then the others as
    // last seen, Seabass's own grids after the rest.
    const auto isFirst = [&](const Analysis &analysis) {
        return std::any_of(analysis.records.begin(), analysis.records.end(),
                           [&](const Record &record) { return record.id == firstId; });
    };
    if (DropSeabassGridsFirst) {
        std::stable_partition(std::next(analyses.begin()), analyses.end(),
                              [](const Analysis &analysis) { return !analysis.seabassGrid; });
    }
    // An analysis none of whose records can be read goes before any other:
    // it can never be put back.
    std::stable_partition(std::next(analyses.begin()), analyses.end(),
                          [](const Analysis &analysis) { return !analysis.unreadable; });
    // Whether each part of a record reads back as stored. One that does not
    // stays through this cut, as one that could not be worked out does.
    std::map<std::int64_t, bool> readBack;
    const auto canRead = [&](const Record &record) {
        if (record.unreadable) {
            return false;
        }
        if (const auto known = readBack.find(record.id); known != readBack.end()) {
            return known->second;
        }
        Stmt parts(db, "SELECT sha FROM analysis_parts WHERE analysis_id = ?");
        parts.bindInt64(1, record.id);
        bool whole = false;
        while (parts.step()) {
            std::string why;
            whole = true;
            if (!readAnalysisPart(dir, parts.columnText(0), &why)) {
                whole = false;
                break;
            }
        }
        readBack[record.id] = whole;
        return whole;
    };
    std::set<std::int64_t> keep{firstId};
    int others = 0;
    for (const Analysis &analysis : analyses) {
        if (!isFirst(analysis) && others++ >= DifferentAnalysesKeptBesideTheFirst) {
            continue;
        }
        // The newest that can be read, its parts read back whole: one that
        // cannot is no copy of the analysis to keep in its place. Asked of
        // the parts, not of the sha, which an unreadable record takes from
        // its readable twin.
        const auto readable = std::find_if(analysis.records.begin(), analysis.records.end(),
                                           [&](const Record &record) { return canRead(record); });
        const Record &newest = readable != analysis.records.end() ? *readable : analysis.records.front();
        keep.insert(newest.id);
        const Record *fuller = nullptr;
        for (const Record &record : analysis.records) {
            const bool hasMore = !std::includes(newest.held.begin(), newest.held.end(), record.held.begin(),
                                                record.held.end());
            if (hasMore && (!fuller || record.held.size() > fuller->held.size())) {
                fuller = &record;
            }
        }
        if (fuller) {
            keep.insert(fuller->id);
        }
    }
    // A record that could not be read in this cut stays through it: one
    // failed read is no reason to take it away.
    for (const Analysis &analysis : analyses) {
        for (const Record &record : analysis.records) {
            if (record.unreadable) {
                keep.insert(record.id);
            }
        }
    }
    for (const auto &[id, whole] : readBack) {
        if (!whole) {
            keep.insert(id);
        }
    }
    for (const Analysis &analysis : analyses) {
        for (const Record &record : analysis.records) {
            if (keep.count(record.id)) {
                // Seabass's grid stays so on what is kept of it, also where
                // only a record about to go said so.
                if (analysis.seabassGrid) {
                    Stmt mark(db, "UPDATE analyses SET seabass_grid = 1 WHERE id = ?");
                    mark.bindInt64(1, record.id);
                    mark.run();
                }
                continue;
            }
            for (const char *sql :
                 {"DELETE FROM analysis_parts WHERE analysis_id = ?", "DELETE FROM analyses WHERE id = ?"}) {
                Stmt drop(db, sql);
                drop.bindInt64(1, record.id);
                drop.run();
            }
        }
    }
}

}  // namespace

struct MetadataStore::AnalysisRun::Pending
{
    std::int64_t trackId = 0;
    std::string library;
    std::vector<std::pair<std::string, std::string>> parts;  // name, sha
    std::vector<std::uint64_t> partFileBytes;                // each part file's size
    std::string contentSha;
    std::string analysisSha;
    std::string partsHeld;
    std::optional<bool> seabassGrid;
    std::uint64_t audioBytes = 0;
    std::optional<std::int64_t> rowTempo;
    bool rekordboxTimeline = false;
    std::string partsNotKept;
    std::string sourceStamp;
    std::string stickFile;
    std::string stick;
    std::string stickLabel;
};

namespace
{

int currentProcessId()
{
#if defined(_WIN32)
    return ::_getpid();
#else
    return static_cast<int>(::getpid());
#endif
}

// A write transaction that rolls back unless committed.
struct WriteTransaction
{
    sqlite3 *db;
    bool committed = false;
    explicit WriteTransaction(sqlite3 *database) : db(database) { exec(db, "BEGIN IMMEDIATE"); }
    void commit()
    {
        exec(db, "COMMIT");
        committed = true;
    }
    ~WriteTransaction()
    {
        if (!committed) {
            sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        }
    }
    WriteTransaction(const WriteTransaction &) = delete;
    WriteTransaction &operator=(const WriteTransaction &) = delete;
};

std::function<void(const fs::path &, bool)> &partHook()
{
    static std::function<void(const fs::path &, bool)> hook;
    return hook;
}

std::function<void(const fs::path &)> &folderHook()
{
    static std::function<void(const fs::path &)> hook;
    return hook;
}

bool partNamed(sqlite3 *db, const std::string &sha)
{
    Stmt named(db, "SELECT 1 FROM analysis_parts WHERE sha = ? LIMIT 1");
    named.bind(1, sha);
    return named.step();
}

}  // namespace

MetadataStore::AnalysisRun::AnalysisRun(MetadataStore &store) : m_store(store) {}

void MetadataStore::AnalysisRun::setPartHookForTests(std::function<void(const fs::path &, bool)> hook)
{
    partHook() = std::move(hook);
}

void MetadataStore::AnalysisRun::setFolderHookForTests(std::function<void(const fs::path &)> hook)
{
    folderHook() = std::move(hook);
}

std::size_t MetadataStore::AnalysisRun::pending() const
{
    return m_pending.size();
}

MetadataStore::AnalysisRun::~AnalysisRun()
{
    if (!m_committed) {
        try {
            dropUnnamedParts();
        } catch (...) {
            // The sweep takes them later.
        }
    }
}

void MetadataStore::AnalysisRun::dropUnnamedParts()
{
    if (m_written.empty()) {
        return;
    }
    // The sweep's rule: inside a write transaction, only a part no record
    // names, and only one no other run has touched since this one wrote it
    // (another run that found it there and will name it touched it).
    WriteTransaction transaction(m_store.m_db);
    for (std::size_t i = 0; i < m_written.size(); ++i) {
        if (partNamed(m_store.m_db, m_writtenShas[i])) {
            continue;
        }
        std::error_code ec;
        const auto time = infrastructure::lastWriteTime(infrastructure::longPathSafe(m_written[i]), ec);
        if (ec || time != m_writtenTimes[i]) {
            continue;
        }
        fs::remove(infrastructure::longPathSafe(m_written[i]), ec);
    }
    transaction.commit();
    m_written.clear();
    m_writtenShas.clear();
    m_writtenTimes.clear();
}

// Writes a part's file into place and answers the time it was given; throws
// where it cannot, with nothing of it left behind.
fs::file_time_type MetadataStore::AnalysisRun::writePart(const fs::path &path, const std::string &file)
{
    static std::atomic<std::uint64_t> serial{0};
    const fs::path folder = path.parent_path();
    const fs::path safeFolder = infrastructure::longPathSafe(folder);
    const fs::path safePath = infrastructure::longPathSafe(path);
    for (bool again = false;; again = true) {
        std::error_code ec;
        if (!m_folders.contains(folder)) {
            if (folderHook()) {
                folderHook()(folder);
            }
            fs::create_directories(safeFolder, ec);
            if (!ec) {
                m_folders.insert(folder);
            }
        }
        // Whether to make the folder and write once more: it was there and
        // is gone, taken away while the run went on.
        const auto folderGone = [&] {
            std::error_code goneEc;
            if (again || fs::exists(safeFolder, goneEc) || goneEc) {
                return false;
            }
            m_folders.erase(folder);
            return true;
        };
        // Written under a name of its own (this process, this run), then
        // renamed: two runs writing the same part never write one file.
        fs::path temporary = path;
        temporary += ".tmp-" + std::to_string(currentProcessId()) + "-"
                     + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-"
                     + std::to_string(serial++);
        const fs::path safeTemporary = infrastructure::longPathSafe(temporary);
        {
            std::ofstream out(safeTemporary, std::ios::binary | std::ios::trunc);
            out.write(file.data(), static_cast<std::streamsize>(file.size()));
            out.close();
            if (!out) {
                fs::remove(safeTemporary, ec);
                if (folderGone()) {
                    continue;
                }
                throw std::runtime_error(std::string(Context) + ": cannot write " + pathToUtf8(temporary));
            }
        }
        // Given the clock's time, and that time read back, before the
        // rename: the file's own is the kernel's last tick, the same for
        // two runs writing one part at one moment, and once the part is in
        // place another run may touch it. Either would be taken for this
        // run's own by dropUnnamedParts().
        infrastructure::setLastWriteTime(safeTemporary, fs::file_time_type::clock::now(), ec);
        const auto writtenTime = infrastructure::lastWriteTime(safeTemporary, ec);
        if (partHook()) {
            partHook()(path, false);
        }
        // Replaces a damaged part there: std::filesystem::rename() does on
        // every system (MoveFileExW with MOVEFILE_REPLACE_EXISTING on
        // Windows).
        fs::rename(safeTemporary, safePath, ec);
        if (ec) {
            std::error_code removeEc;
            fs::remove(safeTemporary, removeEc);
            if (folderGone()) {
                continue;
            }
            throw std::runtime_error(std::string(Context) + ": cannot write " + pathToUtf8(path) + ": "
                                     + ec.message());
        }
        if (partHook()) {
            partHook()(path, true);
        }
        return writtenTime;
    }
}

void MetadataStore::AnalysisRun::add(std::int64_t trackId, const BackedUpAnalysis &analysis,
                                     const std::string &sourceStamp)
{
    // Before any part is written: a newer Seabass's store gets none (its
    // tables may not even be where this build would clear them up).
    if (m_store.analysisTablesFromNewerBuild()) {
        throw std::runtime_error(MetadataStore::NewerAnalysisTables);
    }
    if (analysis.library.empty()) {
        throw std::runtime_error(std::string(Context) + ": an analysis of no library");
    }
    const fs::path dir = m_store.analysisDir();
    Pending pending;
    pending.trackId = trackId;
    pending.library = analysis.library;
    pending.audioBytes = analysis.audioBytes;
    pending.rowTempo = analysis.rowTempo;
    pending.seabassGrid = analysis.seabassGrid;
    pending.rekordboxTimeline = analysis.engineOnRekordboxTimeline;
    pending.partsNotKept = partsNotKeptText(analysis);
    pending.sourceStamp = sourceStamp;
    // Compared by normalizedPathKey, so another spelling of one file (its
    // case, its accents' form) does not split its history.
    pending.stick = analysis.stick;
    pending.stickLabel = analysis.stickLabel;
    pending.stickFile = analysis.stickFile.empty() ? std::string() : application::normalizedPathKey(analysis.stickFile);
    const auto parts = partsOf(analysis);
    for (const auto &[name, bytes] : parts) {
        // Refused by the readers already (AnalysisPartLimit): one kept
        // would always read back Damaged.
        if (bytes.size() > MaxPartBytes) {
            throw std::runtime_error(std::string(Context) + ": the " + analysis.library + " analysis's " + name
                                     + " is " + std::to_string(bytes.size()) + " bytes, more than a part may be");
        }
    }
    for (const auto &[name, bytes] : parts) {
        const std::string sha = hashing::toHex(hashing::Sha256::of(bytes));
        pending.parts.emplace_back(name, sha);
        if (const auto checked = m_checked.find(sha); checked != m_checked.end()) {
            pending.partFileBytes.push_back(checked->second);
            continue;
        }
        const fs::path path = analysisPartPath(dir, sha);
        std::error_code ec;
        const fs::path safePath = infrastructure::longPathSafe(path);
        const bool there = fs::exists(safePath, ec);
        std::string why;
        // A part already there is trusted only once it reads back as its
        // name says: a record naming a damaged one would be damaged too.
        // Touched, so that a sweep running now (here or in another
        // process) takes it for one in use.
        if (there && readAnalysisPart(dir, sha, &why)) {
            infrastructure::setLastWriteTime(safePath, fs::file_time_type::clock::now(), ec);
            const auto size = fs::file_size(safePath, ec);
            m_checked[sha] = ec ? 0 : static_cast<std::uint64_t>(size);
            pending.partFileBytes.push_back(m_checked[sha]);
            continue;
        }
        const std::string file = std::to_string(bytes.size()) + "\n" + compression::compress(bytes);
        const auto writtenTime = writePart(path, file);
        m_written.push_back(path);
        m_writtenShas.push_back(sha);
        m_writtenTimes.push_back(writtenTime);
        m_checked[sha] = file.size();
        pending.partFileBytes.push_back(file.size());
        m_intake.filesAdded++;
        m_intake.bytesAdded += file.size();
        m_intake.filesRepaired += there ? 1 : 0;
    }
    if (pending.parts.empty()) {
        return;
    }
    pending.contentSha = contentShaOf(pending.parts, analysis);
    pending.analysisSha = analysisShaOf(analysis);
    pending.partsHeld = partsHeldText(analysis);
    m_pending.push_back(std::move(pending));
}

MetadataStore::AnalysisIntake MetadataStore::AnalysisRun::commit()
{
    if (m_store.analysisTablesFromNewerBuild()) {
        throw std::runtime_error(MetadataStore::NewerAnalysisTables);
    }
    sqlite3 *db = m_store.m_db;
    const fs::path dir = m_store.analysisDir();
    try {
        // Every part durable before a record names it: one flush of the
        // filesystem, or one per file where there is no such call.
        if (!m_written.empty() && !flushFilesystemOf(pathToUtf8(dir))) {
            std::set<fs::path> dirs;
            for (const fs::path &path : m_written) {
                if (!syncFile(infrastructure::longPathSafe(path))) {
                    throw std::runtime_error(std::string(Context) + ": cannot make " + pathToUtf8(path) + " durable");
                }
                dirs.insert(path.parent_path());
            }
            for (const fs::path &d : dirs) {
                fsyncDirectoryContaining(pathToUtf8(d / "x"));
            }
        }
        WriteTransaction transaction(db);
        const std::string now = isoTimestampUtc();
        std::int64_t order = 1;
        {
            Stmt next(db, "SELECT COALESCE(MAX(seen_order), 0) + 1 FROM analyses");
            if (next.step()) {
                order = next.columnInt64(0);
            }
        }
        const auto leaveOut = [&](const Pending &p, const std::string &why) {
            m_intake.recordsLeftOut++;
            m_intake.leftOut.push_back(p.library + " analysis of stored track " + std::to_string(p.trackId) + ": "
                                       + why);
        };
        for (const Pending &p : m_pending) {
            {
                Stmt row(db, "SELECT 1 FROM tracks WHERE id = ?");
                row.bindInt64(1, p.trackId);
                if (!row.step()) {
                    // Taken out of the store since the run read it: the rest
                    // of the run is still worth keeping.
                    leaveOut(p, "the track is not in the backup any more");
                    continue;
                }
            }
            // Inside the transaction a sweep takes its parts in: a part it
            // took between the read and here is gone now, and a record
            // naming it would be damaged from the start. Left out; the next
            // run reads the track again.
            std::string missing;
            for (const auto &[name, sha] : p.parts) {
                std::error_code ec;
                if (!fs::exists(infrastructure::longPathSafe(analysisPartPath(dir, sha)), ec)) {
                    missing = name;
                    break;
                }
            }
            if (!missing.empty()) {
                leaveOut(p, "its " + missing + " was taken away by another run's sweep");
                continue;
            }
            // Once known to be Seabass's, the same grid stays so, whatever
            // became of the stick's ledger: from any stick's record of it.
            std::optional<bool> seabassGrid = p.seabassGrid;
            if (seabassGrid != true) {
                Stmt marked(db, "SELECT 1 FROM analyses WHERE track_id = ? AND library = ? AND stick_file = ? AND "
                                "analysis_sha = ? AND seabass_grid = 1 LIMIT 1");
                marked.bindInt64(1, p.trackId);
                marked.bind(2, p.library);
                marked.bind(3, p.stickFile);
                marked.bind(4, p.analysisSha);
                if (marked.step()) {
                    seabassGrid = true;
                }
            }
            std::int64_t newestId = 0;
            {
                Stmt newest(db, "SELECT id FROM analyses WHERE track_id = ? AND library = ? AND stick_file = ? "
                                "AND stick = ? ORDER BY seen_order DESC LIMIT 1");
                newest.bindInt64(1, p.trackId);
                newest.bind(2, p.library);
                newest.bind(3, p.stickFile);
                newest.bind(4, p.stick);
                if (newest.step()) {
                    newestId = newest.columnInt64(0);
                }
            }
            // The record this is, among the stick's records of the same file:
            // the same content for the same audio; else
            // one kept while the audio's size was not known, which takes it
            // now; else, with no size known now, the newest of the same
            // content.
            std::int64_t sameId = 0;
            std::uint64_t sameBytes = 0;
            {
                Stmt same(db, "SELECT id, audio_bytes FROM analyses WHERE track_id = ? AND library = ? "
                              "AND stick_file = ? AND content_sha = ? AND stick = ? ORDER BY (audio_bytes = ?) DESC, "
                              "(audio_bytes = 0) DESC, seen_order DESC");
                same.bindInt64(1, p.trackId);
                same.bind(2, p.library);
                same.bind(3, p.stickFile);
                same.bind(4, p.contentSha);
                same.bind(5, p.stick);
                same.bindInt64(6, static_cast<sqlite3_int64>(p.audioBytes));
                while (same.step()) {
                    const auto bytes = static_cast<std::uint64_t>(same.columnInt64(1));
                    if (bytes == p.audioBytes || bytes == 0 || p.audioBytes == 0) {
                        sameId = same.columnInt64(0);
                        sameBytes = bytes;
                        break;
                    }
                }
            }
            if (sameId != 0) {
                Stmt seen(db, "UPDATE analyses SET last_seen = ?, source_stamp = ?, audio_bytes = ?, "
                              "seen_order = CASE WHEN id = ? THEN seen_order ELSE ? END, "
                              "seabass_grid = COALESCE(?, seabass_grid), "
                              "analysis_sha = ?, parts_held = ?, stick_label = ? WHERE id = ?");
                seen.bind(1, now);
                seen.bind(2, p.sourceStamp);
                seen.bindInt64(3, static_cast<sqlite3_int64>(p.audioBytes != 0 ? p.audioBytes : sameBytes));
                seen.bindInt64(4, newestId);
                seen.bindInt64(5, order++);
                if (seabassGrid) {
                    seen.bind(6, *seabassGrid ? 1 : 0);
                } else {
                    seen.bindNull(6);
                }
                seen.bind(7, p.analysisSha);
                seen.bind(8, p.partsHeld);
                seen.bind(9, p.stickLabel);
                seen.bindInt64(10, sameId);
                seen.run();
                // A part rewritten since (it read back damaged) has the size
                // it has now.
                for (std::size_t i = 0; i < p.parts.size(); ++i) {
                    Stmt size(db, "UPDATE analysis_parts SET file_bytes = ? WHERE analysis_id = ? AND name = ?");
                    size.bindInt64(1, static_cast<sqlite3_int64>(p.partFileBytes[i]));
                    size.bindInt64(2, sameId);
                    size.bind(3, p.parts[i].first);
                    size.run();
                }
                cutAnalysisHistory(db, dir, p.trackId, p.library, p.stickFile, p.stick);
                continue;
            }
            Stmt insert(db, "INSERT INTO analyses (track_id, library, content_sha, audio_bytes, row_tempo, "
                            "engine_rekordbox_timeline, source_stamp, parts_not_kept, first_seen, last_seen, "
                            "seen_order, stick_file, seabass_grid, analysis_sha, parts_held, stick, "
                            "stick_label) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
            insert.bindInt64(1, p.trackId);
            insert.bind(2, p.library);
            insert.bind(3, p.contentSha);
            insert.bindInt64(4, static_cast<sqlite3_int64>(p.audioBytes));
            if (p.rowTempo) {
                insert.bindInt64(5, *p.rowTempo);
            } else {
                insert.bindNull(5);
            }
            insert.bind(6, p.rekordboxTimeline ? 1 : 0);
            insert.bind(7, p.sourceStamp);
            insert.bind(8, p.partsNotKept);
            insert.bind(9, now);
            insert.bind(10, now);
            insert.bindInt64(11, order++);
            insert.bind(12, p.stickFile);
            if (seabassGrid) {
                insert.bind(13, *seabassGrid ? 1 : 0);
            } else {
                insert.bindNull(13);
            }
            insert.bind(14, p.analysisSha);
            insert.bind(15, p.partsHeld);
            insert.bind(16, p.stick);
            insert.bind(17, p.stickLabel);
            insert.run();
            const std::int64_t id = sqlite3_last_insert_rowid(db);
            for (std::size_t i = 0; i < p.parts.size(); ++i) {
                Stmt part(db, "INSERT INTO analysis_parts (analysis_id, name, sha, file_bytes) VALUES (?, ?, ?, ?)");
                part.bindInt64(1, id);
                part.bind(2, p.parts[i].first);
                part.bind(3, p.parts[i].second);
                part.bindInt64(4, static_cast<sqlite3_int64>(p.partFileBytes[i]));
                part.run();
            }
            m_intake.added = true;
            m_intake.recordsAdded++;
            cutAnalysisHistory(db, dir, p.trackId, p.library, p.stickFile, p.stick);
        }
        transaction.commit();
    } catch (...) {
        try {
            dropUnnamedParts();
        } catch (...) {
            // The sweep takes them later.
        }
        m_pending.clear();
        m_committed = true;
        throw;
    }
    m_committed = true;
    m_pending.clear();
    // Parts written for a record left out are named by none: dropped now
    // by the same rule, or by a later sweep.
    try {
        dropUnnamedParts();
    } catch (...) {
    }
    return m_intake;
}

MetadataStore::AnalysisIntake MetadataStore::storeAnalysis(std::int64_t trackId, const BackedUpAnalysis &analysis,
                                                           const std::string &sourceStamp)
{
    AnalysisRun run(*this);
    run.add(trackId, analysis, sourceStamp);
    return run.commit();
}

std::uint64_t MetadataStore::analysisBytesOnDisk() const
{
    std::error_code ec;
    if (!fs::exists(analysisDir(), ec)) {
        return 0;
    }
    return static_cast<std::uint64_t>(infrastructure::directoryTreeSizeBytes(analysisDir()));
}

MetadataStore::AnalysisRecord MetadataStore::analysisRecordFor(std::int64_t trackId, const std::string &library,
                                                               const std::string &stickFile, std::uint64_t audioBytes,
                                                               const StickFilePresent &present,
                                                               const AnalysisFrom &from)
{
    if (!from.only && !from.stick.empty()) {
        // This stick's own first; another's only where it has none, or none
        // for this audio.
        const AnalysisRecord own =
            analysisRecordFor(trackId, library, stickFile, audioBytes, present, {{}, from.stick});
        const auto fits = [&](const AnalysisRecord &record) {
            return record.status == AnalysisLookup::Status::Found
                   && (audioBytes == 0 || record.facts.audioBytes == audioBytes);
        };
        if (fits(own)) {
            return own;
        }
        const AnalysisRecord any = analysisRecordFor(trackId, library, stickFile, audioBytes, present);
        return fits(any) || own.status == AnalysisLookup::Status::None ? any : own;
    }
    AnalysisRecord record;
    if (m_analysisTablesNewer) {
        record.status = AnalysisLookup::Status::Unavailable;
        record.error = NewerAnalysisTables;
        return record;
    }
    const std::string wanted = stickFile.empty() ? std::string() : application::normalizedPathKey(stickFile);
    // The newest record of each stick file the row has records of.
    struct Candidate
    {
        std::int64_t id = 0;
        std::uint64_t audioBytes = 0;
    };
    std::map<std::string, Candidate> newestOfFile;
    {
        Stmt all(m_db, "SELECT id, audio_bytes, stick_file FROM analyses WHERE track_id = ? AND library = ? "
                       "AND (? OR stick = ?) ORDER BY (audio_bytes = ? AND audio_bytes <> 0) DESC, seen_order DESC");
        all.bindInt64(1, trackId);
        all.bind(2, library);
        all.bind(3, from.only ? 0 : 1);
        all.bind(4, from.only.value_or(std::string()));
        all.bindInt64(5, static_cast<sqlite3_int64>(audioBytes));
        while (all.step()) {
            newestOfFile.try_emplace(all.columnText(2),
                                     Candidate{all.columnInt64(0), static_cast<std::uint64_t>(all.columnInt64(1))});
        }
    }
    if (newestOfFile.empty()) {
        return record;
    }
    // Another copy's record stands in only for a file gone from the stick
    // (where a file is named): one still there is a copy of its own.
    const auto gone = [&](const std::string &file) { return wanted.empty() || (present && !present(file)); };
    std::optional<std::int64_t> chosen;
    if (const auto own = newestOfFile.find(wanted); !wanted.empty() && own != newestOfFile.end()) {
        chosen = own->second.id;
    } else if (newestOfFile.size() == 1) {
        if (gone(newestOfFile.begin()->first)) {
            chosen = newestOfFile.begin()->second.id;
        }
    } else if (audioBytes != 0) {
        // Several copies: the one whose audio is this file's size, where
        // exactly one is (an identical copy of the same size leaves it
        // open), and only where that one's file is gone.
        const std::pair<const std::string, Candidate> *match = nullptr;
        int matching = 0;
        for (const auto &entry : newestOfFile) {
            if (entry.second.audioBytes == audioBytes) {
                ++matching;
                match = &entry;
            }
        }
        if (matching == 1 && gone(match->first)) {
            chosen = match->second.id;
        }
    }
    if (!chosen) {
        record.status = AnalysisLookup::Status::Ambiguous;
        record.error = "more than one copy; cannot tell which";
        return record;
    }
    record.status = AnalysisLookup::Status::Found;
    record.id = *chosen;
    Stmt one(m_db, "SELECT a.source_stamp, a.row_tempo, a.audio_bytes, a.parts_not_kept, a.seabass_grid, p.name, p.sha, "
                   "p.file_bytes, a.stick, a.stick_label, a.content_sha FROM analyses a LEFT JOIN analysis_parts p "
                   "ON p.analysis_id = a.id WHERE a.id = ? "
                   "ORDER BY p.name");
    one.bindInt64(1, *chosen);
    while (one.step()) {
        record.stick = one.columnText(8);
        record.stickLabel = one.columnText(9);
        record.contentSha = one.columnText(10);
        record.facts.sourceStamp = one.columnText(0);
        if (!one.columnIsNull(1)) {
            record.facts.rowTempo = one.columnInt64(1);
        }
        record.facts.audioBytes = static_cast<std::uint64_t>(one.columnInt64(2));
        record.facts.partsNotKept = partsNotKeptOf(one.columnText(3));
        if (!one.columnIsNull(4)) {
            record.facts.seabassGrid = one.columnInt(4) != 0;
        }
        if (!one.columnIsNull(5)) {
            record.facts.parts.push_back(
                {one.columnText(5), one.columnText(6), static_cast<std::uint64_t>(one.columnInt64(7))});
        }
    }
    std::set<std::string> held;
    for (const auto &part : record.facts.parts) {
        held.insert(part.name);
    }
    for (const auto &part : partsOfFullerRecords(m_db, *this, record.id, held)) {
        record.facts.parts.push_back(part);
        std::erase(record.facts.partsNotKept, part.name);
        record.completed = true;
    }
    record.completed = record.completed || recordWithOverview(m_db, record.id) != 0;
    return record;
}

MetadataStore::AnalysisLookup MetadataStore::analysisFor(std::int64_t trackId, const std::string &library,
                                                       const std::string &stickFile, std::uint64_t audioBytes,
                                                       const StickFilePresent &present, const AnalysisFrom &from)
{
    const AnalysisRecord record = analysisRecordFor(trackId, library, stickFile, audioBytes, present, from);
    if (record.status != AnalysisLookup::Status::Found) {
        AnalysisLookup none;
        none.status = record.status;
        none.error = record.error;
        return none;
    }
    // Not an older one where the newest cannot be read: that would put
    // back a grid the DJ has since replaced, without saying so.
    return analysisRecord(record.id);
}

MetadataStore::AnalysisLookup MetadataStore::analysisRecord(std::int64_t id, const std::string &contentSha)
{
    if (m_analysisTablesNewer) {
        AnalysisLookup newer;
        newer.status = AnalysisLookup::Status::Unavailable;
        newer.error = NewerAnalysisTables;
        return newer;
    }
    const std::string sql = "SELECT " + AnalysisColumns + ", library, content_sha FROM analyses WHERE id = ?";
    Stmt one(m_db, sql.c_str());
    one.bindInt64(1, id);
    if (!one.step() || (!contentSha.empty() && one.columnText(10) != contentSha)) {
        return {};
    }
    AnalysisLookup lookup = lookupRecord(m_db, analysisDir(), id, one.columnText(9), one);
    if (lookup.status != AnalysisLookup::Status::Found) {
        return lookup;
    }
    BackedUpAnalysis &analysis = lookup.analysis;
    if (analysis.engineColumns) {
        if (const std::int64_t other = recordWithOverview(m_db, id); other != 0) {
            one.reset();
            one.bindInt64(1, other);
            if (one.step()) {
                const AnalysisLookup fuller = lookupRecord(m_db, analysisDir(), other, one.columnText(9), one);
                if (fuller.status == AnalysisLookup::Status::Found && fuller.analysis.engineColumns) {
                    analysis.engineColumns->overviewFile = fuller.analysis.engineColumns->overviewFile;
                    analysis.engineColumns->overviewFileRelativePath =
                        fuller.analysis.engineColumns->overviewFileRelativePath;
                }
            }
        }
        return lookup;
    }
    std::set<std::string> held;
    for (const auto &[name, bytes] : analysis.anlzFiles) {
        held.insert(name);
    }
    for (const auto &part : partsOfFullerRecords(m_db, *this, id, held)) {
        std::string why;
        if (const auto bytes = readAnalysisPart(analysisDir(), part.sha, &why)) {
            analysis.anlzFiles[part.name] = *bytes;
            std::erase(analysis.partsNotKept, part.name);
        }
    }
    return lookup;
}

std::optional<std::string> MetadataStore::analysisPart(const std::string &sha, std::string *error) const
{
    return readAnalysisPart(analysisDir(), sha, error);
}

std::string MetadataStore::analysisShaOf(const BackedUpAnalysis &analysis)
{
    return local::analysisShaOf(analysis);
}

std::vector<MetadataStore::AnalysisLookup> MetadataStore::analysisHistory(std::int64_t trackId,
                                                                          const std::string &library)
{
    std::vector<AnalysisLookup> history;
    if (m_analysisTablesNewer) {
        AnalysisLookup newer;
        newer.status = AnalysisLookup::Status::Unavailable;
        newer.error = NewerAnalysisTables;
        history.push_back(newer);
        return history;
    }
    const std::string sql =
        "SELECT " + AnalysisColumns + " FROM analyses WHERE track_id = ? AND library = ? ORDER BY seen_order DESC";
    Stmt all(m_db, sql.c_str());
    all.bindInt64(1, trackId);
    all.bind(2, library);
    while (all.step()) {
        history.push_back(lookupRecord(m_db, analysisDir(), all.columnInt64(0), library, all));
    }
    return history;
}

std::map<MetadataStore::AnalysisKey, MetadataStore::NewestAnalysis> MetadataStore::newestAnalyses(
    const std::optional<std::string> &stick)
{
    std::map<AnalysisKey, NewestAnalysis> newest;
    if (m_analysisTablesNewer) {
        return newest;
    }
    Stmt all(m_db, "SELECT a.track_id, a.library, a.source_stamp, a.row_tempo, a.audio_bytes, p.name, p.sha, "
                   "p.file_bytes, a.stick_file, a.parts_not_kept, a.seabass_grid FROM analyses a LEFT JOIN analysis_parts p ON p.analysis_id = a.id "
                   "WHERE a.seen_order = (SELECT MAX(b.seen_order) FROM analyses b WHERE b.track_id = a.track_id "
                   "AND b.library = a.library AND b.stick_file = a.stick_file AND (?1 OR b.stick = ?2)) "
                   "AND (?1 OR a.stick = ?2) ORDER BY a.id, p.name");
    all.bind(1, stick ? 0 : 1);
    all.bind(2, stick.value_or(std::string()));
    while (all.step()) {
        NewestAnalysis &one = newest[{all.columnInt64(0), all.columnText(1), all.columnText(8)}];
        one.sourceStamp = all.columnText(2);
        one.rowTempo.reset();
        if (!all.columnIsNull(3)) {
            one.rowTempo = all.columnInt64(3);
        }
        one.audioBytes = static_cast<std::uint64_t>(all.columnInt64(4));
        one.partsNotKept = partsNotKeptOf(all.columnText(9));
        one.seabassGrid.reset();
        if (!all.columnIsNull(10)) {
            one.seabassGrid = all.columnInt(10) != 0;
        }
        if (!all.columnIsNull(5)) {
            one.parts.push_back({all.columnText(5), all.columnText(6), static_cast<std::uint64_t>(all.columnInt64(7))});
        }
    }
    return newest;
}

std::string MetadataStore::stickKeyOf(const std::string &libraryId, const fs::path &stickRoot)
{
    if (!libraryId.empty()) {
        return libraryId;
    }
    fs::path root = stickRoot.lexically_normal();
    if (!root.has_filename() && root.has_relative_path()) {
        root = root.parent_path();  // "/media/X/"
    }
    // A drive ("E:\\") has no file name.
    return "unidentified:" + pathToUtf8(root.has_filename() ? root.filename() : root);
}

std::vector<MetadataStore::AnalysisStick> MetadataStore::analysisSticks()
{
    std::vector<AnalysisStick> sticks;
    if (m_analysisTablesNewer) {
        return sticks;
    }
    // SQLite gives the bare columns of the row MAX() found.
    Stmt all(m_db, "SELECT stick, stick_label, last_seen, MAX(seen_order) FROM analyses GROUP BY stick "
                   "ORDER BY MAX(seen_order) DESC");
    while (all.step()) {
        sticks.push_back({all.columnText(0), all.columnText(1), all.columnText(2)});
    }
    return sticks;
}

void MetadataStore::keepCueOrigins(const std::string &stick, const CueOriginsBlocks &blocks)
{
    if (m_analysisTablesNewer || blocks.empty()) {
        return;
    }
    WriteTransaction transaction(m_db);
    // A row taken out of the store since takes no record.
    Stmt keep(m_db, "INSERT INTO cue_origins (track_id, stick, path_key, format, block, kept_order) "
                    "SELECT id, ?, ?, ?, ?, (SELECT COALESCE(MAX(kept_order), 0) + 1 FROM cue_origins) FROM tracks "
                    "WHERE id = ? ON CONFLICT (track_id, stick, path_key) DO UPDATE SET format = excluded.format, "
                    "block = excluded.block, kept_order = excluded.kept_order WHERE format <= excluded.format");
    for (const auto &[key, block] : blocks) {
        keep.reset();
        keep.bind(1, stick);
        keep.bind(2, key.second);
        keep.bind(3, CueOriginsFormatVersion);
        keep.bind(4, block);
        keep.bindInt64(5, key.first);
        keep.run();
    }
    transaction.commit();
}

MetadataStore::CueOriginsBlocks MetadataStore::cueOrigins(const std::string &stick, bool others)
{
    CueOriginsBlocks blocks;
    if (m_analysisTablesNewer) {
        return blocks;
    }
    // This stick's first, then the newest: the first of a key counts.
    Stmt all(m_db, "SELECT track_id, path_key, block FROM cue_origins WHERE format = ? AND (stick = ? OR ?) "
                   "ORDER BY stick = ? DESC, kept_order DESC");
    all.bind(1, CueOriginsFormatVersion);
    all.bind(2, stick);
    all.bind(3, others ? 1 : 0);
    all.bind(4, stick);
    while (all.step()) {
        blocks.emplace(CueOriginsKey{all.columnInt64(0), all.columnText(1)}, all.columnText(2));
    }
    return blocks;
}

MetadataStore::CueOriginsBlockLists MetadataStore::cueOriginsOfOtherSticks(const std::string &stick)
{
    CueOriginsBlockLists lists;
    if (m_analysisTablesNewer) {
        return lists;
    }
    Stmt all(m_db, "SELECT track_id, path_key, block FROM cue_origins WHERE format = ? AND stick <> ? "
                   "ORDER BY kept_order DESC");
    all.bind(1, CueOriginsFormatVersion);
    all.bind(2, stick);
    while (all.step()) {
        lists[CueOriginsKey{all.columnInt64(0), all.columnText(1)}].push_back(all.columnText(2));
    }
    return lists;
}

std::set<std::string> MetadataStore::earlierNamesOf(std::int64_t trackId, const std::string &stick,
                                                    const std::string &stickFile, std::uint64_t audioBytes)
{
    std::set<std::string> names;
    if (m_analysisTablesNewer || audioBytes == 0) {
        return names;
    }
    Stmt all(m_db, "SELECT stick_file FROM analyses WHERE track_id = ? AND stick = ? AND stick_file NOT IN (?, '') "
                   "GROUP BY stick_file HAVING MIN(audio_bytes) = ? AND MAX(audio_bytes) = ? "
                   "AND MAX(last_seen) < COALESCE((SELECT MIN(own.first_seen) FROM analyses own "
                   "WHERE own.track_id = ? AND own.stick = ? AND own.stick_file = ?), '~')");  // '~' is after any date
    all.bindInt64(1, trackId);
    all.bind(2, stick);
    all.bind(3, stickFile);
    all.bindInt64(4, static_cast<sqlite3_int64>(audioBytes));
    all.bindInt64(5, static_cast<sqlite3_int64>(audioBytes));
    all.bindInt64(6, trackId);
    all.bind(7, stick);
    all.bind(8, stickFile);
    while (all.step()) {
        names.insert(all.columnText(0));
    }
    return names;
}

std::set<MetadataStore::CueOriginsKey> MetadataStore::newerCueOrigins(const std::string &stick)
{
    std::set<CueOriginsKey> keys;
    if (m_analysisTablesNewer) {
        return keys;
    }
    Stmt newer(m_db, "SELECT track_id, path_key FROM cue_origins WHERE format > ? AND stick = ?");
    newer.bind(1, CueOriginsFormatVersion);
    newer.bind(2, stick);
    while (newer.step()) {
        keys.emplace(newer.columnInt64(0), newer.columnText(1));
    }
    return keys;
}

bool MetadataStore::firstNewerCueOriginsOn(const std::string &stick)
{
    if (m_analysisTablesNewer) {
        return false;
    }
    Stmt name(m_db, "INSERT OR IGNORE INTO cue_origins_newer_named (stick) VALUES (?)");
    name.bind(1, stick);
    name.run();
    return sqlite3_changes(m_db) > 0;
}

std::string MetadataStore::stickFileOf(const std::string &filePath, const fs::path &stickRoot)
{
    return application::normalizedPathKey(stickRelativePath(filePath, stickRoot));
}

bool MetadataStore::partsOnDisk(const NewestAnalysis &newest) const
{
    if (newest.parts.empty()) {
        return false;
    }
    const fs::path dir = analysisDir();
    for (const NewestAnalysis::Part &part : newest.parts) {
        if (!isSha(part.sha) || part.fileBytes == 0) {
            return false;
        }
        std::error_code ec;
        const auto size = fs::file_size(infrastructure::longPathSafe(analysisPartPath(dir, part.sha)), ec);
        if (ec || static_cast<std::uint64_t>(size) != part.fileBytes) {
            return false;
        }
    }
    return true;
}

int MetadataStore::sweepAnalysisParts(std::chrono::seconds minimumAge)
{
    // A newer Seabass's records name parts this build cannot see.
    if (m_analysisTablesNewer) {
        return 0;
    }
    // The candidates, listed without a lock: old enough, and named by no
    // record as the table stands now.
    std::set<std::string> named;
    {
        Stmt all(m_db, "SELECT DISTINCT sha FROM analysis_parts");
        while (all.step()) {
            named.insert(all.columnText(0));
        }
    }
    const auto oldEnough = [&](const fs::path &path) {
        std::error_code ec;
        const auto time = infrastructure::lastWriteTime(infrastructure::longPathSafe(path), ec);
        return !ec && time <= fs::file_time_type::clock::now() - minimumAge;
    };
    std::vector<std::pair<fs::path, std::string>> candidates;  // path, sha ("" for a leftover)
    // Listed through DirectoryReader (long_paths.hpp): a part's temporary
    // runs past MAX_PATH, where std::filesystem's iterators go astray on
    // Windows. Parts sit one folder down (<ab>/<sha>.z).
    std::vector<fs::path> files;
    {
        std::error_code ec;
        infrastructure::DirectoryReader top(analysisDir(), ec);
        fs::path folder;
        while (top.next(folder, ec)) {
            std::error_code kindEc;
            if (!infrastructure::isRealFolder(folder, kindEc)) {
                continue;
            }
            std::error_code innerEc;
            infrastructure::DirectoryReader inner(folder, innerEc);
            fs::path file;
            while (inner.next(file, innerEc)) {
                files.push_back(file);
            }
        }
    }
    for (const fs::path &file : files) {
        std::error_code entryEc;
        if (!fs::is_regular_file(infrastructure::longPathSafe(file), entryEc)) {
            continue;
        }
        const std::string name = pathToUtf8(file.filename());
        const bool part = name.size() == 66 && name.compare(64, 2, ".z") == 0 && isSha(name.substr(0, 64));
        const bool leftover = name.find(".z.tmp-") != std::string::npos;
        if (part && !named.count(name.substr(0, 64)) && oldEnough(file)) {
            candidates.emplace_back(file, name.substr(0, 64));
        } else if (leftover && oldEnough(file)) {
            candidates.emplace_back(file, std::string());
        }
    }
    if (candidates.empty()) {
        return 0;
    }
    // Taken under the write lock, each checked again: a run that commits
    // in another process either named it before (kept) or commits after
    // and finds it gone (AnalysisRun::commit() leaves its record out); a
    // run that found it there since touched it (kept).
    int removed = 0;
    WriteTransaction transaction(m_db);
    for (const auto &[path, sha] : candidates) {
        if ((!sha.empty() && partNamed(m_db, sha)) || !oldEnough(path)) {
            continue;
        }
        std::error_code removeEc;
        if (fs::remove(infrastructure::longPathSafe(path), removeEc)) {
            removed++;
        }
    }
    transaction.commit();
    return removed;
}

std::vector<Track> MetadataStore::readAll()
{
    std::vector<Track> tracks;
    {
        Stmt stmt(m_db, R"sql(
            SELECT id, relative_path, filename, title, artist, duration_seconds, bpm,
                   music_key, rating, comment, play_count, authored_at, updated_at,
                   artwork_sha, artwork_extension, cue_engine_shift_ms
            FROM tracks ORDER BY id
        )sql");
        while (stmt.step()) {
            Track track;
            track.sourceId = std::to_string(stmt.columnInt64(0));
            track.format = "metadata-store";
            // filePath is left empty on purpose, and the relative path
            // this row does keep is not put in it.
            //
            // matchTracks() treats an exact path match as decisive and
            // needs no other evidence, which is right when both sides
            // are reading one stick and wrong here: this store outlives
            // the stick. A stored path is stick-relative and a stick's
            // is absolute, so the branch could only ever fire by
            // accident -- and an accidental decisive match is a worse
            // failure than no match at all. Empty means the store is
            // always matched the way it is meant to be: on title, artist
            // and length.
            track.filename = stmt.columnText(2);
            track.title = stmt.columnText(3);
            track.artist = stmt.columnText(4);
            track.durationSeconds = stmt.columnDouble(5);
            track.bpm = stmt.columnDouble(6);
            track.key = stmt.columnText(7);
            track.rating = stmt.columnOptionalInt(8);
            track.comment = stmt.columnText(9);
            track.playCount = stmt.columnOptionalInt(10);
            // authored_at, not updated_at: when a cue, rating, comment
            // or play count last changed, rather than when a backup run
            // last looked at the row. Using the latter meant a routine
            // re-run over an untouched stick dated the store later than
            // work someone had done elsewhere in the meantime, and the
            // merge rule then preferred the store to that work.
            //
            // It speaks for each field whose own date is not known
            // (Track::datesOfFields()).
            //
            // Falls back to updated_at for a row migrated from version
            // 1, which did not tell the two apart.
            const std::string authored = stmt.columnText(11);
            track.metadataModifiedAt =
                knownChangeTime(epochFromIsoTimestamp(authored.empty() ? stmt.columnText(12) : authored));
            // The cover this store copied when it read the track, as an
            // absolute path to a file on this computer. Unlike the
            // relative path above, this one IS safe to hand out: it
            // points into artworkDir() here, not at anything on a stick
            // that may since have been reformatted -- which is the whole
            // reason the image was copied in the first place.
            //
            // Left empty before, which is why a restore proposal had no
            // cover to draw: the page asked the store for the track and
            // the store answered without the one field it alone could
            // supply.
            const std::string artworkSha = stmt.columnText(13);
            if (!artworkSha.empty()) {
                track.artworkPath = pathToUtf8(artworkDir() / pathFromUtf8(artworkSha + stmt.columnText(14)));
            }
            if (!stmt.columnIsNull(15)) {
                track.storedEngineCueShiftMs = stmt.columnDouble(15);
            }
            tracks.push_back(std::move(track));
        }
    }
    for (auto &track : tracks) {
        track.cues = cuesFor(std::stoll(track.sourceId));
        track.engineCues = engineCuesFor(std::stoll(track.sourceId), track.cues, track.bpm);
        track.datCues = datCuesFor(std::stoll(track.sourceId), &track.datCuesFile);
        track.storedDates = fieldDatesFor(std::stoll(track.sourceId));
    }
    // The genre backed up, and where none was, not known (#368).
    {
        std::map<std::int64_t, std::string> byTrack;
        Stmt stmt(m_db, "SELECT track_id, genre FROM genres");
        while (stmt.step()) {
            byTrack.emplace(stmt.columnInt64(0), stmt.columnText(1));
        }
        for (auto &track : tracks) {
            const auto found = byTrack.find(std::stoll(track.sourceId));
            track.genreUnread = found == byTrack.end();
            if (found != byTrack.end()) {
                track.genre = found->second;
            }
        }
    }

    // Playlist membership, in one query rather than one per track.
    //
    // store() replaces a row's playlists whenever the incoming reading
    // has any, so a caller working out what a backup would change has to
    // be able to see them -- and asking per track would have turned one
    // query into fifteen hundred.
    {
        std::map<std::int64_t, std::vector<domain::PlaylistMembership>> byTrack;
        Stmt stmt(m_db, "SELECT track_id, name, position FROM playlists ORDER BY track_id, position");
        while (stmt.step()) {
            domain::PlaylistMembership member;
            member.name = stmt.columnText(1);
            member.position = stmt.columnInt(2);
            byTrack[stmt.columnInt64(0)].push_back(std::move(member));
        }
        for (auto &track : tracks) {
            const auto found = byTrack.find(std::stoll(track.sourceId));
            if (found != byTrack.end()) {
                track.playlists = std::move(found->second);
            }
        }
    }
    return tracks;
}

int MetadataStore::trackCount(const std::string &search)
{
    const std::string pattern = "%" + lowercased(search) + "%";
    Stmt stmt(m_db,
              "SELECT COUNT(*) FROM tracks WHERE ? = '' OR lower(title) LIKE ? "
              "OR lower(artist) LIKE ? OR lower(filename) LIKE ?");
    stmt.bind(1, search);
    stmt.bind(2, pattern);
    stmt.bind(3, pattern);
    stmt.bind(4, pattern);
    return stmt.step() ? stmt.columnInt(0) : 0;
}

std::vector<StoredTrack> MetadataStore::browse(const std::string &search, int limit, int offset)
{
    std::vector<StoredTrack> rows;
    const std::string pattern = "%" + lowercased(search) + "%";
    Stmt stmt(m_db, R"sql(
        SELECT t.id, t.relative_path, t.filename, t.title, t.artist, t.duration_seconds,
               t.bpm, t.music_key, t.rating, t.comment, t.play_count, t.last_played_at,
               t.artwork_sha, t.artwork_extension, t.stick_label, t.source_format, t.updated_at,
               (SELECT COUNT(*) FROM cues c WHERE c.track_id = t.id),
               (SELECT COUNT(*) FROM playlists p WHERE p.track_id = t.id)
        FROM tracks t
        WHERE ? = '' OR lower(t.title) LIKE ? OR lower(t.artist) LIKE ? OR lower(t.filename) LIKE ?
        ORDER BY lower(t.artist), lower(t.title), t.id
        LIMIT ? OFFSET ?
    )sql");
    stmt.bind(1, search);
    stmt.bind(2, pattern);
    stmt.bind(3, pattern);
    stmt.bind(4, pattern);
    stmt.bind(5, limit);
    stmt.bind(6, offset);
    while (stmt.step()) {
        StoredTrack row;
        row.id = stmt.columnInt64(0);
        row.relativePath = stmt.columnText(1);
        row.filename = stmt.columnText(2);
        row.title = stmt.columnText(3);
        row.artist = stmt.columnText(4);
        row.durationSeconds = stmt.columnDouble(5);
        row.bpm = stmt.columnDouble(6);
        row.key = stmt.columnText(7);
        row.rating = stmt.columnOptionalInt(8);
        row.comment = stmt.columnText(9);
        row.playCount = stmt.columnOptionalInt(10);
        row.lastPlayedAt = stmt.columnText(11);
        const std::string sha = stmt.columnText(12);
        if (!sha.empty()) {
            row.artworkPath = pathToUtf8(artworkDir() / pathFromUtf8(sha + stmt.columnText(13)));
        }
        row.stickLabel = stmt.columnText(14);
        row.sourceFormat = stmt.columnText(15);
        row.updatedAt = stmt.columnText(16);
        row.cueCount = stmt.columnInt(17);
        row.playlistCount = stmt.columnInt(18);
        rows.push_back(std::move(row));
    }
    return rows;
}

}  // namespace seabass::infrastructure::local
