// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The genres a save hands its record writers (#368 S3,
// SaveContext::AfterCommit::genres; gui/edit/genres_after_commit.hpp),
// each line of what the record companion's review asked the genre branch
// to guarantee (orchestrator/results/20261225-review-record-companion.md,
// "What the genre branch must guarantee") a case or more:
//
//  1. agreed, by hand-made libraries: case and outer blanks agree, with
//     rekordbox's spelling; no genre on every side is ""; the key is
//     export.pdb's path, never Engine's; several rows of a file in one
//     library agree only if all do; OneLibrary counts; one library alone
//     with a genre is in neither list.
//  2. unknownKeys and changed, by hand-made libraries: a written file
//     missing from a library, or under two spellings in export.pdb; each
//     library unreadable makes every written key unknown; changed is
//     whether anything was written.
//  3. The fold itself (application::sameGenre).
//
// Then saves on a copy of tests/fixtures/anonymized_library, never the
// fixture in place. Its census, as read by readGenreLibraries: export.pdb
// 1161 rows, 1149 without a genre and paired with an Engine row that has
// none either; 12 with a genre that Engine and OneLibrary spell another
// way (the anonymizer renamed each library's genres on its own). A record
// of every export.pdb track is planted before each save. Track T is the
// first export.pdb track with a genre (G2 below) and an Engine pair; its
// OneLibrary genre is made G2.
//
//  4. A Sync that only lists (RecordRekordboxBaselineChange, no genre
//     written): every agreeing file is listed (1149 + T), T under
//     rekordbox's spelling though Engine spells it " g2" in lower case, the
//     key export.pdb's path; changed is false; the record's companion holds
//     them all.
//  5. A save cancelled after its first genre write: T as the stick has it
//     (written), U as the stick has it ("", not the plan's "Dub").
//  6. A save in which one change wrote, one was skipped and one left
//     alone, each claiming a genre: changed comes from the one that landed
//     only; a save of skipped and left-alone claims alone is not changed.
//  7. A failed save: nothing at all, and the companion as it was.
//  8. Engine-only saves, rekordbox G2, Engine G1 written to G2, then back
//     to G1: G2 is recorded after both (a Sync then sees Engine's own
//     change, not rekordbox's, and ticks nothing), with the rekordbox path
//     in the save and without it (the record left alone, only g written).
//  9. A save while the record is not current: every agreeing file is
//     recorded, not only the written one.
// 10. OneLibrary unreadable after the save: nothing agreed, the written
//     key unknown, its recorded genre forgotten, the others carried.
// 11. A written genre only one library holds after the save (Engine only
//     changed, rekordbox not): in neither list, the old one carried.
//
// Round two of the review:
//
// 12. A change whose genresWritten() throws after its write landed: the
//     save stands, nothing agreed, every written key worked out before it
//     unknown, changed, one warning; that key forgotten, the others
//     carried.
// 13. When the libraries are read: a rating alone on a stick whose record
//     is current and in step opens none and leaves the companion as it
//     was; the same save with the record not in step reads them (the
//     reads counted, each save timed).
// 14. Undo of an Engine-only save puts the companion back, with the
//     rekordbox path in the save and without it.
// 15. A genre a library could not read (Track::genreUnread): by hand-made
//     libraries never agreed, unknown when written; on the stick an Engine
//     genre made unreadable keeps T out of a Sync's list and makes it
//     unknown when written; OneLibrary's genre_id naming no genre row reads
//     as unread.
// 16. recordGenresAlone without a stick root writes nothing (not the
//     companion under the working directory).
// 17. Restore Metadata's genre (#368 S5), as the Restore page plans it.
// 18. #474 twins recorded under keys of their own: a twin written and not
//     read back is forgotten, a genre agreed for its exact path recorded.
// 19. #474 on real twin files: no genre agreed across two files of one
//     key, nor where the stick cannot tell them apart.
// 20. #474 both twins in both libraries, one agreeing and one not: the
//     other's recorded genre is carried, not forgotten.
// 21. #474 a twin whose partner is gone: its genre, counted under its own
//     key, is carried to the record's plain key.
// 22. A save that writes nothing to rekordbox's side (Engine genre only)
//     on a WAL-mode OneLibrary leaves the PIONEER folder's files as they
//     were, byte for byte and no new ones (the read-back once opened the
//     live exportLibrary.db and left -shm and -wal beside it), and the
//     Engine database folder holds no new file.
// 23. A save that writes OneLibrary is read back as written, though a copy
//     of exportLibrary.db was read just before it.

#include <QCoreApplication>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <stdexcept>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "application/genre_spelling.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "gui/edit/changes/owned_change.hpp"
#include "gui/edit/changes/restore_metadata_change.hpp"
#include "gui/edit/changes/track_field_edit_change.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "gui/edit/changes/record_rekordbox_baseline_change.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/edit/genres_after_commit.hpp"
#include "gui/edit/rekordbox_baseline_ledger.hpp"
#include "gui/edit/save_context.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/rekordbox_baseline_more_file.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "domain/engine_update_planning.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/local/engine_update_stick_facts.hpp"
#include "infrastructure/paths/track_path_hook.hpp"
#include "rekordbox_baseline_fixture.hpp"

using namespace seabass;
using namespace seabass::gui;
using infrastructure::local::GenresAfterCommit;
using infrastructure::local::GenreTrack;
namespace fs = std::filesystem;

namespace
{

// ---- hand-made libraries -------------------------------------------------

const std::string Root = "/stick";

domain::Track row(const std::string &format, const std::string &relative, const std::string &genre,
                  const std::string &id)
{
    domain::Track t;
    t.format = format;
    t.sourceId = id;
    t.filePath = Root + "/" + relative;
    t.filename = relative.substr(relative.rfind('/') + 1);
    t.title = t.filename;
    t.genre = genre;
    return t;
}

std::string key(const std::string &relative)
{
    return baselinePathKey(relative);
}

// ---- the fixture stick ---------------------------------------------------

struct Track
{
    std::string filePath;  // export.pdb's
    std::string engineId;
    std::string oneLibraryId;
    GenreTrack genreTrack;  // as the record keys it
    std::string genre;      // export.pdb's
};

struct GenreStick
{
    testing::EngineChangeStick stick;
    Track t;  // has a genre in export.pdb
    Track u;  // none anywhere
    Track v;  // none anywhere
};

std::string root(const GenreStick &s)
{
    return testing::stickRootOf(s.stick);
}

fs::path companionOf(const GenreStick &s)
{
    return infrastructure::paths::stickRekordboxBaselineMore(pathFromUtf8(root(s)));
}

std::optional<std::string> recorded(const GenreStick &s, const Track &track)
{
    return infrastructure::local::recordedGenres(infrastructure::local::readRekordboxBaselineMore(pathFromUtf8(root(s))))
        .genreOf(track.genreTrack.first, track.genreTrack.second);
}

std::size_t recordedCount(const GenreStick &s)
{
    return infrastructure::local::recordedGenres(infrastructure::local::readRekordboxBaselineMore(pathFromUtf8(root(s))))
        .byTrack.size();
}

void setEngineGenre(const GenreStick &s, const Track &track, const std::optional<std::string> &genre)
{
    const bool set = testing::sqlExec(s.stick.db, "UPDATE Track SET genre = "
                                                      + (genre ? "'" + *genre + "'" : std::string("NULL"))
                                                      + " WHERE id = " + track.engineId + ";");
    assert(set);
    (void)set;
}

// Points the Engine row of `track` at the file its rekordbox row names. The
// shared fixture's Engine rows name files under Engine Library/Contents and
// rekordbox's rows files under the stick's Contents, so no row of the one
// names a file of the other. A restore is staged on one song's rows, folded
// by the file they name; a row naming another file is left alone as
// another track's (#626).
void pointEngineRowAtTheFile(const GenreStick &s, const Track &track)
{
    const std::string onEngine =
        pathToGenericUtf8(pathFromUtf8(track.filePath).lexically_relative(pathFromUtf8(s.stick.engineUtf8())));
    assert(onEngine.rfind("../", 0) == 0 && onEngine.find('\'') == std::string::npos);
    const bool set =
        testing::sqlExec(s.stick.db, "UPDATE Track SET path = '" + onEngine + "' WHERE id = " + track.engineId + ";");
    assert(set);
    (void)set;
}

std::string engineGenre(const GenreStick &s, const Track &track)
{
    const auto rows = testing::sqlRows(s.stick.db, "SELECT genre FROM Track WHERE id = " + track.engineId + ";");
    assert(rows.size() == 1);
    return rows[0][0];
}

// The OneLibrary row's genre renamed to `genre` (the genre row it points at;
// a new one when it points at none).
void setOneLibraryGenre(const GenreStick &s, const Track &track, const std::string &genre)
{
    const std::string file = pathToUtf8(s.stick.pioneer / "rekordbox" / "exportLibrary.db");
    infrastructure::onelibrary::SqlCipherLibrary lib;
    infrastructure::onelibrary::SqlCipherDb db(lib, file, false);
    db.exec(infrastructure::onelibrary::oneLibraryKeyPragma(file));
    db.exec("INSERT INTO genre (genre_id, name) SELECT coalesce(max(genre_id), 0) + 1, '" + genre + "' FROM genre;");
    db.exec("UPDATE content SET genre_id = (SELECT max(genre_id) FROM genre) WHERE content_id = " + track.oneLibraryId
            + ";");
}

// A record of every export.pdb track at `sequence`, and nothing in the
// companion.
void plantRecord(const GenreStick &s, std::uint64_t sequence)
{
    domain::RekordboxBaseline baseline = domain::baselineFrom(
        infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(s.stick.pioneer)).readAll(), {}, sequence,
        [&](const std::string &path) { return baselineStickRelativePath(root(s), path); },
        [](const std::string &relative) { return baselinePathKey(relative); });
    baseline.engineUuid = "uuid-genres";
    testing::plantBaseline(s.stick, baseline);
    fs::remove(companionOf(s));
}

void plantGenres(const GenreStick &s, const std::map<GenreTrack, std::string> &genres)
{
    std::string error;
    const bool written = infrastructure::local::writeRekordboxBaselineGenres(pathFromUtf8(root(s)), genres,
                                                                             [](const std::string &) {}, &error);
    if (!written) {
        std::cerr << "plant genres: " << error << "\n";
    }
    assert(written);
}

GenreStick genreStick(const fs::path &fixture, const std::string &name, std::uint64_t sequence = testing::FixtureSequence)
{
    GenreStick s{testing::makeEngineChangeStick(fixture, name), {}, {}, {}};
    testing::levelImportCounter(s.stick);
    const std::string stickRoot = root(s);
    const auto rekordbox = infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(s.stick.pioneer)).readTracks();
    infrastructure::engine::LibdjinteropEngineReader engineReader(s.stick.engineUtf8());
    engineReader.setCorrectMp3CueTiming(false);
    const auto engine = engineReader.readTracks();
    const auto oneLibrary =
        infrastructure::onelibrary::OneLibraryReader(pathToUtf8(s.stick.pioneer), infrastructure::ReadFor::Writing)
            .readTracks();
    std::map<std::string, std::vector<std::string>> oneLibraryIds;  // by pathKey
    for (const auto &r : oneLibrary) {
        oneLibraryIds[baselinePathKey(baselineStickRelativePath(stickRoot, r.filePath))].push_back(r.sourceId);
    }
    const auto oneLibraryIdOf = [&](const std::string &pathKey) {
        const auto at = oneLibraryIds.find(pathKey);  // only a file with one row is of use here
        return at != oneLibraryIds.end() && at->second.size() == 1 ? at->second.front() : std::string();
    };
    std::map<std::string, int> engineRowsAt;  // Engine rows sharing a file are no use here
    for (const auto &r : engine) {
        ++engineRowsAt[r.filePath];
    }
    for (const auto &[ours, theirs] : application::engineUpdatePairs(rekordbox, engine)) {
        const std::string relative = baselineStickRelativePath(stickRoot, ours->filePath);
        Track track{ours->filePath, theirs->sourceId, oneLibraryIdOf(baselinePathKey(relative)),
                    {baselinePathKey(relative), relative}, ours->genre};
        if (track.oneLibraryId.empty() || engineRowsAt[theirs->filePath] != 1) {
            continue;
        }
        if (!track.genre.empty() && s.t.filePath.empty()) {
            s.t = track;
        } else if (track.genre.empty() && theirs->genre.empty() && s.u.filePath.empty()) {
            s.u = track;
        } else if (track.genre.empty() && theirs->genre.empty() && s.v.filePath.empty()) {
            s.v = track;
        }
    }
    assert(!s.t.filePath.empty() && !s.u.filePath.empty() && !s.v.filePath.empty());
    assert(s.t.genre.find('\'') == std::string::npos);
    setOneLibraryGenre(s, s.t, s.t.genre);
    plantRecord(s, sequence);
    return s;
}

// A change that writes a track's genre into Engine (straight into m.db,
// backed up first) and says so, or claims one and is skipped or left
// alone without writing, or writes and then asks for a cancel.
class EngineGenreChange : public PendingChange
{
public:
    enum class Ends
    {
        Done,
        Skipped,
        LeftAlone,
        Cancels,
    };
    EngineGenreChange(QString id, const GenreStick &s, const Track &track, std::string genre, Ends ends = Ends::Done)
        : m_id(std::move(id)), m_db(s.stick.db), m_engineId(track.engineId), m_filePath(track.filePath),
          m_genre(std::move(genre)), m_ends(ends)
    {
    }
    QString id() const override { return m_id; }
    QString description() const override { return QStringLiteral("writes a genre into Engine"); }
    QString unit() const override { return QStringLiteral("tracks"); }
    QStringList formatsTouched() const override { return {QStringLiteral("engine")}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override { return {{m_db, "genre-test"}}; }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        m_written = {m_filePath};  // what it claims, landed or not
        if (m_ends == Ends::Skipped) {
            return ChangeOutcome::skip();
        }
        if (m_ends == Ends::LeftAlone) {
            return ChangeOutcome::leaveAlone();
        }
        if (!testing::sqlExec(m_db, "UPDATE Track SET genre = '" + m_genre + "' WHERE id = " + m_engineId + ";")) {
            return ChangeOutcome::failure(QStringLiteral("the genre could not be written"));
        }
        if (m_ends == Ends::Cancels) {
            const_cast<application::CancellationToken &>(ctx.cancel()).cancel();
        }
        return ChangeOutcome::success();
    }
    std::vector<std::string> genresWritten() const override { return m_written; }

private:
    QString m_id;
    std::string m_db;
    std::string m_engineId;
    std::string m_filePath;
    std::string m_genre;
    Ends m_ends;
    std::vector<std::string> m_written;
};

// Writes a track's genre into Engine like EngineGenreChange, then cannot
// say which files it wrote.
class ThrowingGenresChange : public EngineGenreChange
{
public:
    using EngineGenreChange::EngineGenreChange;
    std::vector<std::string> genresWritten() const override
    {
        throw std::runtime_error("genresWritten broke on purpose");
    }
};

// A rating written into Engine (straight into m.db, backed up first): no
// genre, nothing claimed.
class EngineRatingChange : public PendingChange
{
public:
    EngineRatingChange(const GenreStick &s, const Track &track, int rating)
        : m_db(s.stick.db), m_engineId(track.engineId), m_rating(rating)
    {
    }
    QString id() const override { return QStringLiteral("test:rating"); }
    QString description() const override { return QStringLiteral("writes a rating into Engine"); }
    QString unit() const override { return QStringLiteral("tracks"); }
    QStringList formatsTouched() const override { return {QStringLiteral("engine")}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override { return {{m_db, "genre-test"}}; }
    ChangeOutcome apply(SaveContext &) override
    {
        return testing::sqlExec(m_db, "UPDATE Track SET rating = " + std::to_string(m_rating) + " WHERE id = "
                                          + m_engineId + ";")
            ? ChangeOutcome::success()
            : ChangeOutcome::failure(QStringLiteral("the rating could not be written"));
    }

private:
    std::string m_db;
    std::string m_engineId;
    int m_rating;
};

// The stick's log saying the last save left the record in step; `more`
// adds a save after it that did not.
void logInStep(const GenreStick &s, bool savedSince)
{
    std::ofstream out(infrastructure::paths::stickOperationLog(pathFromUtf8(root(s))), std::ios::binary | std::ios::app);
    out << "test: backed up m.db\n" << infrastructure::local::RecordInStepLogLine << "\n";
    if (savedSince) {
        out << "test: backed up m.db\n";
    }
}

// What the record writers were handed, caught by an after-commit hook of
// its own.
struct Caught
{
    bool ran = false;
    GenresAfterCommit genres;
};

class CatchGenres : public PendingChange
{
public:
    explicit CatchGenres(std::shared_ptr<Caught> caught) : m_caught(std::move(caught)) {}
    QString id() const override { return QStringLiteral("test:catch-genres"); }
    QString description() const override { return QStringLiteral("catches the genres"); }
    QString unit() const override { return QStringLiteral("records"); }
    QStringList formatsTouched() const override { return {}; }
    void beforeSave(SaveContext &ctx) override
    {
        ctx.onAfterCommit([caught = m_caught](const SaveContext::AfterCommit &after) {
            caught->ran = true;
            caught->genres = after.genres;
        });
    }
    ChangeOutcome apply(SaveContext &) override { return ChangeOutcome::success(); }

private:
    std::shared_ptr<Caught> m_caught;
};

// Every file under `dir`, by its path below it, with its bytes.
std::map<std::string, std::string> filesUnder(const fs::path &dir)
{
    std::map<std::string, std::string> out;
    for (const auto &entry : fs::recursive_directory_iterator(dir)) {
        if (entry.is_regular_file()) {
            out[pathToUtf8(fs::relative(entry.path(), dir))] = testing::fileBytes(entry.path());
        }
    }
    return out;
}

std::set<std::string> namesUnder(const fs::path &dir)
{
    std::set<std::string> out;
    for (const auto &[name, bytes] : filesUnder(dir)) {
        out.insert(name);
    }
    return out;
}

// Writes a track's genre into OneLibrary and Engine (straight into the
// files, both backed up first) and says so.
class BothGenreChange : public EngineGenreChange
{
public:
    BothGenreChange(const GenreStick &s, const Track &track, std::string genre)
        : EngineGenreChange(QStringLiteral("test:both"), s, track, genre), m_stick(&s), m_track(track),
          m_genre(std::move(genre))
    {
    }
    QStringList formatsTouched() const override { return {QStringLiteral("engine"), QStringLiteral("rekordbox")}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override
    {
        auto targets = EngineGenreChange::filesToBackup(ctx);
        targets.push_back({pathToUtf8(m_stick->stick.pioneer / "rekordbox" / "exportLibrary.db"), "genre-test"});
        return targets;
    }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        setOneLibraryGenre(*m_stick, m_track, m_genre);
        return EngineGenreChange::apply(ctx);
    }

private:
    const GenreStick *m_stick;
    Track m_track;
    std::string m_genre;
};

void report(const SaveLoopResult &result, const char *what)
{
    if (!result.error.isEmpty()) {
        std::cerr << what << ": " << result.error.toStdString() << "\n";
    }
    if (!result.warning.isEmpty()) {
        std::cerr << what << " (warning): " << result.warning.toStdString() << "\n";
    }
}

SaveLoopResult save(const GenreStick &s, const std::vector<std::shared_ptr<PendingChange>> &changes,
                    bool withRekordbox = true)
{
    return testing::saveChanges(changes, withRekordbox ? s.stick.pioneerPath() : QString(), s.stick.enginePath());
}

std::optional<std::string> agreedOf(const GenresAfterCommit &genres, const Track &track)
{
    const auto at = genres.agreed.find(track.genreTrack);
    return at == genres.agreed.end() ? std::nullopt : std::optional<std::string>(at->second);
}

// The fixture's Engine rows name their files from the Engine library's
// folder ("Contents/..."), where no file is: a Browse edit (#370) finds a
// row by where its file is, so the track's row is pointed at the stick's.
void pointEngineRowAtStick(const GenreStick &s, const Track &track)
{
    const bool set = testing::sqlExec(s.stick.db, "UPDATE Track SET path = '../' || path WHERE id = " + track.engineId
                                                      + " AND path NOT LIKE '../%';");
    assert(set);
    (void)set;
    assert(findTrackRows(s.stick.pioneerPath(), s.stick.enginePath(), track.filePath).engine.state
           == CatalogRows::State::Listed);
}

// The plan of Sync after rekordbox Export for the stick as it is, over a
// record trusted as after a Sync that levelled the rest (a Browse save is
// no Sync, and leaves it out of step).
domain::EngineUpdateProposal planOf(const GenreStick &s)
{
    auto facts = infrastructure::local::readEngineUpdateStickFacts(pathToUtf8(s.stick.pioneer), s.stick.engineUtf8());
    assert(facts.baseline && facts.genresRecorded);
    facts.baseline->authorUnknown = false;
    infrastructure::engine::LibdjinteropEngineReader engineReader(s.stick.engineUtf8());
    return domain::EngineUpdatePlanner::plan(application::buildEngineUpdateInput(
        infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(s.stick.pioneer)).readTracks(),
        engineReader.readTracks(), std::move(facts)));
}

// Whether `plan` ticks, asks about or keeps as Engine's the item `key`.
struct Planned
{
    bool ticked = false;
    bool asked = false;
    bool kept = false;
};
Planned plannedFor(const domain::EngineUpdateProposal &plan, const std::string &key)
{
    Planned p;
    for (const auto &m : plan.metadataToEngine) {
        p.ticked = p.ticked || m.header.key == key;
    }
    for (const auto &c : plan.conflicts) {
        p.asked = p.asked || c.header.key == key;
        for (const auto &edit : c.rekordboxChoice) {
            if (const auto *m = std::get_if<domain::MetadataEdit>(&edit)) {
                p.asked = p.asked || m->header.key == key;
            }
        }
    }
    for (const auto &k : plan.engineOwnKept) {
        p.kept = p.kept || k.header.key == key;
    }
    return p;
}

std::string lowerWithBlank(const std::string &text)
{
    std::string out = " ";
    for (const char c : text) {
        out += (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    }
    return out;
}

// The fixture's files without a genre anywhere, all paired (see the census).
constexpr std::size_t AgreeingWithoutGenre = 1149;

// Two files whose names differ only in how an accent is written, in
// `folder`. A Mac's own disk keeps one entry for both and opens it by either
// name: there the folder is said to list both, which is what tells two
// files apart (sameFileOnStick()).
class TwinsListed
{
public:
    TwinsListed(const fs::path &folder, const char *what)
        : m_real(std::distance(fs::directory_iterator(folder), fs::directory_iterator()) == 2)
    {
        if (m_real) {
            return;
        }
        std::cout << what << ": this disk keeps one file for both forms of an accent; its listing is made to name two\n";
        infrastructure::paths::setFolderListingRuleForTesting([folder](const fs::path &listed, std::set<std::string> &names) {
            std::error_code ec;
            if (fs::equivalent(listed, folder, ec)) {
                names.insert({"Caf\xc3\xa9.mp3", "Cafe\xcc\x81.mp3"});
            }
        });
    }
    ~TwinsListed() { infrastructure::paths::setFolderListingRuleForTesting({}); }
    TwinsListed(const TwinsListed &) = delete;
    TwinsListed &operator=(const TwinsListed &) = delete;
    bool real() const { return m_real; }

private:
    bool m_real;
};

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc < 2) {
        std::cerr << "usage: genres_after_commit_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    const fs::path fixture = pathFromUtf8(argv[1]);

    // 1. agreed, by hand-made libraries.
    {
        GenreLibraries libs;
        libs.stickRoot = Root;
        libs.oneLibraryOnStick = true;
        libs.rekordbox = std::vector<domain::Track>{
            row("rekordbox", "Contents/Case.mp3", "Tech House", "1"),
            row("rekordbox", "Contents/None.mp3", "", "2"),
            row("rekordbox", "Contents/Apart.mp3", "Techno", "3"),
            row("rekordbox", "Contents/EngineTwice.mp3", "Dub", "4"),
            row("rekordbox", "Contents/EngineSplit.mp3", "Dub", "5"),
            row("rekordbox", "Contents/PdbTwice.mp3", "Acid", "6"),
            row("rekordbox", "Contents/PdbTwice.mp3", "acid ", "7"),
            row("rekordbox", "Contents/PdbSplit.mp3", "Acid", "8"),
            row("rekordbox", "Contents/PdbSplit.mp3", "Acid House", "9"),
            row("rekordbox", "Contents/OneLibraryApart.mp3", "Disco", "10"),
            row("rekordbox", "Contents/OnlyEngineHas.mp3", "", "11"),
            row("rekordbox", "Contents/NoEngine.mp3", "Funk", "12"),
        };
        libs.oneLibrary = std::vector<domain::Track>{
            row("onelibrary", "Contents/Case.mp3", "TECH HOUSE", "101"),
            row("onelibrary", "Contents/OneLibraryApart.mp3", "Italo", "110"),
        };
        libs.engine = std::vector<domain::Track>{
            row("engine", "contents/case.mp3", " tech house\t", "201"),  // another spelling of the path too
            row("engine", "Contents/None.mp3", "", "202"),
            row("engine", "Contents/Apart.mp3", "House", "203"),
            row("engine", "Contents/EngineTwice.mp3", "Dub", "204"),
            row("engine", "Contents/EngineTwice.mp3", "DUB", "205"),
            row("engine", "Contents/EngineSplit.mp3", "Dub", "206"),
            row("engine", "Contents/EngineSplit.mp3", "Dubstep", "207"),
            row("engine", "Contents/PdbTwice.mp3", "ACID", "208"),
            row("engine", "Contents/PdbSplit.mp3", "Acid", "209"),
            row("engine", "Contents/OneLibraryApart.mp3", "Disco", "210"),
            row("engine", "Contents/OnlyEngineHas.mp3", "Garage", "211"),
        };
        assert(libs.whole());
        const GenresAfterCommit genres = genresFrom(libs, {});
        const auto at = [&](const std::string &relative) -> std::optional<std::string> {
            const auto it = genres.agreed.find({key(relative), relative});
            return it == genres.agreed.end() ? std::nullopt : std::optional<std::string>(it->second);
        };
        assert(at("Contents/Case.mp3") == std::optional<std::string>("Tech House")
               && "case and blanks agree, with rekordbox's spelling");
        assert(genres.agreed.count({key("Contents/Case.mp3"), "contents/case.mp3"}) == 0
               && "under export.pdb's path, never Engine's");
        assert(at("Contents/None.mp3") == std::optional<std::string>("") && "no genre on every side is \"\"");
        assert(!at("Contents/Apart.mp3") && "two genres");
        assert(at("Contents/EngineTwice.mp3") == std::optional<std::string>("Dub") && "two Engine rows that agree");
        assert(!at("Contents/EngineSplit.mp3") && "two Engine rows, one apart");
        assert(at("Contents/PdbTwice.mp3") == std::optional<std::string>("Acid") && "two export.pdb rows that agree");
        assert(!at("Contents/PdbSplit.mp3") && "two export.pdb rows, one apart");
        assert(!at("Contents/OneLibraryApart.mp3") && "OneLibrary counts");
        assert(!at("Contents/OnlyEngineHas.mp3") && "a genre one library alone has");
        assert(!at("Contents/NoEngine.mp3") && "not in Engine: nothing to agree with");
        assert(genres.agreed.size() == 4);
        // export.pdb and Engine agree, OneLibrary not: forgotten, not
        // carried, written or not (round 2 MUST). Where export.pdb and
        // Engine differ (Apart, EngineSplit, PdbSplit) the recorded genre is
        // carried.
        assert(genres.unknownKeys == std::set<std::string>{key("Contents/OneLibraryApart.mp3")} && !genres.changed);

        // Without a OneLibrary on the stick the rest decide.
        GenreLibraries noOneLibrary = libs;
        noOneLibrary.oneLibraryOnStick = false;
        noOneLibrary.oneLibrary.reset();
        assert(noOneLibrary.whole());
        const auto without = genresFrom(noOneLibrary, {});
        assert(without.agreed.count({key("Contents/OneLibraryApart.mp3"), "Contents/OneLibraryApart.mp3"}) == 1);
        std::cout << "case 1 (agreed: case and blanks, \"\", export.pdb's path, several rows, OneLibrary, one library "
                     "alone) OK\n";
    }

    // 2. unknownKeys and changed, by hand-made libraries.
    {
        GenreLibraries libs;
        libs.stickRoot = Root;
        const std::string cafeComposed = "Contents/Caf\xc3\xa9.mp3";
        const std::string cafeDecomposed = "Contents/Cafe\xcc\x81.mp3";
        assert(key(cafeComposed) == key(cafeDecomposed));
        libs.rekordbox = std::vector<domain::Track>{
            row("rekordbox", "Contents/Read.mp3", "House", "1"),
            row("rekordbox", "Contents/Apart.mp3", "House", "2"),
            row("rekordbox", "Contents/NoEngine.mp3", "House", "3"),
            row("rekordbox", cafeComposed, "House", "4"),
            row("rekordbox", cafeDecomposed, "House", "5"),
        };
        libs.engine = std::vector<domain::Track>{
            row("engine", "Contents/Read.mp3", "House", "201"),
            row("engine", "Contents/Apart.mp3", "Techno", "202"),
            row("engine", cafeComposed, "House", "204"),
            row("engine", "Contents/OnlyEngine.mp3", "House", "205"),
        };
        const std::vector<std::string> written = {
            Root + "/Contents/Read.mp3",  Root + "/Contents/Apart.mp3", Root + "/Contents/NoEngine.mp3",
            Root + "/" + cafeComposed,    Root + "/Contents/OnlyEngine.mp3",
            Root + "/Contents/Nowhere.mp3",
        };
        const GenresAfterCommit genres = genresFrom(libs, written);
        assert(genres.changed);
        assert(genres.agreed.count({key("Contents/Read.mp3"), "Contents/Read.mp3"}) == 1);
        const std::set<std::string> expected = {key("Contents/NoEngine.mp3"), key(cafeComposed),
                                                key("Contents/OnlyEngine.mp3"), key("Contents/Nowhere.mp3")};
        if (genres.unknownKeys != expected) {
            for (const auto &k : genres.unknownKeys) {
                std::cerr << "unknown: " << k << "\n";
            }
        }
        assert(genres.unknownKeys == expected
               && "missing from a library, two spellings in export.pdb, in no library; not one read and apart");
        assert(genres.agreed.count({key(cafeComposed), cafeComposed}) == 0
               && genres.agreed.count({key(cafeDecomposed), cafeDecomposed}) == 0 && "twins are not told apart");

        // A whole library unreadable: every written key, nothing agreed.
        const std::set<std::string> everyWritten = {key("Contents/Read.mp3"),     key("Contents/Apart.mp3"),
                                                    key("Contents/NoEngine.mp3"), key(cafeComposed),
                                                    key("Contents/OnlyEngine.mp3"), key("Contents/Nowhere.mp3")};
        GenreLibraries noPdb = libs;
        noPdb.rekordbox.reset();
        GenreLibraries noEngine = libs;
        noEngine.engine.reset();
        GenreLibraries noOneLibrary = libs;
        noOneLibrary.oneLibraryOnStick = true;  // there, and not read
        for (const GenreLibraries *broken : {&noPdb, &noEngine, &noOneLibrary}) {
            assert(!broken->whole());
            const GenresAfterCommit none = genresFrom(*broken, written);
            assert(none.agreed.empty() && none.unknownKeys == everyWritten && none.changed);
        }
        const GenresAfterCommit listed = genresFrom(libs, {});
        assert(!listed.changed && !listed.agreed.empty() && "nothing written: listed, not changed");
        assert(listed.unknownKeys == std::set<std::string>{key(cafeComposed)}
               && "in both and not compared (two spellings): forgotten, written or not; Apart carried");
        std::cout << "case 2 (unknownKeys: not read back, twins, a library unreadable; changed) OK\n";
    }

    // 3. The fold.
    {
        using application::sameGenre;
        assert(sameGenre("House", "house") && sameGenre(" House\t", "HOUSE") && sameGenre("House\r\n", "house"));
        assert(sameGenre("D\xc3\xbcster", "D\xc3\x9cSTER") && "Latin-1 letters fold");
        assert(sameGenre("Caf\xc3\xa9", "Cafe\xcc\x81") && "combining marks composed");
        assert(!sameGenre("Tech House", "TechHouse") && !sameGenre("Tech  House", "Tech House")
               && "blanks inside stay");
        assert(!sameGenre("House", "") && sameGenre("", "  "));
        assert(application::foldedGenre(" Tech House ") == "tech house");
        std::cout << "case 3 (the fold: case, outer blanks, composed marks; inner blanks stay) OK\n";
    }

    // 4. A Sync that only lists.
    {
        GenreStick s = genreStick(fixture, "genres_sync_lists");
        setEngineGenre(s, s.t, lowerWithBlank(s.t.genre));
        auto caught = std::make_shared<Caught>();
        domain::RekordboxBaseline next = *testing::readBaseline(s.stick);
        next.pdbSequence = testing::FixtureSequence;
        const SaveLoopResult saved =
            save(s, {std::make_shared<CatchGenres>(caught),
                     std::shared_ptr<PendingChange>(ownedByRekordboxExportSync(testing::syncOntoEngine(s.stick))),
                     std::make_shared<RecordRekordboxBaselineChange>(root(s), next,
                                                                     RecordRekordboxBaselineChange::AppliedBy{})});
        report(saved, "sync");
        assert(saved.error.isEmpty() && saved.warning.isEmpty());
        assert(caught->ran);
        const GenresAfterCommit &g = caught->genres;
        assert(!g.changed && g.unknownKeys.empty() && "a Sync that only lists changed nothing");
        assert(g.agreed.size() == AgreeingWithoutGenre + 1 && "every agreeing file, T included");
        assert(agreedOf(g, s.t) == std::optional<std::string>(s.t.genre) && "rekordbox's spelling");
        assert(agreedOf(g, s.u) == std::optional<std::string>("") && agreedOf(g, s.v) == std::optional<std::string>(""));
        for (const auto &[track, genre] : g.agreed) {
            assert(track.second.rfind("Contents/", 0) == 0 && "export.pdb's path, never Engine's");
        }
        assert(recordedCount(s) == AgreeingWithoutGenre + 1 && recorded(s, s.t) == std::optional<std::string>(s.t.genre));
        std::cout << "case 4 (a Sync that only lists: every agreeing file, rekordbox's spelling, its path; not "
                     "changed) OK\n";
    }

    // 5. Cancelled after the first genre write.
    {
        GenreStick s = genreStick(fixture, "genres_cancelled");
        setEngineGenre(s, s.t, std::string("Old"));
        auto caught = std::make_shared<Caught>();
        const SaveLoopResult saved =
            save(s, {std::make_shared<CatchGenres>(caught),
                     std::make_shared<EngineGenreChange>("test:t", s, s.t, s.t.genre, EngineGenreChange::Ends::Cancels),
                     std::make_shared<EngineGenreChange>("test:u", s, s.u, "Dub")});
        report(saved, "cancelled");
        assert(saved.cancelled && saved.appliedIds.size() == 2 && "the catcher and T landed, U never ran");
        assert(engineGenre(s, s.t) == s.t.genre && engineGenre(s, s.u) == "<null>");
        const GenresAfterCommit &g = caught->genres;
        assert(caught->ran && g.changed && g.unknownKeys.empty());
        assert(agreedOf(g, s.t) == std::optional<std::string>(s.t.genre) && "T as written");
        assert(agreedOf(g, s.u) == std::optional<std::string>("") && "U as the stick has it, not the plan's Dub");
        assert(g.agreed.size() == AgreeingWithoutGenre + 1);
        assert(recorded(s, s.t) == std::optional<std::string>(s.t.genre) && recorded(s, s.u) == std::optional<std::string>(""));
        std::cout << "case 5 (cancelled: from the stick, not the plan) OK\n";
    }

    // 6. Landed, skipped, left alone.
    {
        GenreStick s = genreStick(fixture, "genres_partly");
        setEngineGenre(s, s.t, std::string("Old"));
        auto caught = std::make_shared<Caught>();
        SaveLoopResult saved =
            save(s, {std::make_shared<CatchGenres>(caught),
                     std::make_shared<EngineGenreChange>("test:u", s, s.u, "Dub", EngineGenreChange::Ends::Skipped),
                     std::make_shared<EngineGenreChange>("test:v", s, s.v, "Dub", EngineGenreChange::Ends::LeftAlone)});
        report(saved, "skipped only");
        assert(saved.error.isEmpty() && saved.skippedIds.size() == 2);
        assert(caught->ran && !caught->genres.changed && caught->genres.unknownKeys.empty()
               && "skipped and left-alone claims change nothing");
        assert(agreedOf(caught->genres, s.u) == std::optional<std::string>(""));

        caught = std::make_shared<Caught>();
        saved = save(s, {std::make_shared<CatchGenres>(caught), std::make_shared<EngineGenreChange>("test:t", s, s.t, s.t.genre),
                         std::make_shared<EngineGenreChange>("test:u", s, s.u, "Dub", EngineGenreChange::Ends::Skipped),
                         std::make_shared<EngineGenreChange>("test:v", s, s.v, "Dub", EngineGenreChange::Ends::LeftAlone)});
        report(saved, "partly");
        assert(saved.error.isEmpty() && saved.skippedIds.size() == 2 && saved.leftAloneIds.size() == 1);
        const GenresAfterCommit &g = caught->genres;
        assert(caught->ran && g.changed && g.unknownKeys.empty());
        assert(agreedOf(g, s.t) == std::optional<std::string>(s.t.genre));
        assert(agreedOf(g, s.u) == std::optional<std::string>("") && agreedOf(g, s.v) == std::optional<std::string>(""));
        std::cout << "case 6 (landed, skipped, left alone: only what landed changed a genre) OK\n";
    }

    // 7. A failed save.
    {
        GenreStick s = genreStick(fixture, "genres_failed");
        setEngineGenre(s, s.t, std::string("Old"));
        plantGenres(s, {{s.t.genreTrack, "Old"}});
        const std::string companion = testing::fileBytes(companionOf(s));
        auto caught = std::make_shared<Caught>();
        const SaveLoopResult saved = save(s, {std::make_shared<CatchGenres>(caught),
                                              std::make_shared<EngineGenreChange>("test:t", s, s.t, s.t.genre),
                                              std::make_shared<testing::FailingChange>(QStringLiteral("test:fails"))});
        assert(!saved.error.isEmpty() && saved.rolledBack);
        assert(engineGenre(s, s.t) == "Old" && "went back");
        const GenresAfterCommit &g = caught->genres;
        assert(caught->ran && g.agreed.empty() && g.unknownKeys.empty() && !g.changed && "nothing after a failed save");
        assert(testing::fileBytes(companionOf(s)) == companion);
        std::cout << "case 7 (a failed save: nothing, the companion as it was) OK\n";
    }

    // 8. Engine-only saves: rekordbox G2, Engine G1 -> G2 -> G1.
    for (const bool withRekordbox : {true, false}) {
        GenreStick s = genreStick(fixture, withRekordbox ? "genres_engine_only" : "genres_engine_only_no_pdb_path");
        const std::string g2 = s.t.genre;
        const std::string g1 = "Old";
        setEngineGenre(s, s.t, g1);
        plantGenres(s, {{s.t.genreTrack, g1}});  // both had G1 when last recorded
        const std::string recordBefore = testing::fileBytes(testing::baselineFileOf(s.stick));

        SaveLoopResult saved = save(s, {std::make_shared<EngineGenreChange>("test:g2", s, s.t, g2)}, withRekordbox);
        report(saved, "G1 to G2");
        assert(saved.error.isEmpty() && saved.warning.isEmpty());
        assert(recorded(s, s.t) == std::optional<std::string>(g2) && "both hold G2 now");
        if (!withRekordbox) {
            assert(testing::fileBytes(testing::baselineFileOf(s.stick)) == recordBefore
                   && "without the rekordbox path the record is left alone, only g written");
        }

        saved = save(s, {std::make_shared<EngineGenreChange>("test:g1", s, s.t, g1)}, withRekordbox);
        report(saved, "G2 to G1");
        assert(saved.error.isEmpty() && saved.warning.isEmpty());
        // Recorded G2 == rekordbox's G2, Engine G1 apart from it: Engine's
        // own change, which a Sync keeps (S4's rule), never "rekordbox
        // changed it", which it would tick.
        assert(recorded(s, s.t) == std::optional<std::string>(g2) && "G2 carried: Engine's own change, no tick");
        assert(engineGenre(s, s.t) == g1);
        std::cout << "case 8 (Engine-only: rekordbox G2, Engine G1 to G2 to G1, G2 recorded; "
                  << (withRekordbox ? "with" : "without") << " the rekordbox path) OK\n";
    }

    // 9. The record not current: every agreeing file recorded.
    {
        GenreStick s = genreStick(fixture, "genres_not_current", 100);
        setEngineGenre(s, s.t, std::string("Old"));
        const SaveLoopResult saved = save(s, {std::make_shared<EngineGenreChange>("test:t", s, s.t, s.t.genre)});
        report(saved, "not current");
        assert(saved.error.isEmpty() && saved.warning.isEmpty());
        assert(testing::readBaseline(s.stick)->pdbSequence == 100 && "still not current");
        assert(recordedCount(s) == AgreeingWithoutGenre + 1 && "every agreeing file, not only the written one");
        assert(recorded(s, s.t) == std::optional<std::string>(s.t.genre) && recorded(s, s.u) == std::optional<std::string>(""));
        std::cout << "case 9 (record not current: every agreeing file recorded) OK\n";
    }

    // 10. OneLibrary unreadable after the save.
    {
        GenreStick s = genreStick(fixture, "genres_onelibrary_unreadable");
        setEngineGenre(s, s.t, std::string("Old"));
        plantGenres(s, {{s.t.genreTrack, "Old"}, {s.u.genreTrack, "Kept"}});
        const fs::path db = s.stick.pioneer / "rekordbox" / "exportLibrary.db";
        fs::remove(pathFromUtf8(pathToUtf8(db) + "-wal"));
        fs::remove(pathFromUtf8(pathToUtf8(db) + "-shm"));
        {
            std::ofstream out(db, std::ios::binary | std::ios::trunc);
            out << std::string(8192, 'x');
        }
        auto caught = std::make_shared<Caught>();
        const SaveLoopResult saved = save(s, {std::make_shared<CatchGenres>(caught),
                                              std::make_shared<EngineGenreChange>("test:t", s, s.t, s.t.genre)});
        report(saved, "onelibrary unreadable");
        assert(saved.error.isEmpty());
        const GenresAfterCommit &g = caught->genres;
        assert(caught->ran && g.changed && g.agreed.empty());
        assert(g.unknownKeys == std::set<std::string>{s.t.genreTrack.first} && "every written key");
        assert(!recorded(s, s.t) && "forgotten, never the old one carried");
        assert(recorded(s, s.u) == std::optional<std::string>("Kept") && "the others carried");
        std::cout << "case 10 (a library unreadable: the written key unknown and forgotten, the rest carried) OK\n";
    }

    // 10b. A Sync whose libraries cannot all be read back: every recorded
    //      genre forgotten, none carried.
    {
        GenreStick s = genreStick(fixture, "genres_sync_unreadable");
        plantGenres(s, {{s.u.genreTrack, "Kept"}});
        const fs::path db = s.stick.pioneer / "rekordbox" / "exportLibrary.db";
        auto caught = std::make_shared<Caught>();
        domain::RekordboxBaseline next = *testing::readBaseline(s.stick);
        next.pdbSequence = testing::FixtureSequence;
        auto sync = std::shared_ptr<PendingChange>(ownedByRekordboxExportSync(testing::syncOntoEngine(s.stick)));
        // OneLibrary unreadable once the Sync has listed its changes.
        class BreakOneLibrary : public PendingChange
        {
        public:
            explicit BreakOneLibrary(fs::path db) : m_db(std::move(db)) {}
            QString id() const override { return QStringLiteral("test:break"); }
            QString description() const override { return QStringLiteral("breaks OneLibrary"); }
            QString unit() const override { return QStringLiteral("files"); }
            QStringList formatsTouched() const override { return {}; }
            std::vector<BackupTarget> filesToBackup(SaveContext &) const override { return {}; }
            ChangeOutcome apply(SaveContext &) override
            {
                fs::remove(pathFromUtf8(pathToUtf8(m_db) + "-wal"));
                fs::remove(pathFromUtf8(pathToUtf8(m_db) + "-shm"));
                std::ofstream out(m_db, std::ios::binary | std::ios::trunc);
                out << std::string(8192, 'x');
                return ChangeOutcome::success();
            }

        private:
            fs::path m_db;
        };
        const SaveLoopResult saved =
            save(s, {std::make_shared<CatchGenres>(caught), sync, std::make_shared<BreakOneLibrary>(db),
                     std::make_shared<RecordRekordboxBaselineChange>(root(s), next,
                                                                     RecordRekordboxBaselineChange::AppliedBy{})});
        report(saved, "sync, onelibrary unreadable");
        assert(saved.error.isEmpty());
        const GenresAfterCommit &g = caught->genres;
        assert(caught->ran && g.agreed.empty());
        std::cerr << "  forgetAll " << g.forgetAll << ", recorded " << recordedCount(s) << "\n";
        assert(g.forgetAll && "a Sync not read back: nothing known to hold");
        assert(!recorded(s, s.u) && recordedCount(s) == 0 && "every recorded genre forgotten");
        std::cout << "case 10b (a Sync whose libraries cannot be read back: every recorded genre forgotten) OK\n";
    }

    // 11. A written genre only Engine holds: in neither list, the old one
    // carried.
    {
        GenreStick s = genreStick(fixture, "genres_one_side");
        plantGenres(s, {{s.u.genreTrack, ""}});
        auto caught = std::make_shared<Caught>();
        const SaveLoopResult saved = save(s, {std::make_shared<CatchGenres>(caught),
                                              std::make_shared<EngineGenreChange>("test:u", s, s.u, "Garage")});
        report(saved, "one side");
        assert(saved.error.isEmpty() && saved.warning.isEmpty());
        const GenresAfterCommit &g = caught->genres;
        assert(caught->ran && g.changed);
        assert(!agreedOf(g, s.u) && g.unknownKeys.empty() && "in neither list");
        assert(recorded(s, s.u) == std::optional<std::string>("") && "the old one carried");
        std::cout << "case 11 (a genre only one library got: in neither list, the old one carried) OK\n";
    }

    // 12. genresWritten() throws after the write landed.
    {
        GenreStick s = genreStick(fixture, "genres_throwing");
        setEngineGenre(s, s.t, std::string("Old"));
        plantGenres(s, {{s.t.genreTrack, "Old"}, {s.u.genreTrack, "Old"}, {s.v.genreTrack, "Kept"}});
        auto caught = std::make_shared<Caught>();
        const SaveLoopResult saved =
            save(s, {std::make_shared<CatchGenres>(caught), std::make_shared<EngineGenreChange>("test:u", s, s.u, "Dub"),
                     std::make_shared<ThrowingGenresChange>("test:t", s, s.t, s.t.genre)});
        report(saved, "throwing");
        assert(saved.error.isEmpty() && !saved.rolledBack && "a landed save is not a failed one");
        assert(saved.warning.contains(QStringLiteral("could not be read back"))
               && saved.warning.contains(QStringLiteral("genresWritten broke on purpose")));
        assert(engineGenre(s, s.t) == s.t.genre && engineGenre(s, s.u) == "Dub" && "both writes stand");
        const GenresAfterCommit &g = caught->genres;
        assert(caught->ran && g.agreed.empty() && g.changed);
        assert(g.unknownKeys == std::set<std::string>{s.u.genreTrack.first} && "the key worked out before the throw");
        assert(g.forgetAll && "a change that could not say what it wrote");
        assert(!recorded(s, s.u) && "forgotten");
        assert(!recorded(s, s.t) && "T, whose change could not say it wrote T, forgotten too");
        assert(!recorded(s, s.v) && "and every other genre: none carried as if it still held");
        std::cout << "case 12 (genresWritten throws: the save stands, every recorded genre forgotten, one warning) OK\n";
    }

    // 13. When the libraries are read.
    {
        GenreStick s = genreStick(fixture, "genres_when_read");
        plantGenres(s, {{s.u.genreTrack, "Kept"}});
        logInStep(s, false);
        const std::string companion = testing::fileBytes(companionOf(s));
        std::uint64_t reads = genreLibraryReadsForTesting();
        auto began = std::chrono::steady_clock::now();
        auto caught = std::make_shared<Caught>();
        SaveLoopResult saved =
            save(s, {std::make_shared<CatchGenres>(caught), std::make_shared<EngineRatingChange>(s, s.u, 60)});
        const auto quick = std::chrono::steady_clock::now() - began;
        report(saved, "rating, in step");
        assert(saved.error.isEmpty() && saved.warning.isEmpty());
        assert(genreLibraryReadsForTesting() == reads && "a rating on a current, in-step record opens no library");
        assert(testing::fileBytes(companionOf(s)) == companion && "the genres carried as they are");
        assert(caught->ran && caught->genres.agreed.empty() && !caught->genres.changed);

        logInStep(s, true);
        reads = genreLibraryReadsForTesting();
        began = std::chrono::steady_clock::now();
        caught = std::make_shared<Caught>();
        saved = save(s, {std::make_shared<CatchGenres>(caught), std::make_shared<EngineRatingChange>(s, s.u, 80)});
        const auto slow = std::chrono::steady_clock::now() - began;
        report(saved, "rating, not in step");
        assert(saved.error.isEmpty() && saved.warning.isEmpty());
        assert(genreLibraryReadsForTesting() == reads + 1 && "a record not in step: the libraries are read");
        assert(caught->ran && agreedOf(caught->genres, s.u) == std::optional<std::string>("")
               && caught->genres.agreed.size() == AgreeingWithoutGenre && "every agreeing file handed on (T's Engine genre differs)");
        const auto ms = [](auto d) { return std::chrono::duration_cast<std::chrono::milliseconds>(d).count(); };
        std::cout << "case 13 (a rating on a current, in-step record reads no library, " << ms(quick)
                  << " ms; not in step reads them, " << ms(slow) << " ms) OK\n";

        // Without the rekordbox path no record is written: a rating reads
        // no library, whether the record is in step or not; a genre does.
        const std::string companionNow = testing::fileBytes(companionOf(s));
        reads = genreLibraryReadsForTesting();
        saved = save(s, {std::make_shared<EngineRatingChange>(s, s.u, 40)}, false);
        report(saved, "rating, no rekordbox path");
        assert(saved.error.isEmpty() && saved.warning.isEmpty());
        assert(genreLibraryReadsForTesting() == reads && "a rating on an Engine-only save opens no library");
        assert(testing::fileBytes(companionOf(s)) == companionNow);
        saved = save(s, {std::make_shared<EngineGenreChange>("test:u2", s, s.u, "Dub")}, false);
        report(saved, "genre, no rekordbox path");
        assert(saved.error.isEmpty());
        assert(genreLibraryReadsForTesting() == reads + 1 && "a genre written: read back");
        std::cout << "case 13b (no rekordbox path: a rating reads no library, a genre does) OK\n";
    }

    // 14. Undo of an Engine-only save.
    for (const bool withRekordbox : {true, false}) {
        GenreStick s = genreStick(fixture, withRekordbox ? "genres_undo" : "genres_undo_no_pdb_path");
        setEngineGenre(s, s.t, std::string("Old"));
        plantGenres(s, {{s.t.genreTrack, "Old"}});
        const std::string companion = testing::fileBytes(companionOf(s));
        const SaveLoopResult saved =
            save(s, {std::make_shared<EngineGenreChange>("test:t", s, s.t, s.t.genre)}, withRekordbox);
        report(saved, "engine only");
        assert(saved.error.isEmpty() && recorded(s, s.t) == std::optional<std::string>(s.t.genre));
        const SaveLoopResult undone =
            testing::undoSave(saved, withRekordbox ? s.stick.pioneerPath() : QString(), s.stick.enginePath());
        report(undone, "undo");
        assert(undone.error.isEmpty());
        assert(engineGenre(s, s.t) == "Old" && testing::fileBytes(companionOf(s)) == companion
               && "Undo puts the companion back with m.db");
        std::cout << "case 14 (Undo of an Engine-only save puts the companion back; "
                  << (withRekordbox ? "with" : "without") << " the rekordbox path) OK\n";
    }

    // 14b. Sync's own genre write (RestoreMetadataChange) says what it wrote:
    //      without the rekordbox path that alone gets the genre recorded.
    {
        GenreStick s = genreStick(fixture, "genres_restore_change");
        setEngineGenre(s, s.t, std::string("Old"));
        plantGenres(s, {{s.t.genreTrack, "Old"}});
        domain::MetadataRestoreProposal proposal;
        for (const auto &track : infrastructure::engine::LibdjinteropEngineReader(s.stick.engineUtf8()).readTracks()) {
            if (track.sourceId == s.t.engineId) {
                proposal.stickTrack = track;
            }
        }
        assert(proposal.stickTrack.genre == "Old");
        proposal.genreOffered = true;
        proposal.genre = s.t.genre;
        const auto change = std::make_shared<RestoreMetadataChange>(QStringLiteral("engine"), s.stick.enginePath(),
                                                                    QString::fromStdString(s.t.engineId), proposal);
        assert(change->genresWritten().empty());
        const SaveLoopResult saved = save(s, {change}, false);
        report(saved, "restore change");
        assert(saved.error.isEmpty() && engineGenre(s, s.t) == s.t.genre);
        assert(change->genresWritten() == std::vector<std::string>{proposal.stickTrack.filePath});
        assert(recorded(s, s.t) == std::optional<std::string>(s.t.genre) && "recorded from what the change said");
        std::cout << "case 14b (Sync's genre write reports its track; without the rekordbox path it is recorded "
                     "from that) OK\n";
    }

    // 14c. The genre write fails (a trigger in m.db refuses it): not
    //      written, not counted, said, and the change left alone.
    {
        GenreStick s = genreStick(fixture, "genres_restore_fails");
        setEngineGenre(s, s.t, std::string("Old"));
        plantGenres(s, {{s.t.genreTrack, "Old"}});
        const bool trigger = testing::sqlExec(
            s.stick.db, "CREATE TRIGGER refuse_genre BEFORE UPDATE OF genre ON Track BEGIN SELECT RAISE(ABORT, "
                        "'no genre here'); END;");
        assert(trigger);
        (void)trigger;
        domain::MetadataRestoreProposal proposal;
        for (const auto &track : infrastructure::engine::LibdjinteropEngineReader(s.stick.engineUtf8()).readTracks()) {
            if (track.sourceId == s.t.engineId) {
                proposal.stickTrack = track;
            }
        }
        proposal.genreOffered = true;
        proposal.genre = s.t.genre;
        const auto change = std::make_shared<RestoreMetadataChange>(QStringLiteral("engine"), s.stick.enginePath(),
                                                                    QString::fromStdString(s.t.engineId), proposal);
        const SaveLoopResult saved = save(s, {change}, false);
        report(saved, "restore change fails");
        std::cerr << "  left alone " << saved.leftAloneIds.size()
                  << ", notes: " << saved.notes.join(QStringLiteral(" | ")).toStdString() << "\n";
        assert(saved.error.isEmpty() && engineGenre(s, s.t) == "Old");
        assert(change->genresWritten().empty() && "a failed write is not written");
        assert(saved.leftAloneIds.contains(change->id()) && saved.skippedIds.contains(change->id())
               && "nor counted as done: left alone");
        assert(saved.notes.join(QLatin1Char(' ')).contains(QStringLiteral("could not be written"))
               && "and the summary says so");
        assert(saved.notes.join(QLatin1Char(' ')).contains(QStringLiteral("no genre here"))
               && saved.notes.join(QLatin1Char(' ')).contains(QStringLiteral("Check the stick, then try again."))
               && "with the reason and what to do next");
        assert(recorded(s, s.t) == std::optional<std::string>("Old") && "the record keeps what Engine has");
        std::cout << "case 14c (a genre write that fails: not written, left alone, said) OK\n";
    }

    // 14d. export.pdb and Engine agree after the save, OneLibrary does not
    //      (rekordbox exported the Device Library only): the recorded genre
    //      is not carried, or the DJ setting the old genre again on the
    //      player would read as "rekordbox changed it" and be ticked over.
    {
        GenreStick s = genreStick(fixture, "genres_onelibrary_behind");
        setEngineGenre(s, s.t, std::string("Old"));
        setOneLibraryGenre(s, s.t, "Old");
        plantGenres(s, {{s.t.genreTrack, "Old"}, {s.u.genreTrack, ""}});
        auto caught = std::make_shared<Caught>();
        const SaveLoopResult saved = save(s, {std::make_shared<CatchGenres>(caught),
                                              std::make_shared<EngineGenreChange>("test:t", s, s.t, s.t.genre)});
        report(saved, "onelibrary behind");
        assert(saved.error.isEmpty() && engineGenre(s, s.t) == s.t.genre);
        const GenresAfterCommit &g = caught->genres;
        assert(caught->ran && !agreedOf(g, s.t));
        std::cerr << "  recorded after the save: "
                  << (recorded(s, s.t) ? "\"" + *recorded(s, s.t) + "\"" : std::string("none")) << "\n";
        assert(g.unknownKeys.count(s.t.genreTrack.first) == 1 && "export.pdb and Engine agree, OneLibrary not");
        assert(!recorded(s, s.t) && "the old genre is not carried");
        assert(recorded(s, s.u) == std::optional<std::string>("") && "the others carried");
        // The DJ sets the old genre again on the player: a question, never
        // a tick of rekordbox's genre over it.
        setEngineGenre(s, s.t, std::string("Old"));
        auto facts = infrastructure::local::readEngineUpdateStickFacts(pathToUtf8(s.stick.pioneer), s.stick.engineUtf8());
        // A record trusted, as after a Sync that levelled the rest; this
        // test's own change is no Sync and leaves it out of step.
        assert(facts.baseline && facts.genresRecorded);
        facts.baseline->authorUnknown = false;
        infrastructure::engine::LibdjinteropEngineReader engineReader(s.stick.engineUtf8());
        const auto plan = domain::EngineUpdatePlanner::plan(application::buildEngineUpdateInput(
            infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(s.stick.pioneer)).readTracks(),
            engineReader.readTracks(), std::move(facts)));
        const std::string itemKey = domain::genreItemKey(s.t.genreTrack.first);
        const bool ticked = std::any_of(plan.metadataToEngine.begin(), plan.metadataToEngine.end(),
                                        [&](const auto &m) { return m.header.key == itemKey; });
        bool asked = false;
        for (const auto &c : plan.conflicts) {
            if (c.header.key == itemKey) {
                asked = true;
            }
            if (c.header.key == domain::UnrecordedGenresItemKey) {
                for (const auto &edit : c.rekordboxChoice) {
                    asked = asked || std::get<domain::MetadataEdit>(edit).header.key == itemKey;
                }
            }
        }
        assert(!ticked && asked && "asked, not ticked over the player's genre");
        std::cout << "case 14d (export.pdb and Engine agree, OneLibrary behind: not carried; the old genre set again "
                     "is asked about) OK\n";
    }

    // 15. A genre a library could not read.
    {
        GenreLibraries libs;
        libs.stickRoot = Root;
        libs.rekordbox = std::vector<domain::Track>{row("rekordbox", "Contents/Lost.mp3", "", "1"),
                                                    row("rekordbox", "Contents/Fine.mp3", "", "2")};
        libs.engine = std::vector<domain::Track>{row("engine", "Contents/Lost.mp3", "", "201"),
                                                 row("engine", "Contents/Fine.mp3", "", "202")};
        libs.engine->front().genreUnread = true;
        GenresAfterCommit g = genresFrom(libs, {});
        assert(g.agreed.size() == 1 && g.agreed.count({key("Contents/Fine.mp3"), "Contents/Fine.mp3"}) == 1
               && "an unread genre never agrees, not even as none");
        g = genresFrom(libs, {Root + "/Contents/Lost.mp3"});
        assert(g.unknownKeys == std::set<std::string>{key("Contents/Lost.mp3")} && "written and unread: unknown");
        libs.engine->front().genreUnread = false;
        libs.rekordbox->front().genreUnread = true;
        assert(genresFrom(libs, {}).agreed.size() == 1 && "export.pdb's counts as well");

        GenreStick s = genreStick(fixture, "genres_unread");
        infrastructure::genreUnreadableForTesting = [id = s.t.engineId](std::string_view format,
                                                                         std::string_view sourceId) {
            return format == "engine" && sourceId == id;
        };
        auto caught = std::make_shared<Caught>();
        domain::RekordboxBaseline next = *testing::readBaseline(s.stick);
        next.pdbSequence = testing::FixtureSequence;
        SaveLoopResult saved =
            save(s, {std::make_shared<CatchGenres>(caught),
                     std::shared_ptr<PendingChange>(ownedByRekordboxExportSync(testing::syncOntoEngine(s.stick))),
                     std::make_shared<RecordRekordboxBaselineChange>(root(s), next,
                                                                     RecordRekordboxBaselineChange::AppliedBy{})});
        report(saved, "unread, sync");
        assert(saved.error.isEmpty());
        assert(caught->ran && !agreedOf(caught->genres, s.t) && "T's Engine genre unread: not agreed");
        assert(caught->genres.agreed.size() == AgreeingWithoutGenre && agreedOf(caught->genres, s.u));
        caught = std::make_shared<Caught>();
        saved = save(s, {std::make_shared<CatchGenres>(caught),
                         std::make_shared<EngineGenreChange>("test:t", s, s.t, s.t.genre)});
        report(saved, "unread, written");
        assert(saved.error.isEmpty());
        assert(caught->genres.unknownKeys == std::set<std::string>{s.t.genreTrack.first} && !agreedOf(caught->genres, s.t));
        infrastructure::genreUnreadableForTesting = nullptr;

        {
            const std::string file = pathToUtf8(s.stick.pioneer / "rekordbox" / "exportLibrary.db");
            infrastructure::onelibrary::SqlCipherLibrary lib;
            infrastructure::onelibrary::SqlCipherDb db(lib, file, false);
            db.exec(infrastructure::onelibrary::oneLibraryKeyPragma(file));
            db.exec("UPDATE content SET genre_id = 987654 WHERE content_id = " + s.u.oneLibraryId + ";");
        }
        const auto oneLibrary =
            infrastructure::onelibrary::OneLibraryReader(pathToUtf8(s.stick.pioneer), infrastructure::ReadFor::Writing)
                .readTracks();
        std::size_t unread = 0;
        for (const auto &r : oneLibrary) {
            if (r.genreUnread) {
                ++unread;
                assert(r.sourceId == s.u.oneLibraryId && r.genre.empty());
            }
        }
        assert(unread == 1 && "a genre_id naming no genre row reads as unread");
        std::cout << "case 15 (a genre a library could not read: never agreed, unknown when written) OK\n";
    }

    // 16. recordGenresAlone without a stick root.
    {
        GenreStick s = genreStick(fixture, "genres_no_root");
        plantGenres(s, {{s.u.genreTrack, "Kept"}});
        const std::string companion = testing::fileBytes(companionOf(s));
        const fs::path was = fs::current_path();
        fs::current_path(pathFromUtf8(root(s)));  // where a relative Seabass/ would land
        application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, QString(), QString());
        assert(ctx.stickRoot().empty());
        SaveContext::AfterCommit after;
        after.succeeded = true;
        after.genres.changed = true;
        after.genres.unknownKeys = {s.u.genreTrack.first};
        const QString warning = recordOriginLedger(ctx, BaselineAtSaveStart{}, after, "genre-test");
        fs::current_path(was);
        assert(warning.isEmpty() && testing::fileBytes(companionOf(s)) == companion
               && "no stick root: nothing written, not under the working directory");
        std::cout << "case 16 (no stick root: recordGenresAlone writes nothing) OK\n";
    }

    // 17. Restore Metadata's genre (#368 S5), as the Restore page plans it:
    //     the track folded from its rows, so its genre is rekordbox's and the
    //     Engine row's own is none.
    {
        // The proposal the Restore page stages on Engine's row of `track`.
        const auto restoreOf = [](const GenreStick &s, const Track &track, const std::string &rekordbox,
                                  const std::string &engine, const std::string &backup, bool unread = false) {
            pointEngineRowAtTheFile(s, track);
            domain::MetadataRestoreProposal proposal;
            proposal.stickTrack.filePath = track.filePath;
            proposal.stickTrack.title = "Restored";
            proposal.stickTrack.genre = !rekordbox.empty() ? rekordbox : engine;
            proposal.stickTrack.catalogRows = {{.format = "rekordbox", .sourceId = "1", .genre = rekordbox},
                                               {.format = "engine", .sourceId = track.engineId, .genre = engine}};
            proposal.stickTrack.genreUnread = unread;
            proposal.genreOffered = true;
            proposal.genre = backup;
            return std::make_shared<RestoreMetadataChange>(QStringLiteral("engine"), s.stick.enginePath(),
                                                           QString::fromStdString(track.engineId), proposal);
        };
        const auto notesOf = [](const SaveLoopResult &saved) { return saved.notes.join(QLatin1Char(' ')); };

        // rekordbox has the genre, Engine none: written, in rekordbox's
        // spelling, and the libraries agree after it.
        {
            GenreStick s = genreStick(fixture, "genres_restore_gap");
            setEngineGenre(s, s.t, std::nullopt);
            plantGenres(s, {{s.t.genreTrack, ""}});
            const auto change = restoreOf(s, s.t, s.t.genre, "", s.t.genre);
            const SaveLoopResult saved = save(s, {change}, false);
            report(saved, "restore gap");
            assert(saved.error.isEmpty() && engineGenre(s, s.t) == s.t.genre
                   && "measured against the Engine row's own genre, not the folded one");
            assert(!saved.leftAloneIds.contains(change->id()) && change->genresWritten().size() == 1);
            assert(recorded(s, s.t) == std::optional<std::string>(s.t.genre) && "agreed: recorded");
        }
        // Engine got a genre after the page read it: left alone, said so.
        {
            GenreStick s = genreStick(fixture, "genres_restore_since");
            setEngineGenre(s, s.t, std::nullopt);
            const auto change = restoreOf(s, s.t, s.t.genre, "", s.t.genre);
            setEngineGenre(s, s.t, std::string("Player"));
            const SaveLoopResult saved = save(s, {change}, false);
            report(saved, "restore since");
            assert(saved.error.isEmpty() && engineGenre(s, s.t) == "Player");
            assert(saved.leftAloneIds.contains(change->id()) && change->genresWritten().empty());
            assert(notesOf(saved).contains(QStringLiteral("it changed in Engine DJ after you chose this")));
        }
        // Engine's genre could not be read: left alone, and not as changed.
        {
            GenreStick s = genreStick(fixture, "genres_restore_unread");
            setEngineGenre(s, s.t, std::nullopt);
            const auto change = restoreOf(s, s.t, "", "", "Deep", true);
            const SaveLoopResult saved = save(s, {change}, false);
            report(saved, "restore unread");
            assert(saved.error.isEmpty() && engineGenre(s, s.t) == "<null>");
            assert(saved.leftAloneIds.contains(change->id()) && change->genresWritten().empty());
            assert(!notesOf(saved).contains(QStringLiteral("changed in Engine DJ"))
                   && notesOf(saved).contains(QStringLiteral("could not be read"))
                   && notesOf(saved).contains(QStringLiteral("Check the stick, then try again.")));
            // What the change says it does names every field once.
            domain::MetadataRestoreProposal three;
            three.stickTrack.title = "Drei";
            three.ratingOffered = three.commentOffered = three.genreOffered = true;
            three.rating = 4;
            assert(RestoreMetadataChange(QStringLiteral("engine"), s.stick.enginePath(), QStringLiteral("1"), three).description()
                   == QStringLiteral("Put the stored rating, comment and genre back on \"Drei\""));
        }
        // No genre in rekordbox: the backup's goes into Engine alone. The
        // libraries differ after it, and the recorded "" is carried (Q5): the
        // next Sync keeps Engine's genre and ticks nothing. Undo puts back
        // m.db and the companion.
        {
            GenreStick s = genreStick(fixture, "genres_restore_engine_only");
            plantGenres(s, {{s.u.genreTrack, ""}, {s.v.genreTrack, ""}});
            const std::string companion = testing::fileBytes(companionOf(s));
            const auto change = restoreOf(s, s.u, "", "", "Deep");
            const SaveLoopResult saved = save(s, {change});
            report(saved, "restore engine only");
            assert(saved.error.isEmpty() && engineGenre(s, s.u) == "Deep" && change->genresWritten().size() == 1);
            assert(recorded(s, s.u) == std::optional<std::string>("") && "not forgotten: carried");
            assert(recorded(s, s.v) == std::optional<std::string>(""));
            auto facts = infrastructure::local::readEngineUpdateStickFacts(pathToUtf8(s.stick.pioneer), s.stick.engineUtf8());
            assert(facts.baseline && facts.genresRecorded);
            facts.baseline->authorUnknown = false;  // as after a Sync that levelled the rest (see 14d)
            infrastructure::engine::LibdjinteropEngineReader engineReader(s.stick.engineUtf8());
            const auto plan = domain::EngineUpdatePlanner::plan(application::buildEngineUpdateInput(
                infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(s.stick.pioneer)).readTracks(),
                engineReader.readTracks(), std::move(facts)));
            const std::string itemKey = domain::genreItemKey(s.u.genreTrack.first);
            assert(std::none_of(plan.metadataToEngine.begin(), plan.metadataToEngine.end(),
                                [&](const auto &m) { return m.header.key == itemKey; }));
            for (const auto &c : plan.conflicts) {
                assert(c.header.key != itemKey);
                for (const auto &edit : c.rekordboxChoice) {
                    assert(!std::holds_alternative<domain::MetadataEdit>(edit)
                           || std::get<domain::MetadataEdit>(edit).header.key != itemKey);
                }
            }
            const auto kept = std::find_if(plan.engineOwnKept.begin(), plan.engineOwnKept.end(),
                                           [&](const auto &k) { return k.header.key == itemKey; });
            assert(kept != plan.engineOwnKept.end() && kept->header.reason == domain::EngineUpdateReason::EngineOwn
                   && kept->header.reasonText.find("on the player") == std::string::npos
                   && "Engine's own, kept, without a word about the player");
            const SaveLoopResult undone = testing::undoSave(saved, s.stick.pioneerPath(), s.stick.enginePath());
            report(undone, "undo restore");
            assert(undone.error.isEmpty() && engineGenre(s, s.u) == "<null>"
                   && testing::fileBytes(companionOf(s)) == companion && "Undo puts m.db and the companion back");
        }
        std::cout << "case 17 (Restore Metadata's genre: against Engine's own row, left alone when changed or "
                     "unread, carried when the libraries differ, undone) OK\n";
    }

    // 18. #474: two files that share a path key are recorded under keys of
    //     their own (RecordRekordboxBaselineChange::keyTracksBy), while
    //     genresFrom speaks of the plain key. A twin written and not read
    //     back is forgotten under its own key too, never carried; a genre
    //     agreed for its exact path is recorded under its own key.
    {
        const std::string composed = "Contents/Caf\xc3\xa9.mp3";
        const std::string decomposed = "Contents/Cafe\xcc\x81.mp3";
        const std::string plain = key(composed);
        // Each file's own key is its path as spelled (StickTrackKeys).
        const GenreTrack a{composed, composed};
        const GenreTrack b{decomposed, decomposed};
        assert(a.first != plain && b.first != plain && key(decomposed) == plain);
        GenresAfterCommit written;
        written.unknownKeys = {plain};  // what genresFrom says of a written twin (case 2)
        written.changed = true;
        const auto forgotten =
            infrastructure::local::genresToRecord({a, b}, {{a, "House"}, {b, "Techno"}}, written);
        assert(forgotten.empty() && "a twin written and not read back: nothing carried under its own key");
        GenresAfterCommit agreed;
        agreed.agreed = {{GenreTrack{plain, composed}, "Deep"}};
        const auto found = infrastructure::local::genresToRecord({a}, {{a, "House"}}, agreed);
        assert(found == (std::map<GenreTrack, std::string>{{a, "Deep"}}) && "agreed for its path: recorded under its own key");
        std::cout << "case 18 (twins under keys of their own: forgotten when written, agreed by the exact path) OK\n";
    }

    // 19. #474 on real files: genresFrom never agrees a genre across two
    //     files of one key. Told apart, rekordbox listing one and Engine the
    //     other: neither is in both libraries, so nothing is agreed. Where
    //     the stick cannot tell (a third spelling that opens nothing beside
    //     both files): no genre, and the key is forgotten.
    {
        const fs::path twinRoot = testing::scratchRoot() / "genres_twin_files";
        fs::remove_all(twinRoot);
        fs::create_directories(twinRoot / "Contents");
        const std::string composed = "Contents/Caf\xc3\xa9.mp3";
        const std::string decomposed = "Contents/Cafe\xcc\x81.mp3";
        const std::string capitals = "Contents/CAF\xc3\x89.mp3";
        for (const std::string &file : {composed, decomposed}) {
            std::ofstream(twinRoot / pathFromUtf8(file), std::ios::binary) << file;
        }
        const TwinsListed listed(twinRoot / "Contents", "case 19");
        const bool keepsCase = !fs::exists(twinRoot / pathFromUtf8(capitals));
#if defined(__linux__)
        if (!listed.real() || !keepsCase) {
            std::cerr << "FAIL: case 19 needs a disk that keeps both forms of an accent and letter case apart\n";
            return 1;
        }
#endif
        const std::string stickRoot = pathToUtf8(twinRoot);
        const auto at = [&](const std::string &format, const std::string &relative, const std::string &id) {
            domain::Track t = row(format, relative, "House", id);
            t.filePath = stickRoot + "/" + relative;
            t.fileSizeBytes = relative.size();
            return t;
        };
        GenreLibraries apart;
        apart.stickRoot = stickRoot;
        apart.rekordbox = std::vector<domain::Track>{at("rekordbox", composed, "1")};
        apart.engine = std::vector<domain::Track>{at("engine", decomposed, "201")};
        const GenresAfterCommit told = genresFrom(apart, {});
        if (!told.agreed.empty()) {
            std::cerr << "case 19: agreed across two files: " << told.agreed.begin()->first.second << " = "
                      << told.agreed.begin()->second << "\n";
        }
        assert(told.agreed.empty() && "rekordbox's file and Engine's other file are not one track");

        const auto neitherAgreedNorKept = [&](const std::string &engineFile) {
            GenreLibraries unsure;
            unsure.stickRoot = stickRoot;
            unsure.rekordbox = std::vector<domain::Track>{at("rekordbox", composed, "1")};
            unsure.engine = std::vector<domain::Track>{at("engine", engineFile, "201")};
            const GenresAfterCommit cannotTell = genresFrom(unsure, {});
            assert(cannotTell.agreed.empty() && "twins the stick cannot tell apart get no genre");
            assert(cannotTell.unknownKeys == std::set<std::string>{key(composed)} && "and are forgotten");
        };
        if (keepsCase) {
            neitherAgreedNorKept(capitals);
        } else {
            std::cout << "case 19: this disk takes capitals for the same name, so a spelling that opens nothing is NOT CHECKED here\n";
        }
        // The same where the folder does not list: on any disk.
        infrastructure::paths::setFolderListingRuleForTesting(
            [](const fs::path &, std::set<std::string> &) { throw std::runtime_error("not listed"); });
        neitherAgreedNorKept(decomposed);
        fs::remove_all(twinRoot);
        std::cout << "case 19 (no genre agreed across two files of one key, nor where the stick cannot tell) OK\n";
    }

    // 20. #474: both twins in both libraries. A's export.pdb and Engine
    //     rows agree, B's differ. A's genre is recorded anew; B's, counted
    //     before, is carried (the difference is Sync's question, and the
    //     recorded genre is what it is asked against), never forgotten
    //     because the plain key A shares with it was agreed.
    {
        const fs::path twinRoot = testing::scratchRoot() / "genres_twin_both";
        fs::remove_all(twinRoot);
        fs::create_directories(twinRoot / "Contents");
        const std::string composed = "Contents/Caf\xc3\xa9.mp3";
        const std::string decomposed = "Contents/Cafe\xcc\x81.mp3";
        for (const std::string &file : {composed, decomposed}) {
            std::ofstream(twinRoot / pathFromUtf8(file), std::ios::binary) << file;
        }
        const TwinsListed listed(twinRoot / "Contents", "case 20");
#if defined(__linux__)
        if (!listed.real()) {
            std::cerr << "FAIL: case 20 needs a disk that keeps both forms of an accent apart\n";
            return 1;
        }
#endif
        const std::string stickRoot = pathToUtf8(twinRoot);
        const auto at = [&](const std::string &format, const std::string &relative, const std::string &genre,
                            const std::string &id) {
            domain::Track t = row(format, relative, genre, id);
            t.filePath = stickRoot + "/" + relative;
            t.fileSizeBytes = relative.size();
            return t;
        };
        GenreLibraries both;
        both.stickRoot = stickRoot;
        both.rekordbox = std::vector<domain::Track>{at("rekordbox", composed, "House", "1"),
                                                    at("rekordbox", decomposed, "Techno", "2")};
        both.engine = std::vector<domain::Track>{at("engine", composed, "House", "201"),
                                                 at("engine", decomposed, "Deep", "202")};
        const GenresAfterCommit after = genresFrom(both, {});
        // The record keys each twin as the planner does.
        const application::StickTrackKeys keys(stickRoot, {composed, decomposed}, {composed, decomposed});
        const GenreTrack a{keys.keyOf(composed), composed};
        const GenreTrack b{keys.keyOf(decomposed), decomposed};
        assert(a.first != b.first && "precondition: the record keeps the twins apart");
        const auto recorded = infrastructure::local::genresToRecord({a, b}, {{a, "Garage"}, {b, "Deep"}}, after);
        if (recorded != std::map<GenreTrack, std::string>{{a, "House"}, {b, "Deep"}}) {
            for (const auto &[track, genre] : recorded) {
                std::cerr << "case 20: recorded " << track.second << " = " << genre << "\n";
            }
        }
        assert(recorded.count(a) != 0 && recorded.at(a) == "House" && "the agreeing twin: its genre anew");
        assert(recorded.count(b) != 0 && recorded.at(b) == "Deep" && "the other twin: its recorded genre carried");
        // A's Engine genre unread: A is forgotten, B still carried.
        GenreLibraries unread = both;
        unread.engine->at(0).genreUnread = true;
        unread.engine->at(0).genre.clear();
        const auto afterUnread =
            infrastructure::local::genresToRecord({a, b}, {{a, "Garage"}, {b, "Deep"}}, genresFrom(unread, {}));
        assert(afterUnread == (std::map<GenreTrack, std::string>{{b, "Deep"}})
               && "one twin unknown: it is forgotten, the other's genre carried");
        fs::remove_all(twinRoot);
        std::cout << "case 20 (both twins in both libraries: one agrees, the other's genre is carried) OK\n";
    }

    // 21. #474: of a twin pair one file is gone. The other goes back to the
    //     plain key in the record, while the companion counted it under its
    //     own key. Its genre is one exact path's, so it is carried.
    {
        const std::string decomposed = "Contents/Cafe\xcc\x81.mp3";
        const std::string plain = key(decomposed);
        assert(plain != decomposed && "precondition: its own key was not the plain one");
        const GenreTrack before{decomposed, decomposed};
        const GenreTrack now{plain, decomposed};
        const auto carried = infrastructure::local::genresToRecord({now}, {{before, "Deep"}}, GenresAfterCommit{});
        assert(carried == (std::map<GenreTrack, std::string>{{now, "Deep"}})
               && "a twin whose partner is gone keeps its carried genre");
        std::cout << "case 21 (a twin whose partner is gone keeps its genre) OK\n";
    }

    // 22. A save writing nothing to rekordbox's side leaves PIONEER as it
    //     was: no -shm or -wal beside a WAL-mode exportLibrary.db.
    {
        GenreStick s = genreStick(fixture, "genres_pioneer_untouched");
        const fs::path db = s.stick.pioneer / "rekordbox" / "exportLibrary.db";
        // The stick as rekordbox leaves it: no -shm, an empty -wal at most
        // (left by this test's own setup).
        for (const char *side : {"-wal", "-shm"}) {
            const fs::path p = pathFromUtf8(pathToUtf8(db) + side);
            assert((!fs::exists(p) || std::string(side) == "-shm" || fs::file_size(p) == 0) && "precondition");
            fs::remove(p);
        }
        const auto pioneerBefore = filesUnder(s.stick.pioneer);
        const fs::path engineDir = pathFromUtf8(s.stick.db).parent_path();
        const auto engineBefore = namesUnder(engineDir);
        setEngineGenre(s, s.t, std::string("Old"));
        auto caught = std::make_shared<Caught>();
        const SaveLoopResult saved = save(s, {std::make_shared<CatchGenres>(caught),
                                              std::make_shared<EngineGenreChange>("test:t", s, s.t, s.t.genre)});
        report(saved, "pioneer untouched");
        assert(saved.error.isEmpty() && engineGenre(s, s.t) == s.t.genre);
        assert(caught->ran && agreedOf(caught->genres, s.t) == std::optional<std::string>(s.t.genre)
               && "precondition: the genres were read back, OneLibrary's too");
        const auto pioneerAfter = filesUnder(s.stick.pioneer);
        for (const auto &[name, bytes] : pioneerAfter) {
            const auto at = pioneerBefore.find(name);
            if (at == pioneerBefore.end()) {
                std::cerr << "  new under PIONEER: " << name << " (" << bytes.size() << " bytes)\n";
            } else if (at->second != bytes) {
                std::cerr << "  changed under PIONEER: " << name << "\n";
            }
        }
        assert(pioneerAfter == pioneerBefore && "rekordbox's side byte for byte, no new file");
        const auto engineAfter = namesUnder(engineDir);
        for (const auto &name : engineAfter) {
            if (engineBefore.count(name) == 0) {
                std::cerr << "  new beside m.db: " << name << "\n";
            }
        }
        assert(engineAfter == engineBefore && "no new file beside m.db");
        std::cout << "case 22 (a save writing nothing to rekordbox leaves PIONEER as it was) OK\n";
    }

    // 23. A copy of exportLibrary.db read before the save does not hide what
    //     the save wrote to it.
    {
        GenreStick s = genreStick(fixture, "genres_onelibrary_copy_fresh");
        setEngineGenre(s, s.t, std::string("Old"));
        setOneLibraryGenre(s, s.t, "Old");
        const auto copyBefore =
            infrastructure::onelibrary::OneLibraryReader(pathToUtf8(s.stick.pioneer), infrastructure::ReadFor::Reading)
                .readTracks();
        assert(!copyBefore.empty());
        auto caught = std::make_shared<Caught>();
        const SaveLoopResult saved =
            save(s, {std::make_shared<CatchGenres>(caught), std::make_shared<BothGenreChange>(s, s.t, s.t.genre)});
        report(saved, "onelibrary copy fresh");
        assert(saved.error.isEmpty() && engineGenre(s, s.t) == s.t.genre);
        assert(caught->ran && agreedOf(caught->genres, s.t) == std::optional<std::string>(s.t.genre)
               && "OneLibrary read back as this save wrote it");
        std::cout << "case 23 (OneLibrary read back as written, a copy read before) OK\n";
    }

    // 24. A genre edited in Browse (#370, TrackFieldEditChange) goes into
    //     every library, its genresWritten() has the record's companion
    //     take it, and the next Sync plans nothing for the track's genre.
    //     Undo Last Save then puts all three databases, the record (with
    //     its mark) and the companion back byte for byte.
    {
        GenreStick s = genreStick(fixture, "genres_browse_edit");
        setEngineGenre(s, s.t, s.t.genre);
        pointEngineRowAtStick(s, s.t);
        plantGenres(s, {{s.t.genreTrack, s.t.genre}, {s.u.genreTrack, ""}});
        const std::string itemKey = domain::genreItemKey(s.t.genreTrack.first);
        {
            const Planned before = plannedFor(planOf(s), itemKey);
            assert(!before.ticked && !before.asked && !before.kept && "precondition: in step");
        }
        const std::string edited = "Edited In Browse";
        const fs::path oneLibraryDb = s.stick.pioneer / "rekordbox" / "exportLibrary.db";
        const fs::path pdbFile = s.stick.pioneer / "rekordbox" / "export.pdb";
        const std::map<std::string, std::string> bytesBefore = {
            {"export.pdb", testing::fileBytes(pdbFile)},
            {"exportLibrary.db", testing::fileBytes(oneLibraryDb)},
            {"m.db", testing::fileBytes(pathFromUtf8(s.stick.db))},
            {"record", testing::fileBytes(testing::baselineFileOf(s.stick))},
            {"companion", testing::fileBytes(companionOf(s))},
        };
        auto caught = std::make_shared<Caught>();
        const SaveLoopResult saved =
            save(s, {std::make_shared<CatchGenres>(caught),
                     std::make_shared<TrackFieldEditChange>(
                         s.stick.pioneerPath(), s.stick.enginePath(), s.t.filePath, "T",
                         TrackFieldValue{TrackField::Genre, std::nullopt, edited},
                         findTrackRows(s.stick.pioneerPath(), s.stick.enginePath(), s.t.filePath))});
        report(saved, "browse edit");
        assert(saved.error.isEmpty() && saved.appliedIds.size() == 2);
        assert(caught->ran && caught->genres.changed && agreedOf(caught->genres, s.t) == std::optional<std::string>(edited)
               && "the change says it wrote the genre, and the record writers are handed it");
        assert(engineGenre(s, s.t) == edited);
        assert(recorded(s, s.t) == std::optional<std::string>(edited) && "the companion has the genre written");
        assert(recorded(s, s.u) == std::optional<std::string>("") && "the others stay");
        const Planned after = plannedFor(planOf(s), itemKey);
        assert(!after.ticked && !after.asked && !after.kept && "the next Sync has nothing for it");
        assert(testing::fileBytes(testing::baselineFileOf(s.stick)) != bytesBefore.at("record")
               && testing::fileBytes(companionOf(s)) != bytesBefore.at("companion") && "precondition: both written");
        const SaveLoopResult undone = testing::undoSave(saved, s.stick.pioneerPath(), s.stick.enginePath());
        report(undone, "undo");
        assert(undone.error.isEmpty());
        const std::map<std::string, std::string> bytesAfter = {
            {"export.pdb", testing::fileBytes(pdbFile)},
            {"exportLibrary.db", testing::fileBytes(oneLibraryDb)},
            {"m.db", testing::fileBytes(pathFromUtf8(s.stick.db))},
            {"record", testing::fileBytes(testing::baselineFileOf(s.stick))},
            {"companion", testing::fileBytes(companionOf(s))},
        };
        for (const auto &[file, bytes] : bytesBefore) {
            if (bytesAfter.at(file) != bytes) {
                std::cerr << file << " is not back byte for byte\n";
                assert(false && "Undo Last Save puts every file of the genre edit back");
            }
        }
        std::cout << "case 24 (a genre edited in Browse is recorded, the next Sync plans nothing, and Undo puts all "
                     "back) OK\n";
    }

    // 25. Then an export brings rekordbox's old genre back into export.pdb.
    //     It reads as rekordbox changing it, but the record's mark says
    //     Seabass wrote the recorded genre: the Sync asks, never ticks. A
    //     save about another track keeps the mark while export.pdb holds
    //     the genre written, and one after the export leaves the question
    //     open.
    {
        GenreStick s = genreStick(fixture, "genres_browse_edit_export");
        setEngineGenre(s, s.t, s.t.genre);
        pointEngineRowAtStick(s, s.t);
        pointEngineRowAtStick(s, s.u);
        plantGenres(s, {{s.t.genreTrack, s.t.genre}, {s.u.genreTrack, ""}});
        const std::string itemKey = domain::genreItemKey(s.t.genreTrack.first);
        const std::string edited = "Edited In Browse";
        const auto genreEdit = [&](const Track &track, const std::string &genre) {
            return std::make_shared<TrackFieldEditChange>(
                s.stick.pioneerPath(), s.stick.enginePath(), track.filePath, "T",
                TrackFieldValue{TrackField::Genre, std::nullopt, genre},
                findTrackRows(s.stick.pioneerPath(), s.stick.enginePath(), track.filePath));
        };
        const auto mark = [&]() -> std::optional<std::string> {
            std::string error;
            const auto record = infrastructure::local::readRekordboxBaseline(pathFromUtf8(root(s)), &error);
            assert(record && error.empty());
            const auto at = record->declined.find(itemKey);
            return at == record->declined.end() ? std::nullopt : std::optional<std::string>(at->second);
        };
        const SaveLoopResult saved = save(s, {genreEdit(s.t, edited)});
        report(saved, "browse edit");
        assert(saved.error.isEmpty() && saved.appliedIds.size() == 1);
        assert(mark() == std::optional<std::string>(domain::seabassGenreMarker(edited)) && "the record says Seabass wrote it");
        const SaveLoopResult other = save(s, {genreEdit(s.u, "Another")});
        report(other, "another track");
        assert(other.error.isEmpty() && mark() == std::optional<std::string>(domain::seabassGenreMarker(edited))
               && "a save about another track keeps the mark");
        // The export: export.pdb's row has the old genre again.
        uint32_t pdbId = 0;
        for (const auto &track :
             infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(s.stick.pioneer)).readTracks()) {
            if (track.filePath == s.t.filePath) {
                pdbId = static_cast<uint32_t>(std::stoul(track.sourceId));
            }
        }
        {
            infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(s.stick.pioneer / "rekordbox" / "export.pdb"));
            assert(pdbId != 0 && pdb.setTrackGenre(pdbId, s.t.genre) && pdb.commit());
        }
        const Planned exported = plannedFor(planOf(s), itemKey);
        assert(exported.asked && !exported.ticked && "the old genre back is asked about, never ticked over the edit");
        // A Browse save about another track answers nothing: the question
        // stays open, asked again, never ticked.
        const SaveLoopResult third = save(s, {genreEdit(s.u, "Third")});
        report(third, "another track again");
        assert(third.error.isEmpty());
        const Planned still = plannedFor(planOf(s), itemKey);
        assert(still.asked && !still.ticked && "still asked after a save that did not answer it");
        std::cout << "case 25 (an export that brings the old genre back asks; the mark lasts while it holds) OK\n";
    }

    std::cout << "genres_after_commit_test: all passed\n";
    return 0;
}
