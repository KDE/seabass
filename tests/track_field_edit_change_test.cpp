// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A track's rating, comment (#105) and genre (#370) edited in Browse, written through
// the real save loop into every catalog of a copy of the fixture, read
// back by the repo's readers and by the raw columns, undone, and rolled
// back when the last catalog cannot be written.
//
//   track_field_edit_change_test <tests/fixtures/one_stick_two_catalogs>
//
// TRACK_EDIT_CASE=<n> runs that case alone.

#include <QCoreApplication>
#include <QProcess>
#include <QProcessEnvironment>
#include <QString>
#include <QStringList>

#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "application/path_key.hpp"
#include "application/use_cases/scan_library.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/track_field_edit_change.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/work_counters.hpp"
#include "infrastructure/media/stick_root_scan.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/system/process_liveness.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/engine_track_rows.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include <chrono>
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include <djinterop/djinterop.hpp>

#include "engine_change_fixture.hpp"
#include "fixture_copy.hpp"
#include "hang_limit.hpp"
#include "pdb_room.hpp"
#include "scratch_path.hpp"
#include "unlookable.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;
using seabass::testing::fileBytes;
using seabass::testing::saveChanges;
using seabass::testing::sqlScalar;
using seabass::testing::undoSave;

namespace
{

std::string key(const std::string &path)
{
    return application::normalizedPathKey(path);
}

void write(const fs::path &file, const std::string &bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
}

struct ScratchStick
{
    fs::path path;
    explicit ScratchStick(fs::path p) : path(std::move(p)) { fs::remove_all(path); }
    ~ScratchStick()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

// One track as each catalog has it: format -> row.
using Copies = std::map<std::string, domain::Track>;

struct FixtureStick
{
    ScratchStick scratch;
    fs::path stick, pioneer, engine;
    FixtureStick(const fs::path &fixture, const std::string &name)
        : scratch(seabass::testing::scratchRoot() / name),
          stick(scratch.path),
          pioneer(stick / "PIONEER"),
          engine(stick / "Engine Library")
    {
        std::error_code ec;
        seabass::testing::copyPioneerFixture(fixture / "rekordbox", pioneer, ec);
        assert(!ec && "the rekordbox side of the fixture copies");
        fs::copy(fixture / "engine", engine, fs::copy_options::recursive, ec);
        assert(!ec && "the Engine side of the fixture copies");
    }
    QString pioneerQ() const { return pathToQString(pioneer); }
    QString engineQ() const { return pathToQString(engine); }
    fs::path pdb() const { return pioneer / "rekordbox" / "export.pdb"; }
    fs::path mdb() const { return engine / "Database2" / "m.db"; }
    std::string oneLibraryDb() const
    {
        return infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneer));
    }

    std::vector<domain::Track> readAll() const
    {
        std::vector<domain::Track> rows;
        if (fs::exists(pdb())) {
            infrastructure::rekordbox::KaitaiRekordboxReader rekordbox(pathToUtf8(pioneer));
            for (auto &t : application::ScanLibrary(rekordbox).execute()) {
                rows.push_back(std::move(t));
            }
        }
        infrastructure::onelibrary::OneLibraryReader oneLibrary(pathToUtf8(pioneer));
        for (auto &t : application::ScanLibrary(oneLibrary).execute()) {
            rows.push_back(std::move(t));
        }
        infrastructure::engine::LibdjinteropEngineReader engineReader(pathToUtf8(engine));
        for (auto &t : application::ScanLibrary(engineReader).execute()) {
            rows.push_back(std::move(t));
        }
        return rows;
    }
    Copies copiesOf(const std::string &filePath) const
    {
        Copies out;
        for (auto &t : readAll()) {
            if (!t.filePath.empty() && key(t.filePath) == key(filePath)) {
                out[t.format] = t;
            }
        }
        return out;
    }
    // Files export.pdb lists once and OneLibrary at least once, by the rekordbox
    // row. The fixture's Engine side was anonymized apart from its
    // rekordbox side, so no file is in all three; plantEngineCopy() makes
    // one so.
    std::vector<domain::Track> inBothRekordbox() const
    {
        std::map<std::string, std::map<std::string, int>> counts;
        std::map<std::string, domain::Track> rekordbox;
        for (const auto &t : readAll()) {
            if (t.filePath.empty()) {
                continue;
            }
            ++counts[key(t.filePath)][t.format];
            if (t.format == "rekordbox") {
                rekordbox[key(t.filePath)] = t;
            }
        }
        std::vector<domain::Track> out;
        for (const auto &[k, perFormat] : counts) {
            if (perFormat.count("rekordbox") && perFormat.at("rekordbox") == 1 && perFormat.count("onelibrary")
                && (!perFormat.count("engine") || perFormat.at("engine") == 1)) {
                out.push_back(rekordbox.at(k));
            }
        }
        return out;
    }
    // Points one Engine row at `t`'s file, as Engine spells a file on the
    // stick (relative to its library folder), so all three catalogs list
    // it. Each call takes another Engine row.
    void plantEngineCopy(const domain::Track &t)
    {
        if (copiesOf(t.filePath).size() == 3) {
            return;  // Engine lists it already
        }
        static int next = 0;
        const auto ids = seabass::testing::sqlRows(pathToUtf8(mdb()), "SELECT id FROM Track ORDER BY id;");
        const std::string id = ids.at(static_cast<size_t>(next++))[0];
        const std::string relative = pathToGenericUtf8(pathFromUtf8(t.filePath).lexically_relative(engine));
        const std::string name = pathToUtf8(pathFromUtf8(t.filePath).filename());
        assert(relative.find('\'') == std::string::npos);
        assert(seabass::testing::sqlExec(pathToUtf8(mdb()), "UPDATE Track SET path = '" + relative + "', filename = '"
                                                                 + name + "' WHERE id = " + id + ";"));
        assert(copiesOf(t.filePath).size() == 3 && "the planted Engine row names the file");
    }
    domain::Track threeCatalogTrack(size_t index = 0)
    {
        const auto tracks = inBothRekordbox();
        assert(tracks.size() > index);
        plantEngineCopy(tracks[index]);
        return tracks[index];
    }

    // The raw stored values, below the readers.
    int pdbRatingByte(uint32_t id) const
    {
        // The reader maps 0 to "none"; the writer's own lookup is not
        // the reader, so read the byte through a fresh writer's view: a
        // rating of 0 reads back as nullopt, anything else as itself.
        for (const auto &t : readAll()) {
            if (t.format == "rekordbox" && t.sourceId == std::to_string(id)) {
                return t.rating.value_or(0);
            }
        }
        assert(false && "the pdb row is there");
        return -1;
    }
    std::optional<std::int64_t> oneLibraryRating(const std::string &filePath) const
    {
        infrastructure::onelibrary::SqlCipherLibrary lib;
        infrastructure::onelibrary::SqlCipherDb db(lib, oneLibraryDb(), true);
        db.exec(infrastructure::onelibrary::oneLibraryKeyPragma(oneLibraryDb()));
        infrastructure::onelibrary::SqlCipherStatement s(db, "SELECT rating, path FROM content");
        std::optional<std::int64_t> out;
        bool found = false;
        while (s.step()) {
            if (key(pathToUtf8(stick) + s.columnText(1)) == key(filePath)) {
                found = true;
                out = s.columnIsNull(0) ? std::nullopt : std::optional<std::int64_t>(s.columnInt64(0));
            }
        }
        assert(found);
        return out;
    }
    std::int64_t engineRating(const std::string &id) const
    {
        return sqlScalar(pathToUtf8(mdb()), "SELECT rating FROM Track WHERE id = " + id + ";");
    }
};

// Raw writes below the change, to set a stick up.
void oneLibraryExec(const FixtureStick &s, const std::string &sql, const std::vector<std::string> &texts = {})
{
    infrastructure::onelibrary::SqlCipherLibrary lib;
    infrastructure::onelibrary::SqlCipherDb db(lib, s.oneLibraryDb(), false);
    db.exec(infrastructure::onelibrary::oneLibraryKeyPragma(s.oneLibraryDb()));
    infrastructure::onelibrary::SqlCipherStatement st(db, sql);
    int i = 1;
    for (const auto &t : texts) {
        st.bindText(i++, t);
    }
    st.run();
}

// The same statement once for each set of texts, in one session: each
// open of the encrypted database pays its key derivation.
void oneLibraryExecEach(const FixtureStick &s, const std::string &sql, const std::vector<std::vector<std::string>> &rows)
{
    infrastructure::onelibrary::SqlCipherLibrary lib;
    infrastructure::onelibrary::SqlCipherDb db(lib, s.oneLibraryDb(), false);
    db.exec(infrastructure::onelibrary::oneLibraryKeyPragma(s.oneLibraryDb()));
    for (const auto &texts : rows) {
        infrastructure::onelibrary::SqlCipherStatement st(db, sql);
        int i = 1;
        for (const auto &t : texts) {
            st.bindText(i++, t);
        }
        st.run();
    }
}

// The catalog's own stored path for the file: OneLibrary's content.path.
std::string oneLibraryPathOf(const FixtureStick &s, const std::string &file)
{
    for (const auto &[id, path] : infrastructure::onelibrary::oneLibraryContentPaths(pathToUtf8(s.pioneer))) {
        if (key(pathToUtf8(s.stick) + path) == key(file)) {
            return path;
        }
    }
    assert(false && "OneLibrary lists the file");
    return {};
}

// The file's folder spelled in upper case: "/Contents/x.mp3" to
// "/CONTENTS/x.mp3", as another catalog may spell it on a FAT stick.
std::string upperFolder(const std::string &stored)
{
    const auto slash = stored.find_last_of('/');
    std::string out = stored;
    for (size_t i = 0; i < slash; ++i) {
        out[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[i])));
    }
    return out;
}

// Every catalog's rating for the file set to its own value, so a rollback
// is seen in each: export.pdb `pdb`, OneLibrary `one`, Engine `engine`.
void setRatings(const FixtureStick &s, const std::string &file, int pdbStars, int oneStars, int engineStars)
{
    const Copies copies = s.copiesOf(file);
    {
        infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(s.pdb()));
        assert(pdb.setTrackRating(static_cast<uint32_t>(std::stoul(copies.at("rekordbox").sourceId)), pdbStars));
        assert(pdb.commit());
    }
    oneLibraryExec(s, "UPDATE content SET rating = " + std::to_string(oneStars) + " WHERE content_id = "
                          + copies.at("onelibrary").sourceId);
    assert(seabass::testing::sqlExec(pathToUtf8(s.mdb()), "UPDATE Track SET rating = " + std::to_string(engineStars * 20)
                                                               + " WHERE id = " + copies.at("engine").sourceId + ";"));
    const Copies after = s.copiesOf(file);
    assert(after.at("rekordbox").rating == std::optional<int>(pdbStars));
    assert(after.at("onelibrary").rating == std::optional<int>(oneStars));
    assert(after.at("engine").rating == std::optional<int>(engineStars));
}

void expectRatings(const FixtureStick &s, const std::string &file, int pdbStars, int oneStars, int engineStars)
{
    const Copies c = s.copiesOf(file);
    if (c.at("rekordbox").rating != std::optional<int>(pdbStars) || c.at("onelibrary").rating != std::optional<int>(oneStars)
        || c.at("engine").rating != std::optional<int>(engineStars)) {
        std::cerr << "ratings: export.pdb " << c.at("rekordbox").rating.value_or(0) << ", OneLibrary "
                  << c.at("onelibrary").rating.value_or(0) << ", Engine " << c.at("engine").rating.value_or(0) << "\n";
        assert(false && "every catalog kept its own rating");
    }
}

// Every file under `root`: path, size and modification time, to tell
// whether anything was created, removed or written.
std::map<std::string, std::pair<std::uintmax_t, long long>> listing(const fs::path &root)
{
    std::map<std::string, std::pair<std::uintmax_t, long long>> out;
    std::error_code ec;
    for (const auto &entry : fs::recursive_directory_iterator(root, ec)) {
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        out[pathToUtf8(entry.path())] = {entry.file_size(ec),
                                         static_cast<long long>(entry.last_write_time(ec).time_since_epoch().count())};
    }
    return out;
}

void printListing(const std::map<std::string, std::pair<std::uintmax_t, long long>> &l, const fs::path &root)
{
    for (const auto &[path, sm] : l) {
        std::cerr << "      " << pathToUtf8(pathFromUtf8(path).lexically_relative(root)) << "  " << sm.first << " bytes  mtime "
                  << sm.second << "\n";
    }
}

// A change that fails, for a save with others before it.
class FailingChange : public PendingChange
{
public:
    QString id() const override { return QStringLiteral("test:failing"); }
    QString description() const override { return QStringLiteral("Fails"); }
    QString unit() const override { return QStringLiteral("tracks"); }
    QStringList formatsTouched() const override { return {}; }
    ChangeOutcome apply(SaveContext &) override { return ChangeOutcome::failure(QStringLiteral("failed for the test")); }
};

// A change that writes `format` before the edits of the same save.
class EarlierChange : public PendingChange
{
public:
    EarlierChange(QString format, std::function<void(SaveContext &)> write)
        : m_format(std::move(format)), m_write(std::move(write))
    {
    }
    QString id() const override { return QStringLiteral("test:earlier"); }
    QString description() const override { return QStringLiteral("Writes first"); }
    QString unit() const override { return QStringLiteral("tracks"); }
    QStringList formatsTouched() const override { return {m_format}; }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        m_write(ctx);
        return ChangeOutcome::success();
    }

private:
    QString m_format;
    std::function<void(SaveContext &)> m_write;
};

// The save went through with only change `id` left alone, a note holding
// `why`, and the reason a page asks for: `changed` when it can be offered
// again (#425).
void expectLeftAlone(const SaveLoopResult &result, const QString &id, bool changed, const QString &why)
{
    const QStringList offered = changed ? QStringList{id} : QStringList();
    const QString notes = result.notes.join(QLatin1Char(' '));
    if (!result.error.isEmpty() || result.leftAloneIds != QStringList{id} || result.changedSinceStagedIds != offered
        || !notes.contains(why)) {
        std::cerr << "error \"" << result.error.toStdString() << "\", left alone " << result.leftAloneIds.size()
                  << ", changed since staged " << result.changedSinceStagedIds.size() << ", notes \""
                  << notes.toStdString() << "\"\n";
        assert(false && "the edit is left alone and named, and the save goes through");
    }
}

std::shared_ptr<TrackFieldEditChange> ratingChange(const FixtureStick &s, const std::string &file,
                                                   std::optional<int> stars)
{
    return std::make_shared<TrackFieldEditChange>(s.pioneerQ(), s.engineQ(), file, "T",
                                                  TrackFieldValue{TrackField::Rating, stars, {}},
                                                  findTrackRows(s.pioneerQ(), s.engineQ(), file));
}

std::shared_ptr<TrackFieldEditChange> commentChange(const FixtureStick &s, const std::string &file,
                                                    const std::string &text, QString pioneer = {})
{
    const QString root = pioneer.isNull() ? s.pioneerQ() : pioneer;
    return std::make_shared<TrackFieldEditChange>(root, s.engineQ(), file, "T",
                                                  TrackFieldValue{TrackField::Comment, std::nullopt, text},
                                                  findTrackRows(root, s.engineQ(), file));
}

std::shared_ptr<TrackFieldEditChange> genreChange(const FixtureStick &s, const std::string &file, const std::string &genre)
{
    return std::make_shared<TrackFieldEditChange>(s.pioneerQ(), s.engineQ(), file, "T",
                                                  TrackFieldValue{TrackField::Genre, std::nullopt, genre},
                                                  findTrackRows(s.pioneerQ(), s.engineQ(), file));
}

// Every reader reads `genre` for the file (#370), and below them none is
// stored as each format's none: NULL in OneLibrary and Engine.
void expectGenreEverywhere(const FixtureStick &s, const std::string &file, const std::string &genre)
{
    const Copies copies = s.copiesOf(file);
    assert(copies.size() == 3);
    for (const auto &[format, t] : copies) {
        if (t.genre != genre || t.genreUnread) {
            std::cerr << format << " reads genre \"" << t.genre << "\", expected \"" << genre << "\"\n";
            assert(false && "every reader reads the written genre");
        }
    }
    const auto engineRaw = seabass::testing::sqlRows(pathToUtf8(s.mdb()), "SELECT genre FROM Track WHERE id = "
                                                                             + copies.at("engine").sourceId + ";");
    assert(engineRaw.size() == 1 && engineRaw[0][0] == (genre.empty() ? std::string("<null>") : genre));
    infrastructure::onelibrary::SqlCipherLibrary lib;
    infrastructure::onelibrary::SqlCipherDb db(lib, s.oneLibraryDb(), true);
    db.exec(infrastructure::onelibrary::oneLibraryKeyPragma(s.oneLibraryDb()));
    infrastructure::onelibrary::SqlCipherStatement st(db, "SELECT genre_id FROM content WHERE content_id = "
                                                              + copies.at("onelibrary").sourceId);
    assert(st.step() && st.columnIsNull(0) == genre.empty());
}

void expectRatingEverywhere(const FixtureStick &s, const std::string &file, std::optional<int> stars)
{
    const Copies copies = s.copiesOf(file);
    assert(copies.size() == 3);
    for (const auto &[format, t] : copies) {
        if (t.rating != stars) {
            std::cerr << format << " reads rating " << (t.rating ? std::to_string(*t.rating) : "none") << ", expected "
                      << (stars ? std::to_string(*stars) : "none") << "\n";
            assert(false && "every reader reads the written rating");
        }
    }
    // And below the readers: the stored numbers in each format's scale.
    assert(s.oneLibraryRating(file) == std::optional<std::int64_t>(stars.value_or(0)));
    assert(s.engineRating(copies.at("engine").sourceId) == stars.value_or(0) * 20);
    assert(s.pdbRatingByte(static_cast<uint32_t>(std::stoul(copies.at("rekordbox").sourceId))) == stars.value_or(0));
}

void expectCommentEverywhere(const FixtureStick &s, const std::string &file, const std::string &comment,
                             const std::set<std::string> &formats = {"rekordbox", "onelibrary", "engine"})
{
    const Copies copies = s.copiesOf(file);
    for (const auto &format : formats) {
        assert(copies.count(format));
        if (copies.at(format).comment != comment) {
            std::cerr << format << " reads comment \"" << copies.at(format).comment << "\", expected \"" << comment
                      << "\"\n";
            assert(false && "every reader reads the written comment");
        }
    }
}

// The first fixture track in all three catalogs, with the room export.pdb
// gives its comment (#108: wherever the row can be moved to).
std::pair<domain::Track, infrastructure::rekordbox::PdbRowWriter::TrackCommentCapacity> commentTrack(FixtureStick &s)
{
    const infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(s.pdb()));
    for (const auto &t : s.inBothRekordbox()) {
        if (const auto capacity = pdb.trackCommentCapacity(static_cast<uint32_t>(std::stoul(t.sourceId)))) {
            s.plantEngineCopy(t);
            return {t, *capacity};
        }
    }
    assert(false && "the fixture has a track whose comment export.pdb can take");
    return {};
}

// Gives export.pdb's track `id` the genre "Zzbroken", then damages that
// genres row (#370 S2): a long ASCII header whose length is shorter than
// the header itself, so no reader gets through the genres table.
void damageGenresTable(const FixtureStick &s, uint32_t id)
{
    {
        infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(s.pdb()));
        assert(pdb.setTrackGenre(id, "Zzbroken"));
        assert(pdb.commit());
    }
    std::string bytes = fileBytes(s.pdb());
    const std::string named = std::string("\x13") + "Zzbroken";  // short ASCII: (8 + 1) * 2 + 1
    const auto at = bytes.find(named);
    assert(at != std::string::npos && bytes.find(named, at + 1) == std::string::npos);
    bytes[at] = '\x40';
    bytes[at + 1] = '\x01';
    bytes[at + 2] = '\0';
    write(s.pdb(), bytes);
}

}  // namespace

int main(int argc, char **argv)
{
    // A second process of this test, run by case 18 to sweep the shared
    // temporary folder the way a Seabass started later would (#235).
    if (argc >= 2 && std::string(argv[1]) == "--sweep-stale-read-copies") {
        infrastructure::removeStaleReadCopies();
        return 0;
    }
    if (argc < 2) {
        std::cerr << "usage: track_field_edit_change_test <tests/fixtures/one_stick_two_catalogs>\n";
        return 1;
    }
    const fs::path fixture = pathFromUtf8(argv[1]);
    QCoreApplication app(argc, argv);
    const auto runs = [](int n) {
        const char *only = std::getenv("TRACK_EDIT_CASE");
        return only == nullptr || std::atoi(only) == n;
    };

    // 1. A rating set, changed and cleared lands in all three catalogs, in
    //    each one's scale (stars; stars; 20 per star), and every reader
    //    reads it back. Clearing writes each format's "no stars" (0).
    if (runs(1)) {
        FixtureStick s(fixture, "seabass_track_edit_rating");
        const std::string file = s.threeCatalogTrack().filePath;
        for (const std::optional<int> stars : {std::optional<int>(4), std::optional<int>(2), std::optional<int>()}) {
            const auto change = ratingChange(s, file, stars);
            assert(change->id() == trackFieldChangeId(TrackField::Rating, file));
            const auto result = saveChanges({change}, s.pioneerQ(), s.engineQ());
            assert(result.error.isEmpty() && result.appliedIds == QStringList{change->id()});
            expectRatingEverywhere(s, file, stars);
            // The origin ledger hears of it: Sync after Rekordbox Export
            // then knows Seabass wrote this rating.
            const auto writes = change->rekordboxWrites();
            assert(writes.size() == 1 && writes[0].rating == stars.value_or(0) && !writes[0].cues
                   && !writes[0].comment);
        }
        std::cout << "case 1 (rating set, changed, cleared in all three catalogs) OK\n";
    }

    // 2. export.pdb's comment at any length (#108): longer than the span
    //    the export gave it (95 of the fixture's 100 rows have none),
    //    shorter, accented and with an emoji, and empty all land in all
    //    three catalogs, export.pdb's row rebuilt or moved; only more than
    //    the row can take anywhere is refused: that edit is left alone, the
    //    others of the save are written (#425).
    if (runs(2)) {
        FixtureStick s(fixture, "seabass_track_edit_comment");
        const auto [track, capacity] = commentTrack(s);
        const std::string file = track.filePath;
        assert(capacity.utf16 && capacity.units > 1000);
        const auto save = [&](const std::string &text) {
            return saveChanges({commentChange(s, file, text)}, s.pioneerQ(), s.engineQ());
        };
        const std::string accented = "Caf\xc3\xa9 \xf0\x9f\x8e\xb6";  // "Café 🎶": 7 UTF-16 units
        for (const std::string &text : {std::string(300, 'c'), std::string("short"), accented,
                                        std::string(capacity.units, 'u'), std::string()}) {
            const auto result = save(text);
            if (!result.error.isEmpty()) {
                std::cerr << result.error.toStdString() << "\n";
            }
            assert(result.error.isEmpty());
            expectCommentEverywhere(s, file, text);
        }
        // The origin ledger hears of the comment as written (#108), so the
        // rekordbox baseline records it and Sync after Rekordbox Export asks
        // when an export brings back rekordbox's older one.
        {
            const auto noted = commentChange(s, file, "noted");
            assert(saveChanges({noted}, s.pioneerQ(), s.engineQ()).error.isEmpty());
            const auto writes = noted->rekordboxWrites();
            assert(writes.size() == 1 && writes[0].comment == std::optional<std::string>("noted"));
            assert(!writes[0].rating && !writes[0].cues && writes[0].filePath == file);
            const auto cleared = commentChange(s, file, "");
            assert(saveChanges({cleared}, s.pioneerQ(), s.engineQ()).error.isEmpty());
            assert(cleared->rekordboxWrites().size() == 1
                   && cleared->rekordboxWrites()[0].comment == std::optional<std::string>(""));
            expectCommentEverywhere(s, file, "");
        }
        const std::string pdbBefore = fileBytes(s.pdb());
        const std::string engineBefore = fileBytes(s.mdb());
        const std::string over(capacity.units + 1, 'x');
        const QString overId = trackFieldChangeId(TrackField::Comment, file);
        const QString room = QStringLiteral("T was left alone: its new comment can no longer be written. DeviceLibrary now "
                                            "has room for %1 characters in this track's comment, and yours has %2. Choose a "
                                            "shorter one.")
                                 .arg(capacity.units)
                                 .arg(over.size());
        expectLeftAlone(save(over), overId, false, room);
        assert(fileBytes(s.pdb()) == pdbBefore && fileBytes(s.mdb()) == engineBefore);
        expectCommentEverywhere(s, file, "");
        const auto rated = ratingChange(s, file, 3);
        const auto withIt = saveChanges({commentChange(s, file, over), rated}, s.pioneerQ(), s.engineQ());
        expectLeftAlone(withIt, overId, false, room);
        assert((withIt.appliedIds == QStringList{overId, rated->id()}) && "the save goes through both");
        expectRatingEverywhere(s, file, 3);
        expectCommentEverywhere(s, file, "");
        // Twenty tracks given long comments in one save: export.pdb's rows
        // move to other pages and new ones, and every reader reads each.
        std::vector<std::shared_ptr<PendingChange>> many;
        std::vector<std::pair<std::string, std::string>> wanted;
        for (const auto &t : s.inBothRekordbox()) {
            if (wanted.size() == 20) {
                break;
            }
            const std::string text = "comment " + std::to_string(wanted.size()) + " " + std::string(250, 'm');
            many.push_back(commentChange(s, t.filePath, text));
            wanted.emplace_back(t.filePath, text);
        }
        const auto batch = saveChanges(many, s.pioneerQ(), s.engineQ());
        if (!batch.error.isEmpty()) {
            std::cerr << batch.error.toStdString() << "\n";
        }
        assert(batch.error.isEmpty() && batch.appliedIds.size() == wanted.size());
        for (const auto &[path, text] : wanted) {
            assert(s.copiesOf(path).at("rekordbox").comment == text);
        }
        std::cout << "case 2 (export.pdb comment up to " << capacity.units
                  << " units, accented and emoji, written in all three; one more refused) OK\n";
    }

    // 3. The limit Browse holds the field to is what the writer takes: at
    //    the limit it round-trips through all three, one over is refused
    //    by the limit's own rule and by the writer.
    if (runs(3)) {
        FixtureStick s(fixture, "seabass_track_edit_limit");
        const auto [track, capacity] = commentTrack(s);
        const CommentLimit limit = commentLimitFor(s.pioneerQ(), findTrackRows(s.pioneerQ(), s.engineQ(), track.filePath));
        assert(limit.limited && limit.units == capacity.units && !limit.asciiOnly && !limit.unwritable);
        assert(limit.reason.find("room for " + std::to_string(limit.units)) != std::string::npos);
        const std::string atLimit(limit.units, 'L');
        assert(commentLimitRefusal(atLimit, limit).empty());
        assert(!commentLimitRefusal(atLimit + "L", limit).empty());
        assert(saveChanges({commentChange(s, track.filePath, atLimit)}, s.pioneerQ(), s.engineQ()).error.isEmpty());
        expectCommentEverywhere(s, track.filePath, atLimit);
        infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(s.pdb()));
        std::string refusal;
        assert(!pdb.setTrackComment(static_cast<uint32_t>(std::stoul(track.sourceId)), atLimit + "L", &refusal));
        assert(!refusal.empty() && "the writer refuses one over the limit as a second line of defence");
        // A row the writer does not rebuild: unwritable, said so, not "no room".
        CommentLimit unwritable;
        unwritable.limited = true;
        unwritable.unwritable = true;
        assert(limitReason(unwritable).find("cannot be written here") != std::string::npos);
        // What a save says when the room shrank since the comment was typed.
        assert(commentNoLongerFits(atLimit, limit).isEmpty() && commentNoLongerFits(atLimit, CommentLimit{}).isEmpty());
        assert(commentNoLongerFits("", unwritable).contains(QStringLiteral("a form Seabass does not rewrite"))
               && "a row that takes no comment is not cleared either");
        CommentLimit none;
        none.limited = true;
        assert(commentNoLongerFits("x", none) == QStringLiteral("DeviceLibrary has no room left for a comment on this track."));
        assert(commentNoLongerFits("", none).isEmpty());
        CommentLimit plain;
        plain.limited = true;
        plain.units = 10;
        plain.asciiOnly = true;
        assert(commentNoLongerFits("Caf\xc3\xa9", plain).contains(QStringLiteral("only plain letters")));
        std::cout << "case 3 (the comment limit matches what the writer takes, " << limit.units << " units) OK\n";
    }

    // 4. Without export.pdb, OneLibrary and Engine take any comment: long,
    //    non-ASCII, emoji. And no limit is put on the field.
    if (runs(4)) {
        FixtureStick s(fixture, "seabass_track_edit_no_pdb");
        const std::string file = s.threeCatalogTrack().filePath;
        fs::remove(s.pdb());
        assert(!commentLimitFor(s.pioneerQ(), findTrackRows(s.pioneerQ(), s.engineQ(), file)).limited);
        const std::string text = std::string(300, 'w') + " Gr\xc3\xbc\xc3\x9f" + "e \xf0\x9f\x8e\xb6";
        const auto result = saveChanges({commentChange(s, file, text)}, s.pioneerQ(), s.engineQ());
        assert(result.error.isEmpty());
        expectCommentEverywhere(s, file, text, {"onelibrary", "engine"});
        std::cout << "case 4 (no export.pdb: a long non-ASCII comment lands in OneLibrary and Engine) OK\n";
    }

    // 5. One staged edit in all three, then Undo Last Save puts all three
    //    back as they were, byte for byte.
    if (runs(5)) {
        FixtureStick s(fixture, "seabass_track_edit_undo");
        const std::string file = s.threeCatalogTrack().filePath;
        // Engine's import counter level with export.pdb, as any earlier
        // Seabass save leaves a stick: a save (the Undo's too) levels it
        // otherwise, which is not this change's write.
        {
            const auto state = infrastructure::engine::readRekordboxImportState(pathToUtf8(s.engine), pathToUtf8(s.pioneer));
            assert(state.error.empty());
            std::string error;
            assert(infrastructure::engine::markRekordboxLibraryImported(pathToUtf8(s.engine), state.librarySequence,
                                                                         &error));
        }
        const std::string pdbBefore = fileBytes(s.pdb());
        const std::string engineBefore = fileBytes(s.mdb());
        const auto dumpBefore = seabass::testing::dumpDatabase(pathToUtf8(s.mdb()));
        const Copies before = s.copiesOf(file);
        const auto saved = saveChanges({ratingChange(s, file, 5)}, s.pioneerQ(), s.engineQ());
        assert(saved.error.isEmpty());
        expectRatingEverywhere(s, file, 5);
        const auto undone = undoSave(saved, s.pioneerQ(), s.engineQ());
        assert(undone.error.isEmpty());
        assert(fileBytes(s.pdb()) == pdbBefore && "export.pdb is back byte for byte");
        if (fileBytes(s.mdb()) != engineBefore) {
            seabass::testing::printDifferences(
                seabass::testing::differences(dumpBefore, seabass::testing::dumpDatabase(pathToUtf8(s.mdb()))));
            assert(false && "m.db is back byte for byte");
        }
        const Copies after = s.copiesOf(file);
        for (const auto &[format, t] : before) {
            assert(after.at(format).rating == t.rating && "Undo Last Save put every catalog's rating back");
        }
        std::cout << "case 5 (Undo Last Save restores all three) OK\n";
    }

    // 6. The last catalog written (export.pdb, after OneLibrary and
    //    Engine) cannot be: a non-empty folder where its durable replace
    //    writes its temporary file. The save fails whole, and Engine and
    //    OneLibrary, written before it, are put back.
    if (runs(6)) {
        FixtureStick s(fixture, "seabass_track_edit_rollback");
        const std::string file = s.threeCatalogTrack().filePath;
        const Copies before = s.copiesOf(file);
        const std::string pdbBefore = fileBytes(s.pdb());
        const std::string engineBefore = fileBytes(s.mdb());
        const int newStars = before.at("rekordbox").rating.value_or(0) == 3 ? 4 : 3;
        const fs::path obstacle = pathFromUtf8(pathToUtf8(s.pdb()) + ".tmp-seabass-write");
        write(obstacle / "in the way", "x");
        const auto result = saveChanges({ratingChange(s, file, newStars)}, s.pioneerQ(), s.engineQ());
        if (result.error.isEmpty() || !result.rolledBack) {
            std::cerr << "error: \"" << result.error.toStdString() << "\" rolledBack=" << result.rolledBack << "\n";
        }
        assert(!result.error.isEmpty() && result.rolledBack);
        assert(result.error.contains("export.pdb"));
        fs::remove_all(obstacle);
        assert(fileBytes(s.pdb()) == pdbBefore && fileBytes(s.mdb()) == engineBefore);
        const Copies after = s.copiesOf(file);
        for (const auto &[format, t] : before) {
            if (after.at(format).rating != t.rating) {
                std::cerr << format << " kept the rating\n";
                assert(false && "no catalog kept the rating");
            }
        }
        std::cout << "case 6 (a failure in export.pdb, written last, rolls Engine and OneLibrary back) OK\n";
    }

    // 7. Staged twice for one track, the same id: the later one replaces
    //    the first in a session; and rating and comment are one unit.
    if (runs(7)) {
        FixtureStick s(fixture, "seabass_track_edit_ids");
        const std::string file = s.threeCatalogTrack().filePath;
        assert(ratingChange(s, file, 1)->id() == ratingChange(s, file, 4)->id());
        assert(ratingChange(s, file, 1)->id() != commentChange(s, file, "x")->id());
        assert(ratingChange(s, file, 1)->unitKeys() == commentChange(s, file, "x")->unitKeys());
        assert(ratingChange(s, file, 1)->owner() == QStringLiteral("addcue"));
        std::cout << "case 7 (ids and units) OK\n";
    }
    // 8. export.pdb spells the path in another case than OneLibrary and
    //    Engine (#103's FAT stick): an edit asked for by Engine's row
    //    reaches export.pdb too, and its comment limit comes from it.
    if (runs(8)) {
        FixtureStick s(fixture, "seabass_track_edit_case");
        const auto [track, capacity] = commentTrack(s);
        const Copies copies = s.copiesOf(track.filePath);
        const std::string stored = oneLibraryPathOf(s, track.filePath);
        const std::string upper = upperFolder(stored);
        assert(upper != stored);
        oneLibraryExec(s, "UPDATE content SET path = ? WHERE path = ?", {upper, stored});
        const std::string engineRelative =
            pathToGenericUtf8(pathFromUtf8(pathToUtf8(s.stick) + upper).lexically_relative(s.engine));
        assert(seabass::testing::sqlExec(pathToUtf8(s.mdb()), "UPDATE Track SET path = '" + engineRelative
                                                                   + "' WHERE id = " + copies.at("engine").sourceId + ";"));
        // The file as Browse names it when it shows Engine's row.
        const std::string engineFile =
            pathToUtf8((s.engine / pathFromUtf8(engineRelative)).lexically_normal());
        const TrackRows rows = findTrackRows(s.pioneerQ(), s.engineQ(), engineFile);
        assert(rows.rekordbox.state == CatalogRows::State::Listed && "export.pdb's row is found, case folded");
        assert(rows.oneLibrary.state == CatalogRows::State::Listed && rows.engine.state == CatalogRows::State::Listed);
        assert(rows.refusal().empty());
        const CommentLimit limit = commentLimitFor(s.pioneerQ(), rows);
        assert(limit.limited && limit.units == capacity.units && "the limit is export.pdb's, not none");
        const int stars = copies.at("rekordbox").rating.value_or(0) == 4 ? 2 : 4;
        const auto result = saveChanges({ratingChange(s, engineFile, stars)}, s.pioneerQ(), s.engineQ());
        assert(result.error.isEmpty());
        for (const auto &[format, t] : s.copiesOf(engineFile)) {
            assert(t.rating == std::optional<int>(stars) && "every catalog took it, export.pdb included");
        }
        std::cout << "case 8 (export.pdb spelling the path in another case is found and written) OK\n";
    }

    // 9. OneLibrary lists the file twice, in two spellings: which row is
    //    the track cannot be known, so the edit is refused when it is
    //    looked up, and one staged before that is left alone at Save, named,
    //    and nothing written (#425).
    if (runs(9)) {
        FixtureStick s(fixture, "seabass_track_edit_ambiguous");
        const std::string file = s.threeCatalogTrack().filePath;
        // Rated before it is staged: a rating set after it would leave the
        // edit alone at Save (#424) before the spellings are looked at.
        setRatings(s, file, 1, 2, 3);
        const auto staged = ratingChange(s, file, 5);
        const std::string stored = oneLibraryPathOf(s, file);
        // Another row of OneLibrary's pointed at the same file, its folder
        // in upper case.
        oneLibraryExec(s, "UPDATE content SET path = ? WHERE content_id = (SELECT min(content_id) FROM content WHERE "
                          "path <> ?)", {upperFolder(stored), stored});
        const TrackRows rows = findTrackRows(s.pioneerQ(), s.engineQ(), file);
        assert(rows.oneLibrary.state == CatalogRows::State::Ambiguous);
        assert(rows.refusal().find("more than one spelling") != std::string::npos);
        const auto result = saveChanges({staged}, s.pioneerQ(), s.engineQ());
        expectLeftAlone(result, staged->id(), false, QStringLiteral("OneLibrary lists it under more than one spelling"));
        expectRatings(s, file, 1, 2, 3);
        std::cout << "case 9 (two OneLibrary rows in two spellings: refused, left alone at Save) OK\n";
    }

    // 10. A catalog that listed the track at staging and does not at Save
    //     leaves the edit alone, saying which (#425); each catalog in turn,
    //     and every other one keeps its own, different, rating.
    if (runs(10)) {
        for (const std::string lost : {"onelibrary", "engine", "rekordbox"}) {
            FixtureStick s(fixture, "seabass_track_edit_lost_" + lost);
            const std::string file = s.threeCatalogTrack().filePath;
            // Rated before it is staged, as in case 9.
            setRatings(s, file, 1, 2, 3);
            const auto staged = ratingChange(s, file, 5);
            const Copies copies = s.copiesOf(file);
            if (lost == "onelibrary") {
                oneLibraryExec(s, "UPDATE content SET path = '/Contents/gone.mp3' WHERE content_id = "
                                  + copies.at("onelibrary").sourceId);
            } else if (lost == "engine") {
                assert(seabass::testing::sqlExec(pathToUtf8(s.mdb()), "UPDATE Track SET path = '../Contents/gone.mp3' "
                                                                       "WHERE id = " + copies.at("engine").sourceId + ";"));
            } else {
                infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(s.pdb()));
                assert(pdb.removeTrack(static_cast<uint32_t>(std::stoul(copies.at("rekordbox").sourceId))));
                assert(pdb.commit());
            }
            const std::string name = lost == "onelibrary" ? "OneLibrary" : lost == "engine" ? "Engine DJ" : "DeviceLibrary";
            const auto result = saveChanges({staged}, s.pioneerQ(), s.engineQ());
            expectLeftAlone(result, staged->id(), false, QString::fromStdString(name + " no longer lists it"));
            const Copies after = s.copiesOf(file);
            if (lost != "rekordbox") {
                assert(after.at("rekordbox").rating == std::optional<int>(1));
            }
            if (lost != "onelibrary") {
                assert(after.at("onelibrary").rating == std::optional<int>(2) && "OneLibrary is not written");
            }
            if (lost != "engine") {
                assert(after.at("engine").rating == std::optional<int>(3) && "Engine is not written");
            }
        }
        std::cout << "case 10 (a catalog losing the row between staging and Save leaves the edit alone) OK\n";
    }

    // 11. The last write fails (export.pdb's replace meets a folder) with
    //     every catalog holding a rating of its own: all three keep theirs.
    if (runs(11)) {
        FixtureStick s(fixture, "seabass_track_edit_rollback_distinct");
        const std::string file = s.threeCatalogTrack().filePath;
        setRatings(s, file, 1, 2, 3);
        const auto staged = ratingChange(s, file, 5);
        const fs::path obstacle = pathFromUtf8(pathToUtf8(s.pdb()) + ".tmp-seabass-write");
        write(obstacle / "in the way", "x");
        const auto result = saveChanges({staged}, s.pioneerQ(), s.engineQ());
        fs::remove_all(obstacle);
        assert(!result.error.isEmpty() && result.rolledBack);
        expectRatings(s, file, 1, 2, 3);
        std::cout << "case 11 (export.pdb failing last: OneLibrary and Engine, each with its own rating, put back) OK\n";
    }

    // 12. Rating and comment of one track in one save, read back in all
    //     three; and with a playlist created in the same save.
    if (runs(12)) {
        FixtureStick s(fixture, "seabass_track_edit_both");
        const auto [track, capacity] = commentTrack(s);
        const std::string file = track.filePath;
        const int stars = track.rating.value_or(0) == 3 ? 4 : 3;
        const QStringList all{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")};
        const auto result = saveChanges({ratingChange(s, file, stars), commentChange(s, file, "both"),
                                         std::make_shared<CreatePlaylistChange>(s.pioneerQ(), s.engineQ(), "Edited",
                                                                                all)},
                                        s.pioneerQ(), s.engineQ());
        if (!result.error.isEmpty()) {
            std::cerr << result.error.toStdString() << "\n";
        }
        assert(result.error.isEmpty() && result.appliedIds.size() == 3);
        expectRatingEverywhere(s, file, stars);
        expectCommentEverywhere(s, file, "both");
        bool made = false;
        for (const auto &n : infrastructure::rekordbox::PdbRowWriter(pathToUtf8(s.pdb())).playlistTree()) {
            made = made || n.name == "Edited";
        }
        assert(made && "the playlist edit in the same save landed too");
        std::cout << "case 12 (rating, comment and a playlist edit in one save) OK\n";
    }

    // 13. Twenty tracks edited in one save replace export.pdb once, not
    //     twenty times (the session's scratch copy), and a change after
    //     them that fails still rolls every one back.
    if (runs(13)) {
        const auto durableWrites = [&](int tracks, bool failLast) {
            FixtureStick s(fixture, "seabass_track_edit_batch_" + std::to_string(tracks) + (failLast ? "f" : ""));
            const auto candidates = s.inBothRekordbox();
            assert(candidates.size() >= static_cast<size_t>(tracks));
            std::vector<std::shared_ptr<PendingChange>> changes;
            std::vector<std::pair<std::string, std::optional<int>>> before;
            for (int i = 0; i < tracks; ++i) {
                const auto &t = candidates[static_cast<size_t>(i)];
                before.emplace_back(t.filePath, t.rating);
                changes.push_back(ratingChange(s, t.filePath, t.rating.value_or(0) == 5 ? 4 : 5));
            }
            if (failLast) {
                changes.push_back(std::make_shared<FailingChange>());
            }
            const std::string pdbBefore = fileBytes(s.pdb());
            infrastructure::WorkCounters::instance().reset();
            const auto result = saveChanges(changes, s.pioneerQ(), s.engineQ());
            const auto writes = infrastructure::WorkCounters::instance().snapshot().durableFileWrites;
            // The writes went to a local scratch copy of each database, put
            // onto the stick once at the end, when there were enough of them.
            std::ifstream logFile(s.stick / "Seabass" / "seabass.log");
            const std::string log((std::istreambuf_iterator<char>(logFile)), std::istreambuf_iterator<char>());
            const bool scratched = log.find("applying up to " + std::to_string(tracks)
                                            + " rekordbox update(s) to a local scratch copy")
                                   != std::string::npos;
            assert(scratched == (tracks >= 15) && "a batch goes through one scratch copy of export.pdb");
            if (failLast) {
                assert(!result.error.isEmpty() && result.rolledBack);
                assert(fileBytes(s.pdb()) == pdbBefore && "every edit before the failing one was put back");
            } else {
                assert(result.error.isEmpty() && result.appliedIds.size() == static_cast<qsizetype>(tracks));
            }
            return writes;
        };
        const auto one = durableWrites(1, false);
        const auto twenty = durableWrites(20, false);
        // Durable writes count the scratch copy's too (each change commits
        // into it, on this computer's disk): 20 there, and then one per
        // database onto the stick.
        std::cerr << "    durable writes: 1 track " << one << ", 20 tracks " << twenty << "\n";
        durableWrites(20, true);
        std::cout << "case 13 (twenty edits, one replace; a failure after them rolls all back) OK\n";
    }

    // 14. The fixture's Engine library is schema 3.x; a 2.x one is written
    //     the same way, and a cleared rating reads back as none; an Engine
    //     1.x library (m.db at its top level) is refused, not skipped.
    if (runs(14)) {
        FixtureStick s(fixture, "seabass_track_edit_schema");
        assert(sqlScalar(pathToUtf8(s.mdb()), "SELECT schemaVersionMajor FROM Information;") == 3);
        for (const bool v2 : {true, false}) {
            const fs::path root = seabass::testing::scratchRoot() / (v2 ? "seabass_track_edit_v2" : "seabass_track_edit_v1");
            fs::remove_all(root);
            const fs::path library = root / "Engine Library";
            fs::create_directories(root);
            {
                auto db = djinterop::engine::create_database(
                    pathToUtf8(library), v2 ? djinterop::engine::engine_schema::schema_2_21_2 : djinterop::engine::latest_v1_schema);
                djinterop::track_snapshot snapshot;
                snapshot.title = "Old";
                snapshot.relative_path = "../Contents/old.mp3";
                snapshot.rating = 40;
                db.create_track(snapshot);
            }
            const std::string file = pathToUtf8((library / "../Contents/old.mp3").lexically_normal());
            const QString engine = pathToQString(library);
            const TrackRows found = findTrackRows({}, engine, file);
            if (!v2) {
                const TrackRows &rows = found;
                assert(rows.engine.state == CatalogRows::State::Unwritable && !rows.refusal().empty());
                std::cout << "    Engine 1.x: refused (" << rows.refusal() << ")\n";
                fs::remove_all(root);
                continue;
            }
            assert(sqlScalar(pathToUtf8(library / "Database2" / "m.db"), "SELECT schemaVersionMajor FROM Information;") == 2);
            assert(found.engine.state == CatalogRows::State::Listed);
            for (const std::optional<int> stars : {std::optional<int>(5), std::optional<int>()}) {
                // Found again for each edit, as Browse stages it after the
                // last save: the row as staged is the row on the stick (#424).
                const TrackRows rows = findTrackRows({}, engine, file);
                auto change = std::make_shared<TrackFieldEditChange>(QString(), engine, file, "Old",
                                                                     TrackFieldValue{TrackField::Rating, stars, {}}, rows);
                assert(saveChanges({change}, {}, engine).error.isEmpty());
                infrastructure::engine::LibdjinteropEngineReader reader(pathToUtf8(library));
                const auto tracks = application::ScanLibrary(reader).execute();
                assert(tracks.size() == 1 && tracks[0].rating == stars);
            }
            fs::remove_all(root);
        }
        std::cout << "case 14 (Engine 3.x fixture, 2.x written and cleared, 1.x refused) OK\n";
    }

    // 15. An Engine 1.x library (m.db at the library folder's top
    //     level): the stick scan hands no Engine path over for it, so it
    //     is found from the stick's root; the edit is refused, at lookup
    //     and again at Save for an edit staged before it appeared.
    if (runs(15)) {
        FixtureStick s(fixture, "seabass_track_edit_engine1x");
        const std::string file = s.inBothRekordbox().front().filePath;
        fs::remove_all(s.engine);
        application::DetectedStick before;
        infrastructure::media::scanMountedRoot(pathToUtf8(s.stick), before);
        assert(before.rekordboxPath && !before.enginePath);
        const QString pioneer = QString::fromStdString(*before.rekordboxPath);
        const auto staged = std::make_shared<TrackFieldEditChange>(pioneer, QString(), file, "T",
                                                                   TrackFieldValue{TrackField::Rating, 4, {}},
                                                                   findTrackRows(pioneer, QString(), file));
        {
            auto db = djinterop::engine::create_database(pathToUtf8(s.engine), djinterop::engine::latest_v1_schema);
        }
        application::DetectedStick scanned;
        infrastructure::media::scanMountedRoot(pathToUtf8(s.stick), scanned);
        assert(scanned.rekordboxPath && !scanned.enginePath && "the scan reports no Engine path for a 1.x library");
        const QString engineFromScan = scanned.enginePath ? QString::fromStdString(*scanned.enginePath) : QString();
        const TrackRows rows = findTrackRows(QString::fromStdString(*scanned.rekordboxPath), engineFromScan, file);
        assert(rows.engine.state == CatalogRows::State::Unwritable);
        assert(rows.refusal().find("Engine 1.x") != std::string::npos);
        const std::string pdbBefore = fileBytes(s.pdb());
        const auto result = saveChanges({staged}, pioneer, engineFromScan);
        assert(!result.error.isEmpty() && result.error.contains("Engine 1.x"));
        assert(fileBytes(s.pdb()) == pdbBefore && "nothing written");
        std::cout << "case 15 (an Engine 1.x library found from the stick root: refused at lookup and at Save) OK\n";
    }

    // 16. A track only export.pdb lists: OneLibrary and Engine are not
    //     opened for writing, not backed up for it, not rewritten, even in
    //     a batch of 15 that puts export.pdb through a scratch copy; and
    //     the origin ledger is told only of what reached export.pdb.
    if (runs(16)) {
        FixtureStick s(fixture, "seabass_track_edit_pdb_only");
        // Engine's import counter level with export.pdb, as any earlier
        // Seabass save leaves a stick: every save levels it otherwise, and
        // that write is not this change's.
        {
            const auto state =
                infrastructure::engine::readRekordboxImportState(pathToUtf8(s.engine), pathToUtf8(s.pioneer));
            assert(state.error.empty());
            std::string error;
            assert(infrastructure::engine::markRekordboxLibraryImported(pathToUtf8(s.engine), state.librarySequence,
                                                                         &error));
        }
        std::vector<std::shared_ptr<PendingChange>> changes;
        std::vector<std::string> files;
        // Each catalog read once for the setup, not once a track: every
        // read decrypts OneLibrary afresh, and fifteen tracks made this
        // case 23 s of the test's 55.
        std::map<std::string, std::set<std::string>> formatsOf;
        for (const auto &t : s.readAll()) {
            if (!t.filePath.empty()) {
                formatsOf[key(t.filePath)].insert(t.format);
            }
        }
        std::map<std::string, std::string> storedOf;
        for (const auto &[id, path] : infrastructure::onelibrary::oneLibraryContentPaths(pathToUtf8(s.pioneer))) {
            storedOf[key(pathToUtf8(s.stick) + path)] = path;
        }
        std::vector<std::vector<std::string>> moves;
        for (const auto &t : s.inBothRekordbox()) {
            if (files.size() == 15) {
                break;
            }
            if (formatsOf[key(t.filePath)].count("engine")) {
                continue;
            }
            const std::string stored = storedOf.at(key(t.filePath));
            moves.push_back({"/Elsewhere" + stored, stored});
            files.push_back(t.filePath);
        }
        oneLibraryExecEach(s, "UPDATE content SET path = ? WHERE path = ?", moves);
        {
            std::map<std::string, int> listed;
            for (const auto &t : s.readAll()) {
                if (!t.filePath.empty()) {
                    ++listed[key(t.filePath)];
                }
            }
            for (const auto &f : files) {
                assert(listed[key(f)] == 1 && "export.pdb alone lists it now");
            }
        }
        for (const auto &f : files) {
            changes.push_back(ratingChange(s, f, 5));
        }
        const fs::path oneDb = pathFromUtf8(s.oneLibraryDb());
        const auto oneBefore = listing(oneDb.parent_path());
        const auto engineDump = seabass::testing::dumpDatabase(pathToUtf8(s.mdb()));
        infrastructure::WorkCounters::instance().reset();
        const auto result = saveChanges(changes, s.pioneerQ(), s.engineQ());
        assert(result.error.isEmpty());
        // Fifteen tracks OneLibrary does not list, checked against one read
        // of it for the whole save, not one copy of the database each.
        const auto opens = infrastructure::WorkCounters::instance().snapshot().encryptedDatabaseOpens;
        if (opens != 1) {
            std::cerr << "    OneLibrary opened " << opens << " times\n";
        }
        assert(opens == 1 && "one read of OneLibrary for the save");
        // OneLibrary's files byte for byte and time for time as they were
        // (export.pdb, in the same folder, was written and is left out).
        auto oneAfter = listing(oneDb.parent_path());
        auto oneBeforeNoPdb = oneBefore;
        oneAfter.erase(pathToUtf8(s.pdb()));
        oneBeforeNoPdb.erase(pathToUtf8(s.pdb()));
        if (oneAfter != oneBeforeNoPdb) {
            std::cerr << "    before:\n";
            printListing(oneBeforeNoPdb, s.stick);
            std::cerr << "    after:\n";
            printListing(oneAfter, s.stick);
            assert(false && "OneLibrary is untouched, times included");
        }
        // Engine: no track row touched. The save does write one row of it,
        // Information's import counter, because export.pdb changed and
        // Engine must be told the change was Seabass's (save_loop.cpp's
        // settleImportLevel; every save that writes export.pdb does it),
        // so the file itself changes. It is backed up once, with the save's
        // first backup (save_loop.cpp backs it up upfront when the save
        // declares export.pdb), so one Undo puts back both.
        const auto engineDiffs =
            seabass::testing::differences(engineDump, seabass::testing::dumpDatabase(pathToUtf8(s.mdb())));
        for (const auto &d : engineDiffs) {
            if (d.table != "Information") {
                seabass::testing::printDifferences(engineDiffs);
                assert(false && "only Engine's import counter changed");
            }
        }
        int engineCopies = 0;
        for (const auto &backup : result.backups) {
            infrastructure::backup::FilesystemBackupStore store(backup.backupDir.toStdString());
            for (const auto &record : store.list()) {
                for (const auto &path : record.filePaths) {
                    assert(key(path) != key(s.oneLibraryDb()) && "no backup of OneLibrary, which nothing wrote");
                    if (key(path) == key(pathToUtf8(s.mdb()))) {
                        ++engineCopies;
                    }
                }
            }
        }
        assert(engineCopies == 1 && "the Engine database is backed up once, for its import counter");
        {
            std::map<std::string, std::optional<int>> pdbRating;
            for (const auto &t : s.readAll()) {
                if (t.format == "rekordbox" && !t.filePath.empty()) {
                    pdbRating[key(t.filePath)] = t.rating;
                }
            }
            for (const auto &f : files) {
                assert(pdbRating.at(key(f)) == std::optional<int>(5));
            }
        }
        std::cout << "case 16 (a track only export.pdb lists leaves OneLibrary and Engine untouched) OK\n";
    }

    // 17. A OneLibrary-only stick: the rating lands there, and nothing is
    //     reported to the origin ledger, which records export.pdb's.
    if (runs(17)) {
        FixtureStick s(fixture, "seabass_track_edit_onelibrary_only");
        const std::string file = s.inBothRekordbox().front().filePath;
        fs::remove(s.pdb());
        fs::remove_all(s.engine);
        const auto change = std::make_shared<TrackFieldEditChange>(
            s.pioneerQ(), QString(), file, "T", TrackFieldValue{TrackField::Rating, 4, {}},
            findTrackRows(s.pioneerQ(), QString(), file));
        const auto result = saveChanges({change}, s.pioneerQ(), QString());
        assert(result.error.isEmpty());
        infrastructure::onelibrary::OneLibraryReader reader(pathToUtf8(s.pioneer));
        bool found = false;
        for (const auto &t : application::ScanLibrary(reader).execute()) {
            if (key(t.filePath) == key(file)) {
                assert(t.rating == std::optional<int>(4));
                found = true;
            }
        }
        assert(found);
        assert(change->rekordboxWrites().empty() && "export.pdb was not written, so no rekordbox rating is reported");
        std::cout << "case 17 (OneLibrary only: written, and no rekordbox write reported) OK\n";
    }

    // 18. The stick's index, read for the track details: a lookup leaves
    //     the stick byte for byte as it was, its -wal and -shm included,
    //     and how long it takes. TRACK_EDIT_MEASURE=<stick root> measures
    //     a copy of another stick the same way.
    if (runs(18)) {
        const auto measure = [](const fs::path &stick, const std::string &name) {
            const QString pioneer = pathToQString(stick / "PIONEER");
            const QString engine = fs::exists(stick / "Engine Library" / "Database2" / "m.db")
                ? pathToQString(stick / "Engine Library") : QString();
            const auto before = listing(stick);
            const auto start = std::chrono::steady_clock::now();
            const StickPathIndex index = buildStickPathIndex(pioneer, engine);
            const auto built = std::chrono::steady_clock::now();
            infrastructure::rekordbox::KaitaiRekordboxReader reader(pathToUtf8(stick / "PIONEER"));
            const auto tracks = application::ScanLibrary(reader).execute();
            const auto selectStart = std::chrono::steady_clock::now();
            int editable = 0;
            for (const auto &t : tracks) {
                const TrackRows rows = index.rowsFor(t.filePath);
                (void)index.limitFor(rows);
                editable += rows.refusal().empty() ? 1 : 0;
            }
            const auto selectEnd = std::chrono::steady_clock::now();
            const auto after = listing(stick);
            const double buildMs = std::chrono::duration<double, std::milli>(built - start).count();
            const double perSelectionUs =
                std::chrono::duration<double, std::micro>(selectEnd - selectStart).count() / std::max<size_t>(1, tracks.size());
            std::cerr << "    " << name << ": index built in " << buildMs << " ms; " << tracks.size()
                      << " export.pdb tracks answered at " << perSelectionUs << " us each, " << editable
                      << " editable\n";
            if (before != after) {
                std::cerr << "    the stick changed:\n";
                for (const auto &[path, sm] : after) {
                    const auto was = before.find(path);
                    if (was == before.end() || was->second != sm) {
                        std::cerr << "      " << pathToUtf8(pathFromUtf8(path).lexically_relative(stick)) << ": "
                                  << (was == before.end() ? std::string("new")
                                                          : "size " + std::to_string(was->second.first) + " -> "
                                                                + std::to_string(sm.first) + ", mtime "
                                                                + (was->second.second == sm.second ? "same" : "changed"))
                                  << "\n";
                    }
                }
                for (const auto &[path, sm] : before) {
                    if (!after.count(path)) {
                        std::cerr << "      " << pathToUtf8(pathFromUtf8(path).lexically_relative(stick)) << ": removed\n";
                    }
                }
            }
            return before == after;
        };
        if (const char *other = std::getenv("TRACK_EDIT_MEASURE")) {
            const fs::path copy = seabass::testing::scratchRoot() / "seabass_track_edit_measure";
            fs::remove_all(copy);
            for (const char *part : {"PIONEER/rekordbox", "Engine Library/Database2"}) {
                fs::create_directories(copy / part);
                for (const auto &entry : fs::directory_iterator(pathFromUtf8(other) / part)) {
                    if (entry.is_regular_file()) {
                        fs::copy_file(entry.path(), copy / part / entry.path().filename(),
                                      fs::copy_options::overwrite_existing);
                    }
                }
            }
            const bool unchanged = measure(copy, std::string("copy of ") + other);
            std::cerr << "    " << (unchanged ? "unchanged" : "CHANGED") << " by the lookup\n";
            fs::remove_all(copy);
            return unchanged ? 0 : 1;
        }
        FixtureStick s(fixture, "seabass_track_edit_index");
        assert(!infrastructure::isWalModeSqlite(s.mdb()) && "the fixture's m.db keeps a rollback journal");
        // OneLibrary as rekordbox leaves it while it has it open: in WAL
        // mode, with a row only its -wal holds. Made here, on the copy, so
        // the test owns its precondition: a connection is held open with
        // checkpoints off, and one row's path is moved in it.
        const fs::path wal = pathFromUtf8(s.oneLibraryDb() + "-wal");
        {
            infrastructure::onelibrary::SqlCipherLibrary lib;
            auto held = std::make_unique<infrastructure::onelibrary::SqlCipherDb>(lib, s.oneLibraryDb(), false);
            held->exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(s.oneLibraryDb()));
            {
                infrastructure::onelibrary::SqlCipherStatement mode(*held, "PRAGMA journal_mode;");
                assert(mode.step() && mode.columnText(0) == "wal" && "OneLibrary is in WAL mode");
            }
            held->exec("PRAGMA wal_autocheckpoint = 0;");
            held->exec("UPDATE content SET path = '/Contents/only-in-the-wal.mp3' WHERE content_id = "
                       "(SELECT min(content_id) FROM content);");
            std::error_code ec;
            assert(fs::is_regular_file(wal, ec) && fs::file_size(wal, ec) > 0 && "the moved row is in the -wal");
            const StickPathIndex fromWal = buildStickPathIndex(s.pioneerQ(), s.engineQ());
            assert(fromWal.rowsFor(pathToUtf8(s.stick / "Contents" / "only-in-the-wal.mp3")).oneLibrary.state
                       == CatalogRows::State::Listed
                   && "the index reads the row the -wal holds");
            assert(measure(s.stick, pathToUtf8(fixture.filename()) + ", OneLibrary with a -wal")
                   && "a lookup leaves the stick as it was");
            held.reset();
        }
        // OneLibrary with no -wal or -shm beside it (the held connection,
        // closed, checkpointed the -wal into the database), and Engine's
        // m.db switched to WAL mode: still untouched, and still read whole.
        fs::remove(wal);
        fs::remove(pathFromUtf8(s.oneLibraryDb() + "-shm"));
        // A path Engine lists, read before the switch: once m.db is in
        // WAL mode with no -wal beside it (the switch's connection took
        // the -wal with it when it closed), macOS's SQLite cannot open
        // it read-only in place, which is the very case the index reads
        // from a copy for (database_read_copy.hpp).
        const auto engineRows = infrastructure::engine::engineTrackPaths(pathToUtf8(s.engine));
        assert(!engineRows.empty());
        assert(seabass::testing::sqlExec(pathToUtf8(s.mdb()), "PRAGMA journal_mode=WAL;"));
        assert(infrastructure::isWalModeSqlite(s.mdb()) && "m.db is in WAL mode now");
        assert(!fs::exists(pathFromUtf8(pathToUtf8(s.mdb()) + "-wal")) && "and has no -wal beside it");
        const auto walIndex = buildStickPathIndex(s.pioneerQ(), s.engineQ());
        const std::string engineFile =
            pathToUtf8((s.engine / pathFromUtf8(engineRows.front().second)).lexically_normal());
        assert(walIndex.rowsFor(engineFile).engine.state == CatalogRows::State::Listed && "WAL m.db read whole");
        // Still none: the index read the copy, not the stick. Were a
        // -wal here now, the measurement below would copy it and never
        // meet the bare-copy case the index reads from a copy for.
        assert(!fs::exists(pathFromUtf8(pathToUtf8(s.mdb()) + "-wal")) && "the index build wrote no -wal");
        assert(measure(s.stick, "the same, OneLibrary without a -wal and m.db in WAL mode")
               && "a lookup leaves a WAL-mode m.db and a -wal-less OneLibrary as they were");
        // A copy a crashed run left in the temporary folder goes when the
        // index is next read; anything else there, and a copy made since
        // this process started, stays.
        const fs::path sharedTemp = fs::temp_directory_path();
        // The folder is this case's own, not the one every Seabass process on
        // the machine shares: a second process started after `fresh` was
        // made sweeps that one and takes `fresh` with it (#235).
        const fs::path temp = testing::scratchRoot() / "case-18-temp";
        fs::remove_all(temp);
        fs::create_directories(temp);
        const QByteArray oldTmpdir = qgetenv("TMPDIR");
#ifdef _WIN32
        // Windows takes its temporary folder from TMP, then TEMP, and never
        // from TMPDIR (testshark_t73_test.cpp says the same).
        const QByteArray oldTmp = qgetenv("TMP");
        const QByteArray oldTemp = qgetenv("TEMP");
        qputenv("TMP", QByteArray::fromStdString(pathToUtf8(temp)));
        qputenv("TEMP", QByteArray::fromStdString(pathToUtf8(temp)));
#endif
        qputenv("TMPDIR", QByteArray::fromStdString(pathToUtf8(temp)));
        // Asked of the filesystem: Windows ends this path in a backslash.
        assert(fs::equivalent(fs::temp_directory_path(), temp) && "the case's own temporary folder is in use");
        const fs::path stale = temp / (std::string(infrastructure::ReadCopyPrefix) + "left-by-a-crash");
        const fs::path fresh = temp / (std::string(infrastructure::ReadCopyPrefix) + "made-just-now");
        const fs::path other = temp / "seabass-something-else";
        // Owner-tagged, as copies are named now: one whose process still
        // runs (this one, made an hour "ago", as another Seabass started
        // earlier would have) stays whatever its age; one whose process is
        // gone goes.
        const fs::path live = temp
            / (std::string(infrastructure::ReadCopyPrefix) + infrastructure::readCopyOwnerTag() + "1-0");
        const fs::path orphan = temp / (std::string(infrastructure::ReadCopyPrefix) + "999999999-12345-1-0");
        assert(!infrastructure::system::isProcessAlive(999999999, 12345) && "no such process");
        for (const auto &dir : {stale, fresh, other, live, orphan}) {
            fs::create_directories(dir / "rekordbox");
        }
        for (const auto &dir : {stale, other, live}) {
            // Through Windows under MinGW, whose last_write_time() cannot set a
            // folder's time ("Permission denied", #218).
            infrastructure::setLastWriteTime(dir, infrastructure::readCopiesSince() - std::chrono::hours(1));
        }
        // A second Seabass process started after `fresh` was made sweeps the
        // shared temporary folder and takes it (#235): run one, pointed at
        // the shared folder, and watch it take a copy left there.
        const fs::path swept =
            sharedTemp / (std::string(infrastructure::ReadCopyPrefix) + "swept-by-the-second-process");
        fs::create_directories(swept / "rekordbox");
        {
            QProcess sweeper;
            QProcessEnvironment sweeperEnv = QProcessEnvironment::systemEnvironment();
            sweeperEnv.insert(QStringLiteral("TMPDIR"), pathToQString(sharedTemp));
#ifdef _WIN32
            // Windows takes its temporary folder from TMP, then TEMP, and
            // never from TMPDIR (testshark_t73_test.cpp says the same).
            sweeperEnv.insert(QStringLiteral("TMP"), pathToQString(sharedTemp));
            sweeperEnv.insert(QStringLiteral("TEMP"), pathToQString(sharedTemp));
#endif
            sweeper.setProcessEnvironment(sweeperEnv);
            sweeper.start(QCoreApplication::applicationFilePath(), {QStringLiteral("--sweep-stale-read-copies")});
            assert(sweeper.waitForStarted(seabass::tests::HangLimitMs) && "the second process started");
            assert(sweeper.waitForFinished(seabass::tests::HangLimitMs) && sweeper.exitCode() == 0 && "it ran the sweep");
        }
        assert(!fs::exists(swept) && "the second process took the copy left in the shared folder");
        (void)buildStickPathIndex(s.pioneerQ(), s.engineQ());
        assert(!fs::exists(stale) && "an untagged copy older than this process is removed");
        assert(!fs::exists(orphan) && "a copy whose process is gone is removed");
        assert(fs::exists(live) && "a copy a running process owns stays, however old");
        assert(fs::exists(fresh) && fs::exists(other) && "nothing else is");
        fs::remove_all(fresh);
        fs::remove_all(other);
        fs::remove_all(live);
        if (oldTmpdir.isNull()) {
            qunsetenv("TMPDIR");
        } else {
            qputenv("TMPDIR", oldTmpdir);
        }
#ifdef _WIN32
        if (oldTmp.isNull()) {
            qunsetenv("TMP");
        } else {
            qputenv("TMP", oldTmp);
        }
        if (oldTemp.isNull()) {
            qunsetenv("TEMP");
        } else {
            qputenv("TEMP", oldTemp);
        }
#endif
        fs::remove_all(temp);
        std::cout << "case 18 (reading the stick's index changes no file on it) OK\n";
    }

    // 19. The index tells whether the catalogs agree on a track's comment
    //     (#108): all three the same, they do; OneLibrary's another, they
    //     do not, and the comment shown, staged, goes to all three. Blanks
    //     at either end are no disagreement.
    if (runs(19)) {
        FixtureStick s(fixture, "seabass_track_edit_disagree");
        const auto [track, capacity] = commentTrack(s);
        const std::string file = track.filePath;
        assert(saveChanges({commentChange(s, file, "agreed")}, s.pioneerQ(), s.engineQ()).error.isEmpty());
        assert(!buildStickPathIndex(s.pioneerQ(), s.engineQ()).rowsFor(file).commentsDisagree());
        const std::string stored = oneLibraryPathOf(s, file);
        oneLibraryExec(s, "UPDATE content SET djComment = ? WHERE path = ?", {"  agreed ", stored});
        assert(!buildStickPathIndex(s.pioneerQ(), s.engineQ()).rowsFor(file).commentsDisagree()
               && "blanks at either end are no disagreement");
        oneLibraryExec(s, "UPDATE content SET djComment = ? WHERE path = ?", {"something else", stored});
        const TrackRows rows = buildStickPathIndex(s.pioneerQ(), s.engineQ()).rowsFor(file);
        assert(rows.commentsDisagree());
        assert(rows.oneLibrary.comments == std::vector<std::string>{"something else"});
        assert(saveChanges({commentChange(s, file, "agreed")}, s.pioneerQ(), s.engineQ()).error.isEmpty());
        expectCommentEverywhere(s, file, "agreed");
        assert(!buildStickPathIndex(s.pioneerQ(), s.engineQ()).rowsFor(file).commentsDisagree());
        std::cout << "case 19 (the index tells when the catalogs disagree on a comment) OK\n";
    }

    // 20. #415: a catalog that cannot be looked at is not a missing one. No
    //     edit is staged against the others only.
    if (runs(20)) {
        for (const bool engine : {true, false}) {
            FixtureStick s(fixture, "seabass_track_edit_unlookable");
            if (!seabass::testing::makeUnlookable(engine ? s.mdb() : s.pdb())) {
                break;
            }
            bool refused = false;
            try {
                buildStickPathIndex(s.pioneerQ(), s.engineQ());
            } catch (const std::exception &) {
                refused = true;
            }
            assert(refused && "the catalog that will not answer is named, not left out");
        }
        std::cout << "case 20 (a catalog that cannot be looked at stops the edit) OK\n";
    }

    // 21. #424: a rating or comment staged, then the stick goes into a
    //     player, which rates the track (or its comment changes) in one
    //     catalog. At Save the edit is left alone with a note naming the
    //     field, and every catalog keeps what it has now; chosen again, it
    //     writes. A catalog that now holds the very value staged is no
    //     reason to leave it alone.
    if (runs(21)) {
        const auto notesOf = [](const SaveLoopResult &r) { return r.notes.join(QLatin1Char(' ')); };
        for (const char *where : {"rekordbox", "onelibrary", "engine"}) {
            FixtureStick s(fixture, std::string("seabass_track_edit_since_staged_") + where);
            const std::string file = s.threeCatalogTrack().filePath;
            setRatings(s, file, 2, 2, 2);
            const auto change = ratingChange(s, file, 5);
            const int pdb = std::string(where) == "rekordbox" ? 4 : 2;
            const int one = std::string(where) == "onelibrary" ? 4 : 2;
            const int engine = std::string(where) == "engine" ? 4 : 2;
            setRatings(s, file, pdb, one, engine);
            const auto result = saveChanges({change}, s.pioneerQ(), s.engineQ());
            if (!result.error.isEmpty() || result.leftAloneIds != QStringList{change->id()}
                || !notesOf(result).contains(QStringLiteral(" was left alone: its rating changed"))) {
                std::cerr << where << ": error \"" << result.error.toStdString() << "\", left alone "
                          << result.leftAloneIds.size() << ", notes \"" << notesOf(result).toStdString() << "\"\n";
                assert(false && "a rating the player set after staging leaves the edit alone, with a note");
            }
            assert(result.changedSinceStagedIds == QStringList{change->id()} && "the page can offer it again (#425)");
            expectRatings(s, file, pdb, one, engine);
            // Chosen anew from what the stick holds now, a second save
            // writes: nothing of the first save's reading is kept.
            const auto again = ratingChange(s, file, 5);
            const auto second = saveChanges({again}, s.pioneerQ(), s.engineQ());
            assert(second.error.isEmpty() && second.leftAloneIds.isEmpty()
                   && second.appliedIds == QStringList{again->id()} && "the edit chosen anew writes");
            expectRatingEverywhere(s, file, 5);
        }
        {
            FixtureStick s(fixture, "seabass_track_edit_since_staged_target");
            const std::string file = s.threeCatalogTrack().filePath;
            setRatings(s, file, 2, 2, 2);
            const auto change = ratingChange(s, file, 5);
            setRatings(s, file, 2, 5, 2);
            const auto result = saveChanges({change}, s.pioneerQ(), s.engineQ());
            assert(result.error.isEmpty() && result.leftAloneIds.isEmpty()
                   && result.appliedIds == QStringList{change->id()} && "the staged value is no change");
            expectRatingEverywhere(s, file, 5);
        }
        {
            FixtureStick s(fixture, "seabass_track_edit_since_staged_comment");
            const auto [track, capacity] = commentTrack(s);
            const std::string file = track.filePath;
            assert(saveChanges({commentChange(s, file, "as staged")}, s.pioneerQ(), s.engineQ()).error.isEmpty());
            const auto change = commentChange(s, file, "ours");
            oneLibraryExec(s, "UPDATE content SET djComment = ? WHERE path = ?", {"theirs", oneLibraryPathOf(s, file)});
            const auto result = saveChanges({change}, s.pioneerQ(), s.engineQ());
            assert(result.error.isEmpty() && result.leftAloneIds == QStringList{change->id()}
                   && notesOf(result).contains(QStringLiteral(" was left alone: its comment changed")));
            const TrackRows rows = buildStickPathIndex(s.pioneerQ(), s.engineQ()).rowsFor(file);
            assert(rows.oneLibrary.comments == std::vector<std::string>{"theirs"} && "the player's comment stays");
            assert(s.copiesOf(file).at("rekordbox").comment == "as staged" && "nothing else was written");
        }
        std::cout << "case 21 (a rating or comment changed on the stick after staging is left alone) OK\n";
    }

    // 22. #425: a library lists the file in another row than when the edit
    //     was staged (a re-export numbered it anew), or lists it only now:
    //     what it holds there was not shown, so nothing is written, and the
    //     page can offer the edit again.
    if (runs(22)) {
        {
            FixtureStick s(fixture, "seabass_track_edit_renumbered");
            const std::string file = s.threeCatalogTrack().filePath;
            setRatings(s, file, 1, 2, 3);
            const auto staged = ratingChange(s, file, 5);
            const std::string id = s.copiesOf(file).at("onelibrary").sourceId;
            const std::string stored = oneLibraryPathOf(s, file);
            // Another row of OneLibrary's is the file's now, rated otherwise.
            oneLibraryExec(s, "UPDATE content SET path = '/Contents/moved-away.mp3' WHERE content_id = " + id);
            oneLibraryExec(s, "UPDATE content SET rating = 4, path = ? WHERE content_id = (SELECT min(content_id) FROM "
                              "content WHERE content_id <> " + id + ")", {stored});
            assert(s.oneLibraryRating(file) == std::optional<std::int64_t>(4));
            const auto result = saveChanges({staged}, s.pioneerQ(), s.engineQ());
            expectLeftAlone(result, staged->id(), true, QStringLiteral("OneLibrary lists it differently"));
            expectRatings(s, file, 1, 4, 3);
        }
        {
            FixtureStick s(fixture, "seabass_track_edit_newly_listed");
            const std::string file = s.threeCatalogTrack().filePath;
            setRatings(s, file, 1, 2, 3);
            const std::string id = s.copiesOf(file).at("engine").sourceId;
            const std::string path = seabass::testing::sqlRows(pathToUtf8(s.mdb()), "SELECT path FROM Track WHERE id = "
                                                                                       + id + ";").at(0)[0];
            const auto setPath = [&](const std::string &to) {
                assert(seabass::testing::sqlExec(pathToUtf8(s.mdb()),
                                                 "UPDATE Track SET path = '" + to + "' WHERE id = " + id + ";"));
            };
            setPath("../Contents/not-yet.mp3");
            const auto staged = ratingChange(s, file, 5);
            setPath(path);
            const auto result = saveChanges({staged}, s.pioneerQ(), s.engineQ());
            expectLeftAlone(result, staged->id(), true, QStringLiteral("Engine DJ lists it differently"));
            expectRatings(s, file, 1, 2, 3);
        }
        std::cout << "case 22 (a library listing the file in another row leaves the edit alone) OK\n";
    }

    // 23. #425: OneLibrary's rating became one Seabass cannot read (text, or
    //     more than 5 stars) after the edit was staged. That is not "no
    //     rating": the edit is left alone and not offered again as a change
    //     that can be shown. Rated again by the user, it writes.
    if (runs(23)) {
        for (const std::string stored : {"'four'", "9", "-1"}) {
            FixtureStick s(fixture, "seabass_track_edit_unreadable_rating");
            const std::string file = s.threeCatalogTrack().filePath;
            const std::string path = oneLibraryPathOf(s, file);
            setRatings(s, file, 2, 2, 2);
            assert(findTrackRows(s.pioneerQ(), s.engineQ(), file).oneLibrary.ratingsReadable);
            const auto staged = ratingChange(s, file, 5);
            oneLibraryExec(s, "UPDATE content SET rating = " + stored + " WHERE path = ?", {path});
            const auto left = s.oneLibraryRating(file);
            const auto result = saveChanges({staged}, s.pioneerQ(), s.engineQ());
            expectLeftAlone(result, staged->id(), false,
                            QStringLiteral("T was left alone: OneLibrary holds a rating for it that Seabass cannot read. "
                                           "Look at it again on this page and choose anew."));
            assert(s.oneLibraryRating(file) == left && left != std::optional<std::int64_t>(5));
            const Copies copies = s.copiesOf(file);
            assert(copies.at("rekordbox").rating == std::optional<int>(2) && copies.at("engine").rating == std::optional<int>(2)
                   && "nothing else was written");
            const TrackRows rows = findTrackRows(s.pioneerQ(), s.engineQ(), file);
            assert(!rows.oneLibrary.ratingsReadable && rows.rekordbox.ratingsReadable && rows.engine.ratingsReadable);
            const auto again = ratingChange(s, file, 5);
            assert(saveChanges({again}, s.pioneerQ(), s.engineQ()).appliedIds == QStringList{again->id()});
            expectRatingEverywhere(s, file, 5);
        }
        std::cout << "case 23 (a OneLibrary rating that cannot be read is not no rating) OK\n";
    }

    // 24. As 22, by a change earlier in the same save: the look before the
    //     save still found each library as it was when the edit was staged. A
    //     library that gained the file, and one that lost it, though
    //     OneLibrary is written before it. The rest of the save goes on.
    if (runs(24)) {
        {
            FixtureStick s(fixture, "seabass_track_edit_listed_in_this_save");
            const std::string file = s.threeCatalogTrack().filePath;
            setRatings(s, file, 1, 2, 3);
            oneLibraryExec(s, "UPDATE content SET path = '/Contents/not-yet.mp3' WHERE content_id = "
                                  + s.copiesOf(file).at("onelibrary").sourceId);
            const auto staged = ratingChange(s, file, 5);
            const auto earlier = std::make_shared<EarlierChange>(QStringLiteral("onelibrary"), [&](SaveContext &ctx) {
                ctx.backupOnce(s.oneLibraryDb(), "test");
                const int moved = sharedOneLibraryWriter(ctx, pathToUtf8(s.pioneer))
                                      .setTrackPath(pathToUtf8(s.stick / "Contents" / "not-yet.mp3"), file);
                assert(moved == 1 && "OneLibrary lists the file now");
                (void)moved;
            });
            const auto result = saveChanges({earlier, staged}, s.pioneerQ(), s.engineQ());
            expectLeftAlone(result, staged->id(), true, QStringLiteral("OneLibrary lists it differently"));
            expectRatings(s, file, 1, 2, 3);
        }
        {
            FixtureStick s(fixture, "seabass_track_edit_gone_in_this_save");
            const std::string file = s.threeCatalogTrack(0).filePath;
            const std::string other = s.threeCatalogTrack(1).filePath;
            setRatings(s, file, 1, 2, 3);
            setRatings(s, other, 1, 2, 3);
            const std::int64_t id = std::stoll(s.copiesOf(file).at("engine").sourceId);
            const auto staged = ratingChange(s, file, 5);
            const auto lands = ratingChange(s, other, 5);
            const auto earlier = std::make_shared<EarlierChange>(QStringLiteral("engine"), [&](SaveContext &ctx) {
                FormatWriteSession &session = sharedFormatWriteSession(ctx, "engine", pathToUtf8(s.engine), 1, "test");
                std::string error;
                const int removed = infrastructure::engine::removeEngineTrackRows(
                    pathToUtf8(pathFromUtf8(session.writeRoot()) / "Database2" / "m.db"), {id}, &error);
                assert(removed == 1 && "Engine's row is gone");
                (void)removed;
                session.noteItemApplied();
            });
            const auto result = saveChanges({earlier, staged, lands}, s.pioneerQ(), s.engineQ());
            expectLeftAlone(result, staged->id(), false, QStringLiteral("Engine DJ no longer lists it"));
            const Copies now = s.copiesOf(file);
            assert(!now.count("engine"));
            assert(now.at("rekordbox").rating == std::optional<int>(1) && now.at("onelibrary").rating == std::optional<int>(2)
                   && "nothing of the edit is written, OneLibrary first as it goes");
            assert(staged->rekordboxWrites().empty());
            expectRatingEverywhere(s, other, 5);
        }
        std::cout << "case 24 (a library that gains or loses the file earlier in the save leaves the edit alone) OK\n";
    }

    // 25. A change earlier in the save takes the room for a comment: that
    //     edit alone is left, with nothing of it in OneLibrary or Engine,
    //     which are written first, and the rest of the save goes on.
    if (runs(25)) {
        FixtureStick s(fixture, "seabass_track_edit_room_in_this_save");
        const auto [track, capacity] = commentTrack(s);
        const std::string file = track.filePath;
        assert(saveChanges({commentChange(s, file, "before")}, s.pioneerQ(), s.engineQ()).error.isEmpty());
        const CommentLimit limit = commentLimitFor(s.pioneerQ(), findTrackRows(s.pioneerQ(), s.engineQ(), file));
        assert(limit.units > 1000);
        const auto staged = commentChange(s, file, std::string(limit.units, 'u'));
        const auto rated = ratingChange(s, file, 5);
        const auto earlier = std::make_shared<EarlierChange>(QStringLiteral("rekordbox"), [&](SaveContext &ctx) {
            FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pathToUtf8(s.pioneer), 3, "test");
            testing::leaveNoRoomForANewTrackPage(pathFromUtf8(session.writeRoot()) / "rekordbox" / "export.pdb");
            session.noteItemApplied();
        });
        const auto result = saveChanges({earlier, staged, rated}, s.pioneerQ(), s.engineQ());
        expectLeftAlone(result, staged->id(), false,
                        QStringLiteral("T was left alone: its new comment can no longer be written. DeviceLibrary now has "
                                       "room for "));
        expectCommentEverywhere(s, file, "before");
        assert(staged->rekordboxWrites().empty());
        expectRatingEverywhere(s, file, 5);
        std::cout << "case 25 (a comment whose room went earlier in the save is left alone) OK\n";
    }

    // 26. A genre (#370) set, set again in other capitals, cleared and set
    //     anew lands in all three catalogs and every reader reads it back;
    //     the change says it wrote the file's genre (for the record's
    //     companion), and the genre alone for the record's mark.
    if (runs(26)) {
        FixtureStick s(fixture, "seabass_track_edit_genre");
        const std::string file = s.threeCatalogTrack().filePath;
        const std::string utf8 = "D\xc3\xbcster \xe9\x9f\xb3\xe6\xa5\xbd";
        for (const std::string &genre : {std::string("Deep House"), std::string("deep house"), std::string(), utf8}) {
            const auto change = genreChange(s, file, genre);
            assert(change->id() == trackFieldChangeId(TrackField::Genre, file));
            assert(change->genresWritten().empty() && "nothing before the save");
            const auto result = saveChanges({change}, s.pioneerQ(), s.engineQ());
            if (!result.error.isEmpty()) {
                std::cerr << result.error.toStdString() << "\n";
            }
            assert(result.error.isEmpty() && result.appliedIds == QStringList{change->id()});
            expectGenreEverywhere(s, file, genre);
            assert(change->genresWritten() == std::vector<std::string>{file});
            const auto writes = change->rekordboxWrites();
            assert(writes.size() == 1 && writes[0].filePath == file && writes[0].genre == genre && !writes[0].rating
                   && !writes[0].comment && "the genre for the record's mark, and no rating or comment");
        }
        assert(genreChange(s, file, "x")->description() == QStringLiteral("Set the genre of \"T\" to \"x\""));
        assert(genreChange(s, file, "")->description() == QStringLiteral("Clear the genre of \"T\""));
        std::cout << "case 26 (a genre set, recased, cleared and set again in all three catalogs) OK\n";
    }

    // 27. A genre changed on the stick after it was staged (a player, a
    //     re-export) is left alone and named, with nothing written; one
    //     that now holds the very genre staged is no reason to.
    if (runs(27)) {
        const auto notesOf = [](const SaveLoopResult &r) { return r.notes.join(QLatin1Char(' ')); };
        FixtureStick s(fixture, "seabass_track_edit_genre_since_staged");
        const std::string file = s.threeCatalogTrack().filePath;
        assert(saveChanges({genreChange(s, file, "Staged On")}, s.pioneerQ(), s.engineQ()).error.isEmpty());
        const std::string pdbBefore = fileBytes(s.pdb());
        const auto change = genreChange(s, file, "Ours");
        const std::string engineId = s.copiesOf(file).at("engine").sourceId;
        assert(seabass::testing::sqlExec(pathToUtf8(s.mdb()),
                                         "UPDATE Track SET genre = 'staged on' WHERE id = " + engineId + ";"));
        const auto result = saveChanges({change}, s.pioneerQ(), s.engineQ());
        if (!result.error.isEmpty() || result.leftAloneIds != QStringList{change->id()}
            || !notesOf(result).contains(QStringLiteral(" was left alone: its genre changed"))) {
            std::cerr << "error \"" << result.error.toStdString() << "\", notes \"" << notesOf(result).toStdString()
                      << "\"\n";
            assert(false && "a genre recased on the stick after staging leaves the edit alone");
        }
        assert(result.changedSinceStagedIds == QStringList{change->id()});
        assert(change->genresWritten().empty() && "nothing written, nothing said written");
        assert(fileBytes(s.pdb()) == pdbBefore);
        assert(s.copiesOf(file).at("engine").genre == "staged on" && s.copiesOf(file).at("onelibrary").genre == "Staged On");
        // The very genre staged, set on the stick since: written all the same.
        const auto target = genreChange(s, file, "Target");
        assert(seabass::testing::sqlExec(pathToUtf8(s.mdb()), "UPDATE Track SET genre = 'Target' WHERE id = " + engineId + ";"));
        const auto second = saveChanges({target}, s.pioneerQ(), s.engineQ());
        assert(second.error.isEmpty() && second.leftAloneIds.isEmpty());
        expectGenreEverywhere(s, file, "Target");
        std::cout << "case 27 (a genre changed on the stick after staging is left alone) OK\n";
    }

    // 28. OneLibrary names a genre for the track that it has no row for, or
    //     export.pdb does, after the edit was staged: what the edit would
    //     write over is not known, so it is left alone with a note.
    if (runs(28)) {
        for (const bool pdbSide : {false, true}) {
            FixtureStick s(fixture, pdbSide ? "seabass_track_edit_genre_unread_pdb" : "seabass_track_edit_genre_unread");
            const std::string file = s.threeCatalogTrack().filePath;
            const Copies copies = s.copiesOf(file);
            const auto change = genreChange(s, file, "Ours");
            assert(change->genresWritten().empty());
            if (pdbSide) {
                // A genre_id no genres row has, put in the row by hand: the
                // track row (subtype 0x24, id at 72) given genre_id 9999 at 60.
                const auto id = static_cast<uint32_t>(std::stoul(copies.at("rekordbox").sourceId));
                {
                    infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(s.pdb()));
                    assert(pdb.setTrackGenre(id, "Doomed"));
                    assert(pdb.commit());
                }
                std::string bytes = fileBytes(s.pdb());
                const auto u4 = [&](std::size_t at) {
                    std::uint32_t v = 0;
                    for (int i = 3; i >= 0; --i) {
                        v = (v << 8) | static_cast<unsigned char>(bytes[at + static_cast<std::size_t>(i)]);
                    }
                    return v;
                };
                std::size_t row = std::string::npos;
                for (std::size_t at = 0; at + 76 <= bytes.size(); ++at) {
                    if (bytes[at] == '\x24' && bytes[at + 1] == '\0' && u4(at + 72) == id && u4(at + 60) != 0) {
                        assert(row == std::string::npos && "one row matches");
                        row = at;
                    }
                }
                assert(row != std::string::npos);
                bytes[row + 60] = '\x0f';
                bytes[row + 61] = '\x27';
                bytes[row + 62] = '\0';
                bytes[row + 63] = '\0';
                write(s.pdb(), bytes);
            } else {
                oneLibraryExec(s, "UPDATE content SET genre_id = 999999 WHERE content_id = " + copies.at("onelibrary").sourceId);
            }
            const TrackRows now = buildStickPathIndex(s.pioneerQ(), s.engineQ()).rowsFor(file);
            assert(!(pdbSide ? now.rekordbox.genresReadable : now.oneLibrary.genresReadable));
            const auto result = saveChanges({change}, s.pioneerQ(), s.engineQ());
            const QString unreadNote = QStringLiteral("T was left alone: Seabass can't read the genres in %1. "
                                                      "Set the genre in rekordbox and export the stick again.")
                                           .arg(pdbSide ? QStringLiteral("export.pdb") : QStringLiteral("exportLibrary.db"));
            expectLeftAlone(result, change->id(), false, unreadNote);
            assert(change->genresWritten().empty());
            assert(s.copiesOf(file).at("engine").genre != "Ours");
            // Built after the genre became unreadable (R2-S2): left alone
            // the same, never written over.
            const auto late = genreChange(s, file, "Ours");
            const auto lateResult = saveChanges({late}, s.pioneerQ(), s.engineQ());
            expectLeftAlone(lateResult, late->id(), false, unreadNote);
            assert(late->genresWritten().empty() && s.copiesOf(file).at("engine").genre != "Ours");
        }
        std::cout << "case 28 (a genre a library cannot read leaves the edit alone) OK\n";
    }

    // 29. Undo Last Save puts all three back byte for byte after a genre
    //     that made new genre rows in export.pdb and OneLibrary. This
    //     fixture has no record of the rekordbox side, so the save writes
    //     neither record nor companion; genres_after_commit_test case 24
    //     checks those two back byte for byte after the same edit.
    if (runs(29)) {
        FixtureStick s(fixture, "seabass_track_edit_genre_undo");
        const std::string file = s.threeCatalogTrack().filePath;
        {
            const auto state = infrastructure::engine::readRekordboxImportState(pathToUtf8(s.engine), pathToUtf8(s.pioneer));
            assert(state.error.empty());
            std::string error;
            assert(infrastructure::engine::markRekordboxLibraryImported(pathToUtf8(s.engine), state.librarySequence,
                                                                         &error));
        }
        const std::string pdbBefore = fileBytes(s.pdb());
        const std::string engineBefore = fileBytes(s.mdb());
        const std::string oneBefore = fileBytes(pathFromUtf8(s.oneLibraryDb()));
        const Copies before = s.copiesOf(file);
        const auto saved = saveChanges({genreChange(s, file, "A Genre Nobody Had")}, s.pioneerQ(), s.engineQ());
        assert(saved.error.isEmpty());
        assert(!fs::exists(s.stick / "Seabass" / "rekordbox-baseline.tsv.gz")
               && !fs::exists(s.stick / "Seabass" / "rekordbox-baseline-more.tsv.gz") && "no record here, as said");
        expectGenreEverywhere(s, file, "A Genre Nobody Had");
        assert(fileBytes(s.pdb()) != pdbBefore);
        const auto undone = undoSave(saved, s.pioneerQ(), s.engineQ());
        assert(undone.error.isEmpty());
        assert(fileBytes(s.pdb()) == pdbBefore && "export.pdb is back byte for byte, its new genres row gone");
        assert(fileBytes(s.mdb()) == engineBefore && "m.db is back byte for byte");
        assert(fileBytes(pathFromUtf8(s.oneLibraryDb())) == oneBefore && "exportLibrary.db is back byte for byte");
        const Copies after = s.copiesOf(file);
        for (const auto &[format, t] : before) {
            assert(after.at(format).genre == t.genre);
        }
        std::cout << "case 29 (Undo Last Save puts a genre edit back in all three) OK\n";
    }

    // 30. A genre longer than Seabass writes (MaxGenreLength, #370 S1),
    //     here one that fits no export.pdb page at all: left alone and
    //     named at Save, before any library is written, so the rating
    //     staged with it is saved. One at the cap is written everywhere.
    if (runs(30)) {
        FixtureStick s(fixture, "seabass_track_edit_genre_too_long");
        const std::string file = s.threeCatalogTrack().filePath;
        const std::string other = s.threeCatalogTrack(1).filePath;
        std::string tooLong;
        for (int i = 0; i < 2100; ++i) {
            tooLong += "\xc3\xa9";  // é: 4200 bytes in export.pdb's UTF-16, more than a page
        }
        assert(genreTooLong(tooLong));
        const std::string engineBefore = fileBytes(s.mdb());
        const auto genre = genreChange(s, file, tooLong);
        const auto rating = ratingChange(s, other, 5);
        const auto result = saveChanges({genre, rating}, s.pioneerQ(), s.engineQ());
        expectLeftAlone(result, genre->id(), false,
                        QStringLiteral("T was left alone: its new genre is longer than 255 characters"));
        if (!result.appliedIds.contains(rating->id())) {
            std::cerr << "applied: " << result.appliedIds.join(QLatin1Char(',')).toStdString() << "\n";
            assert(false && "the rating staged with it is saved");
        }
        expectRatingEverywhere(s, other, 5);
        assert(genre->genresWritten().empty());
        for (const auto &[format, t] : s.copiesOf(file)) {
            assert(t.genre != tooLong);
        }
        std::string atCap;
        for (int i = 0; i < MaxGenreLength; ++i) {
            atCap += "\xc3\xa9";
        }
        assert(!genreTooLong(atCap) && genreTooLong(atCap + "x"));
        const auto saved = saveChanges({genreChange(s, file, atCap)}, s.pioneerQ(), s.engineQ());
        assert(saved.error.isEmpty() && saved.leftAloneIds.isEmpty());
        expectGenreEverywhere(s, file, atCap);
        std::cout << "case 30 (a genre over the cap is left alone at Save; one at the cap is written) OK\n";
    }

    // 31. The genre's export.pdb write, the last, cannot be: a non-empty
    //     folder where its durable replace writes its temporary file. The
    //     save fails whole; OneLibrary and Engine, given the genre and new
    //     genre rows before it, are put back byte for byte.
    if (runs(31)) {
        FixtureStick s(fixture, "seabass_track_edit_genre_rollback");
        const std::string file = s.threeCatalogTrack().filePath;
        const Copies before = s.copiesOf(file);
        const std::string pdbBefore = fileBytes(s.pdb());
        const std::string engineBefore = fileBytes(s.mdb());
        const std::string oneBefore = fileBytes(pathFromUtf8(s.oneLibraryDb()));
        const fs::path obstacle = pathFromUtf8(pathToUtf8(s.pdb()) + ".tmp-seabass-write");
        write(obstacle / "in the way", "x");
        const auto change = genreChange(s, file, "A Genre Nobody Had");
        const auto result = saveChanges({change}, s.pioneerQ(), s.engineQ());
        if (result.error.isEmpty() || !result.rolledBack) {
            std::cerr << "error: \"" << result.error.toStdString() << "\" rolledBack=" << result.rolledBack << "\n";
        }
        assert(!result.error.isEmpty() && result.rolledBack && result.error.contains("export.pdb"));
        fs::remove_all(obstacle);
        assert(fileBytes(s.pdb()) == pdbBefore && "export.pdb was never written");
        assert(fileBytes(s.mdb()) == engineBefore && "m.db is back byte for byte");
        assert(fileBytes(pathFromUtf8(s.oneLibraryDb())) == oneBefore
               && "exportLibrary.db is back byte for byte, its new genre row gone");
        const Copies after = s.copiesOf(file);
        for (const auto &[format, t] : before) {
            assert(after.at(format).genre == t.genre && "no catalog kept the genre");
        }
        std::cout << "case 31 (a genre export.pdb refuses rolls OneLibrary and Engine back) OK\n";
    }

    // 32. One damaged genres row in export.pdb (#370 S2: a long ASCII
    //     header whose length is shorter than the header itself): the
    //     genres of export.pdb are unreadable, for the tracks that name
    //     one, and nothing else. The index still reads every path, and a
    //     rating edit of the track saves.
    if (runs(32)) {
        FixtureStick s(fixture, "seabass_track_edit_genre_row_damaged");
        const std::string file = s.threeCatalogTrack().filePath;
        const auto id = static_cast<uint32_t>(std::stoul(s.copiesOf(file).at("rekordbox").sourceId));
        damageGenresTable(s, id);
        const StickPathIndex index = buildStickPathIndex(s.pioneerQ(), s.engineQ());
        const TrackRows now = index.rowsFor(file);
        assert(now.refusal().empty() && !now.rekordbox.genresReadable && "only the genre is unreadable");
        const auto change = ratingChange(s, file, 2);
        const auto result = saveChanges({change}, s.pioneerQ(), s.engineQ());
        if (!result.error.isEmpty() || result.appliedIds != QStringList{change->id()}) {
            std::cerr << "error: \"" << result.error.toStdString() << "\"\n";
            assert(false && "the rating edit saves");
        }
        // Read back through the index: the whole-library reader stops at
        // the damaged row, as it did before #370.
        const TrackRows after = buildStickPathIndex(s.pioneerQ(), s.engineQ()).rowsFor(file);
        assert(after.rekordbox.ratings == std::vector<std::optional<int>>{2});
        assert(s.oneLibraryRating(file) == std::optional<std::int64_t>(2));
        std::cout << "case 32 (a damaged genres row leaves ratings editable) OK\n";
    }

    // 33. Over that damaged genres table (#370 R2-S1), a genre edit of a
    //     track with no genre: none is not known either, and the genre
    //     write would need the table. Left alone at Save and named, before
    //     any library is written; the rating staged with it is saved.
    if (runs(33)) {
        FixtureStick s(fixture, "seabass_track_edit_genre_over_damaged_table");
        const std::string damaged = s.threeCatalogTrack().filePath;
        const std::string bare = s.threeCatalogTrack(1).filePath;
        for (const auto &[format, t] : s.copiesOf(bare)) {
            assert(t.genre.empty() && "precondition: the track has no genre");
        }
        damageGenresTable(s, static_cast<uint32_t>(std::stoul(s.copiesOf(damaged).at("rekordbox").sourceId)));
        const TrackRows before = buildStickPathIndex(s.pioneerQ(), s.engineQ()).rowsFor(bare);
        assert(before.refusal().empty() && !before.rekordbox.genresReadable && "no genre is not known either");
        const auto genre = genreChange(s, bare, "New Genre");
        const auto rating = ratingChange(s, damaged, 2);
        const auto result = saveChanges({genre, rating}, s.pioneerQ(), s.engineQ());
        expectLeftAlone(result, genre->id(), false,
                        QStringLiteral("T was left alone: Seabass can't read the genres in export.pdb. "
                                       "Set the genre in rekordbox and export the stick again."));
        assert(result.appliedIds.contains(rating->id()));
        assert(genre->genresWritten().empty());
        const TrackRows after = buildStickPathIndex(s.pioneerQ(), s.engineQ()).rowsFor(bare);
        assert(after.oneLibrary.genres == before.oneLibrary.genres && after.engine.genres == before.engine.genres
               && "OneLibrary and Engine were not given the genre");
        assert(buildStickPathIndex(s.pioneerQ(), s.engineQ()).rowsFor(damaged).rekordbox.ratings
               == std::vector<std::optional<int>>{2});
        std::cout << "case 33 (a genre edit over a damaged genres table is left alone, the rest saves) OK\n";
    }

    // 34. A page of export.pdb's artists that says it is of another table
    //     (#568): nothing is written into the file, a rating neither, and
    //     the page says why and what to do, not only that it failed.
    if (runs(34)) {
        FixtureStick s(fixture, "seabass_track_edit_page_of_another_table");
        const std::string file = s.threeCatalogTrack().filePath;
        const auto change = ratingChange(s, file, 2);
        std::string bytes = fileBytes(s.pdb());
        const auto u32 = [&](std::size_t at) {
            std::size_t value = 0;
            for (std::size_t i = 4; i-- > 0;) {
                value = value << 8 | static_cast<unsigned char>(bytes[at + i]);
            }
            return value;
        };
        const std::size_t pageSize = u32(4);
        bool damaged = false;
        for (std::size_t t = 0; t < u32(8); ++t) {
            const std::size_t entry = 28 + 16 * t;
            if (u32(entry) == 2) {  // the artists; its first page holds no rows
                bytes[u32(u32(entry + 8) * pageSize + 12) * pageSize + 8] = '\x63';
                damaged = true;
                break;
            }
        }
        assert(damaged);
        write(s.pdb(), bytes);
        const auto result = saveChanges({change}, s.pioneerQ(), s.engineQ());
        if (!result.error.contains(QStringLiteral("Could not write export.pdb. Part of the rekordbox library on this "
                                                  "stick is damaged, so nothing was changed in it. Export to the stick "
                                                  "again from rekordbox."))) {
            std::cerr << "error: \"" << result.error.toStdString() << "\"\n";
            assert(false && "the save says why and what to do");
        }
        assert(result.rolledBack && fileBytes(s.pdb()) == bytes);
        std::cout << "case 34 (a page of another table: the save says why) OK\n";
    }

    return 0;
}
