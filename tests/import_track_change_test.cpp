// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// ImportTrackChange through the save loop, on a copy of the anonymized
// fixture as a stick with all three libraries (export.pdb,
// exportLibrary.db, Engine's m.db) and a file on "the computer" beside
// it:
// 1. the file lands on the stick, byte for byte, and every library's own
//    reader lists the track with what the one description said, and the
//    note that a track was once deleted from that place goes;
// 2. Undo Last Save takes the rows and the file away again, and has the
//    note back;
// 3. a library that refuses its row after the file was copied and
//    export.pdb written fails the change, and the save loop puts all of
//    it back: no file, no row anywhere;
// 4. a refusal known before anything is written writes nothing; a file
//    already at the destination is not replaced;
// 5 and 6. twenty imports in one save; a second import that fails takes
//    the first back;
// 7. what an interrupted import left in the folder an import copies into
//    is swept;
// 8 and 9. a save that fails in the middle (a full stick) leaves the
//    stick as it was, byte for byte;
// 10. an analysis file names a track's place when its PPTH spells it,
//    padded with zeros or decomposed, and not when it spells another;
//    10b (#509): one naming the place the file had before it was found
//    moved or respelled is told from another file's (by its place, by
//    the length it was made for, by a name a Mac cannot open there), and
//    its path is written anew for a copy;
// 11. the files an import makes beside its audio file (analysis files,
//    cover pictures, Engine's artwork) are noted for Undo in one manifest
//    write per track, and a failed save or an Undo still takes every one
//    of them away;
// 13. a file copied ahead of the save is renamed into its place, not
//    copied again, and only while it is flushed and its own bytes;
//    otherwise it is dropped and the track copied from the computer.
// 20. (#454) a track of another stick whose cue points come from rekordbox
//    takes the other stick's Engine grid only where it keeps them on the
//    beat; else rekordbox's analysis, or none without a rekordbox grid.
// 21. (#494) a file that is on the stick already is taken where it is: no
//    save, failed save or Undo writes, moves or removes it.
// 22. (#509) a track of another stick whose analysis file names the place
//    it had before only the capital of an accented letter in its name was
//    put right goes in, its copy's analysis files naming the place it has
//    now; the other stick's are not written. With both spellings two files
//    there it is refused.
// 25. (#583) a song whose rename was done and answered with an error is
//    the save's own, and goes when it goes back.
// 24. (#583) a file another program puts in a song's place while the save
//    runs, before Seabass's own or over it, is still there after the save
//    went back, for a song copied by the save and (13d) copied ahead.
// 26. (#640) Undo leaves everything as it is while a library that was not
//    part of the save lists the song it would remove, and asks where one
//    cannot be read: the song then stays.

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#ifndef _WIN32
#include <sys/stat.h>
#endif

#include "application/path_key.hpp"
#include "domain/beat_grid.hpp"
#include "domain/imported_track.hpp"
#include "gui/edit/changes/analysis_ledger_record.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/format_write_session.hpp"
#include "application/use_cases/find_unreferenced_files.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/cleanup/audio_file_walk.hpp"
#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/no_replace_rename.hpp"
#include "infrastructure/audio/mp3_lead_in_reader.hpp"
#include "infrastructure/engine/engine_cue_timeline.hpp"
#include "infrastructure/engine/libdjinterop_beat_grid_reader.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/deleted_tracks_record.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "infrastructure/rekordbox/anlz_builder.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/stick_job_gate_hold.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/big_endian.hpp"
#include "infrastructure/rekordbox/anlz_cue_codec.hpp"
#include "infrastructure/rekordbox/anlz_legacy_cue_codec.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "infrastructure/track_import/copy_ahead.hpp"
#include "infrastructure/track_import/verified_file_copy.hpp"
#include "infrastructure/work_counters.hpp"
#include "engine_change_fixture.hpp"
#include "read_stops.hpp"
#include "unlookable.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;

namespace
{

// A file on the computer: 300 KB that are no two the same in a row, so a
// copy that lost or repeated a block is not the same bytes.
fs::path makeSource(const fs::path &folder, const std::string &name)
{
    fs::create_directories(folder);
    const fs::path file = folder / pathFromUtf8(name);
    std::string bytes;
    for (int i = 0; i < 300 * 1024; ++i) {
        bytes.push_back(static_cast<char>((i * 31 + i / 251) & 0xFF));
    }
    std::ofstream(file, std::ios::binary) << bytes;
    return file;
}

domain::ImportedTrack description(const std::string &stickPath)
{
    domain::TrackTags tags;
    tags.title = "Imported S\xc3\xb6ng";
    tags.artist = "Hand Built";
    tags.album = "From Disk";
    tags.genre = "Techno";
    tags.label = "A Label";
    tags.key = "Am";
    tags.comment = "from a tag";
    tags.bpm = 126.5;
    tags.year = 2024;
    tags.trackNumber = 4;
    domain::AudioFormat audio;
    audio.durationSeconds = 200.5;
    audio.bitrate = 900;
    audio.sampleRateHz = 48000;
    audio.bitsPerSample = 24;
    return domain::describeImportedTrack(tags, audio, stickPath, "2026-11-25");
}

template <typename Reader>
const domain::Track *findByPath(const std::vector<domain::Track> &tracks, const std::string &file)
{
    const domain::Track *found = nullptr;
    for (const auto &t : tracks) {
        if (t.filePath == file) {
            assert(found == nullptr && "one row for the file");
            found = &t;
        }
    }
    return found;
}

// The file_size field of the present track row with this id, read off
// export.pdb's pages; 0 when there is no such row.
std::uint32_t pdbFileSizeOf(const std::string &pdb, std::uint32_t id)
{
    const auto u16 = [&](size_t at) {
        return static_cast<std::uint32_t>(static_cast<unsigned char>(pdb[at]) | (static_cast<unsigned char>(pdb[at + 1]) << 8));
    };
    const auto u32 = [&](size_t at) { return u16(at) | (u16(at + 2) << 16); };
    const size_t lenPage = u32(4);
    for (std::uint32_t t = 0; t < u32(8); ++t) {
        const size_t entry = 28 + 16 * t;
        if (u32(entry) != 0) {
            continue;
        }
        const std::uint32_t last = u32(entry + 12);
        for (std::uint32_t page = u32(entry + 8);; page = u32(lenPage * page + 12)) {
            const size_t base = lenPage * page;
            const bool dataPage = (static_cast<unsigned char>(pdb[base + 27]) & 0x40) == 0;
            const std::uint32_t offsets = u32(base + 24) & 0x1FFF;
            for (std::uint32_t r = 0; dataPage && r < offsets; ++r) {
                const size_t group = base + lenPage - (r / 16) * 0x24;
                const size_t row = base + 40 + u16(group - 6 - 2 * (r % 16));
                if (((u16(group - 4) >> (r % 16)) & 1) && u32(row + 72) == id) {
                    return u32(row + 16);
                }
            }
            if (page == last) {
                break;
            }
        }
    }
    return 0;
}

struct Counts
{
    size_t deviceLibrary = 0;
    size_t oneLibrary = 0;
    size_t engine = 0;
    bool operator==(const Counts &) const = default;
};

Counts countsOf(const testing::EngineChangeStick &stick)
{
    Counts counts;
    counts.deviceLibrary = infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll().size();
    counts.oneLibrary = infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)).readAll().size();
    counts.engine = infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()).readAll().size();
    return counts;
}

const QStringList AllThree{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")};

// A .DAT's bytes as far as anlzNamesPlace reads them: a file header, then
// a PPTH section holding `path` (UTF-8, written as UTF-16 big-endian) and
// `zeros` UTF-16 zeros after it.
std::string datNaming(const std::string &path, int zeros = 1)
{
    const auto bigEndian32 = [](std::uint32_t value) {
        std::string bytes(4, '\0');
        for (int i = 3; i >= 0; --i) {
            bytes[static_cast<size_t>(i)] = static_cast<char>(value & 0xFF);
            value >>= 8;
        }
        return bytes;
    };
    std::string body;
    for (const QChar c : QString::fromStdString(path)) {
        body += static_cast<char>(c.unicode() >> 8);
        body += static_cast<char>(c.unicode() & 0xFF);
    }
    body += std::string(static_cast<size_t>(zeros) * 2, '\0');
    const std::string section = "PPTH" + bigEndian32(16) + bigEndian32(static_cast<std::uint32_t>(16 + body.size()))
                                + bigEndian32(static_cast<std::uint32_t>(body.size())) + body;
    return "PMAI" + bigEndian32(28) + bigEndian32(static_cast<std::uint32_t>(28 + section.size())) + std::string(16, '\0')
           + section;
}

// A case's stick goes with the case: each is 215 MB, and all of them kept
// to the end filled a 4 GB disk.
struct RemovedAfterwards
{
    fs::path root;
    ~RemovedAfterwards()
    {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};

// Too little room on the disk, for one, is said and not only asserted.
void startCopying(infrastructure::track_import::CopyAhead &copy)
{
    const std::string refused = copy.start();
    if (!refused.empty()) {
        std::cerr << "FAILED: the copy ahead did not start: " << refused << "\n";
    }
    assert(refused.empty());
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: import_track_change_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = pathFromUtf8(argv[1]);
    testing::sandboxSeabassHome(testing::scratchRoot() / "import_track_home");
    const fs::path computer = testing::scratchRoot() / "import_track_computer";
    fs::remove_all(computer);
    const fs::path source = makeSource(computer, "song from disk.flac");
    const std::string sourceBytes = testing::fileBytes(source);
    const std::string stickPath = "/Contents/Hand Built/From Disk/04 Imported S\xc3\xb6ng.flac";

    // 1 and 2: the import, and its Undo.
    {
        const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "import_track_stick");
        const RemovedAfterwards stickGoes{stick.root};
        testing::levelImportCounter(stick);
        const fs::path pdb = stick.pioneer / "rekordbox" / "export.pdb";
        const std::string pdbBefore = testing::fileBytes(pdb);
        const Counts before = countsOf(stick);
        assert(before.deviceLibrary > 1000 && before.oneLibrary > 1000 && before.engine > 1000);
        const fs::path destination = stick.root / "Contents" / "Hand Built" / "From Disk" / pathFromUtf8("04 Imported S\xc3\xb6ng.flac");
        assert(!fs::exists(destination));
        const fs::path companion = infrastructure::paths::stickRekordboxBaselineMore(stick.root);
        fs::create_directories(companion.parent_path());
        std::string noteError;
        assert(infrastructure::local::noteTracksDeleted(
            stick.root, {{"2026-12-25", "Hand Built", "Imported", 200, stickPath.substr(1)}, {"2026-12-25", "A", "Other", 4, "Contents/Other.mp3"}},
            [](const std::string &) {}, &noteError));
        const std::string notesBefore = testing::fileBytes(companion);

        auto change = std::make_shared<ImportTrackChange>(pathToUtf8(source), pathToQString(stick.root), stick.pioneerPath(),
                                                          stick.enginePath(), description(stickPath), AllThree, 1);
        assert(change->id() == QStringLiteral("addcue:import-track:") + QString::fromStdString(stickPath));
        assert(change->owner() == QStringLiteral("addcue") && "staged beside Browse's playlist edits");
        assert(change->unit() == QStringLiteral("tracks") && change->verb() == QStringLiteral("imported"));
        assert(change->description() == QString::fromUtf8("Import \"Imported S\xc3\xb6ng, Hand Built\""));
        assert(change->unitKeys().contains(ImportTrackChange::unitKeyFor(stickPath)));
        assert(change->formatsTouched() == AllThree);
        assert(change->destinationFile() == pathToUtf8(destination));
        assert(change->genresWritten().empty() && "no genre written before it ran (#368)");

        const SaveLoopResult saved = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
        if (!saved.error.isEmpty()) {
            std::cerr << "save: " << saved.error.toStdString() << "\n";
        }
        assert(saved.error.isEmpty() && saved.skippedIds.isEmpty() && saved.appliedIds == QStringList{change->id()});
        assert(testing::fileBytes(destination) == sourceBytes && "the file is on the stick, byte for byte");
        assert(testing::fileBytes(source) == sourceBytes && "and the one on the computer is as it was");
        assert(change->deviceLibraryId() > 0 && change->oneLibraryId() > 0 && change->engineId() > 0);
        // #368: each new row carries the tag's genre, so the save is told
        // the file's genre was written.
        assert(change->genresWritten() == std::vector<std::string>{pathToUtf8(destination)});

        const Counts after = countsOf(stick);
        assert(after.deviceLibrary == before.deviceLibrary + 1 && after.oneLibrary == before.oneLibrary + 1
               && after.engine == before.engine + 1);
        const std::string file = pathToUtf8(destination);
        {
            const auto tracks = infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll();
            const domain::Track *t = findByPath<void>(tracks, file);
            assert(t && t->title == "Imported S\xc3\xb6ng" && t->artist == "Hand Built" && t->album == "From Disk");
            assert(t->bpm == 126.5 && t->key == "Am" && t->durationSeconds == 200.0 && t->comment == "from a tag");
            assert(t->sourceId == std::to_string(change->deviceLibraryId()));
            assert(pdbFileSizeOf(testing::fileBytes(pdb), change->deviceLibraryId()) == sourceBytes.size()
                   && "the size is the copy's");
        }
        {
            const auto tracks = infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)).readAll();
            const domain::Track *t = findByPath<void>(tracks, file);
            assert(t && t->title == "Imported S\xc3\xb6ng" && t->artist == "Hand Built" && t->album == "From Disk");
            assert(t->bpm == 126.5 && t->durationSeconds == 200.0);
            assert(t->sourceId == std::to_string(change->oneLibraryId()));
            infrastructure::onelibrary::SqlCipherLibrary lib;
            infrastructure::onelibrary::SqlCipherDb raw(lib, pathToUtf8(stick.pioneer / "rekordbox" / "exportLibrary.db"), true);
            raw.exec(infrastructure::onelibrary::oneLibraryKeyPragma(pathToUtf8(stick.pioneer / "rekordbox" / "exportLibrary.db")));
            infrastructure::onelibrary::SqlCipherStatement size(raw, "SELECT fileSize FROM content WHERE content_id = ?");
            size.bindInt64(1, change->oneLibraryId());
            assert(size.step() && size.columnInt64(0) == static_cast<int64_t>(sourceBytes.size()));
        }
        {
            const auto tracks = infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()).readAll();
            const domain::Track *t = findByPath<void>(tracks, file);
            assert(t && t->title == "Imported S\xc3\xb6ng" && t->artist == "Hand Built" && t->album == "From Disk");
            // Engine keeps a length in whole seconds.
            assert(t->bpm == 126.5 && t->key == "Am" && t->durationSeconds == 200.0 && t->comment == "from a tag");
            const std::string id = std::to_string(change->engineId());
            const auto row = testing::sqlRows(stick.db, "SELECT genre, label, year, playOrder, isAnalyzed, fileBytes, path "
                                                        "FROM Track WHERE id = " + id + ";");
            assert(row.size() == 1 && row[0][0] == "Techno" && row[0][1] == "A Label" && row[0][2] == "2024" && row[0][3] == "4");
            assert(row[0][4] == "0" && "left for the player to analyse");
            assert(row[0][5] == std::to_string(sourceBytes.size()) && "the size is the copy's, not a tag's");
            assert(row[0][6] == "../Contents/Hand Built/From Disk/04 Imported S\xc3\xb6ng.flac");
        }
        const auto notes = infrastructure::local::deletedTracks(stick.root);
        assert(notes.size() == 1 && notes[0].title == "Other" && "the note of that place is gone, another's stays");
        std::cout << "case 1 (the file on the stick byte for byte; the track in all three libraries, the same in each) OK\n";

        const SaveLoopResult undone = testing::undoSave(saved, stick.pioneerPath(), stick.enginePath());
        assert(undone.error.isEmpty());
        assert(!fs::exists(destination) && "Undo takes the copied file away again");
        assert(countsOf(stick) == before);
        assert(testing::fileBytes(pdb) == pdbBefore && "export.pdb is its own bytes again");
        assert(testing::fileBytes(source) == sourceBytes);
        assert(testing::fileBytes(companion) == notesBefore && "and the notes of what was deleted");
        std::cout << "case 2 (Undo: no file on the stick, no row in any library) OK\n";
    }

    // 3. OneLibrary refuses its row (a schema this build does not know),
    //    after the copy and after export.pdb's row: the change fails and
    //    all of it is put back.
    {
        const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "import_track_refused");
        const RemovedAfterwards stickGoes{stick.root};
        testing::levelImportCounter(stick);
        {
            infrastructure::onelibrary::SqlCipherLibrary lib;
            infrastructure::onelibrary::SqlCipherDb raw(
                lib, pathToUtf8(stick.pioneer / "rekordbox" / "exportLibrary.db"), false);
            raw.exec(infrastructure::onelibrary::oneLibraryKeyPragma(pathToUtf8(stick.pioneer / "rekordbox" / "exportLibrary.db")));
            raw.exec("ALTER TABLE content ADD COLUMN somethingNew integer;");
        }
        const fs::path pdb = stick.pioneer / "rekordbox" / "export.pdb";
        const std::string pdbBefore = testing::fileBytes(pdb);
        const Counts before = countsOf(stick);
        const fs::path destination = stick.root / "Contents" / "Hand Built" / "From Disk" / pathFromUtf8("04 Imported S\xc3\xb6ng.flac");
        auto change = std::make_shared<ImportTrackChange>(pathToUtf8(source), pathToQString(stick.root), stick.pioneerPath(),
                                                          stick.enginePath(), description(stickPath), AllThree, 1);
        const SaveLoopResult saved = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
        assert(!saved.error.isEmpty() && saved.appliedIds.isEmpty());
        assert(saved.error.contains(QStringLiteral("content table")) && "the refusal is OneLibrary's own");
        assert(!fs::exists(destination) && "the copied file is taken back");
        assert(testing::fileBytes(pdb) == pdbBefore && "export.pdb's row is taken back");
        assert(countsOf(stick) == before);
        std::cout << "case 3 (a library that refuses its row fails the change: no file, no row anywhere) OK\n";
    }

    // 4. Refused before anything is written; and a file at the
    //    destination is not replaced.
    {
        const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "import_track_early");
        const RemovedAfterwards stickGoes{stick.root};
        testing::levelImportCounter(stick);
        const Counts before = countsOf(stick);
        const fs::path destination = stick.root / "Contents" / "Hand Built" / "From Disk" / pathFromUtf8("04 Imported S\xc3\xb6ng.flac");
        domain::ImportedTrack noRate = description(stickPath);
        noRate.sampleRateHz = 0;
        auto unprobed = std::make_shared<ImportTrackChange>(pathToUtf8(source), pathToQString(stick.root), stick.pioneerPath(),
                                                            stick.enginePath(), noRate, AllThree, 1);
        const SaveLoopResult early = testing::saveChanges({unprobed}, stick.pioneerPath(), stick.enginePath());
        assert(!early.error.isEmpty() && early.error.contains(QStringLiteral("sample rate")));
        assert(!fs::exists(destination) && countsOf(stick) == before);
        // Refused before the copy, not copied and taken back: the folder
        // the copy would have made was never there.
        assert(!fs::exists(stick.root / "Contents" / "Hand Built") && "nothing was copied");

        // What a library's writer would refuse the row for is asked
        // before the copy too: a comment that does not fit export.pdb's
        // page, a file type the Pioneer libraries have no number for.
        domain::ImportedTrack wordy = description(stickPath);
        for (int i = 0; i < 2500; ++i) {
            wordy.comment += "\xc3\xa9";
        }
        auto tooLong = std::make_shared<ImportTrackChange>(pathToUtf8(source), pathToQString(stick.root), stick.pioneerPath(),
                                                           stick.enginePath(), wordy, AllThree, 1);
        const SaveLoopResult long1 = testing::saveChanges({tooLong}, stick.pioneerPath(), stick.enginePath());
        assert(!long1.error.isEmpty() && long1.error.contains(QStringLiteral("do not fit a page")));
        assert(!fs::exists(stick.root / "Contents" / "Hand Built") && countsOf(stick) == before);
        auto ogg = std::make_shared<ImportTrackChange>(pathToUtf8(source), pathToQString(stick.root), stick.pioneerPath(),
                                                       stick.enginePath(), description("/Contents/Hand Built/x.ogg"), AllThree, 1);
        const SaveLoopResult ogg1 = testing::saveChanges({ogg}, stick.pioneerPath(), stick.enginePath());
        assert(!ogg1.error.isEmpty() && ogg1.error.contains(QStringLiteral("no file type known")));
        assert(!fs::exists(stick.root / "Contents" / "Hand Built") && countsOf(stick) == before);

        // The libraries named have to be the stick's: one left out, and
        // the two written would say what the third does not.
        auto partial = std::make_shared<ImportTrackChange>(
            pathToUtf8(source), pathToQString(stick.root), stick.pioneerPath(), stick.enginePath(), description(stickPath),
            QStringList{QStringLiteral("rekordbox"), QStringLiteral("engine")}, 1);
        const SaveLoopResult part = testing::saveChanges({partial}, stick.pioneerPath(), stick.enginePath());
        assert(!part.error.isEmpty() && part.error.contains(QStringLiteral("not the ones this import was planned for")));
        assert(!fs::exists(stick.root / "Contents" / "Hand Built") && countsOf(stick) == before);

        fs::create_directories(destination.parent_path());
        std::ofstream(destination, std::ios::binary) << "somebody's own file";
        auto change = std::make_shared<ImportTrackChange>(pathToUtf8(source), pathToQString(stick.root), stick.pioneerPath(),
                                                          stick.enginePath(), description(stickPath), AllThree, 1);
        const SaveLoopResult occupied = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
        assert(!occupied.error.isEmpty() && occupied.error.contains(QStringLiteral("not replaced")));
        assert(testing::fileBytes(destination) == "somebody's own file" && countsOf(stick) == before);

        // A file that is not there on the computer.
        fs::remove(destination);
        auto missing = std::make_shared<ImportTrackChange>(pathToUtf8(computer / "never was.flac"), pathToQString(stick.root),
                                                           stick.pioneerPath(), stick.enginePath(), description(stickPath),
                                                           AllThree, 1);
        const SaveLoopResult gone = testing::saveChanges({missing}, stick.pioneerPath(), stick.enginePath());
        assert(!gone.error.isEmpty() && !fs::exists(destination) && countsOf(stick) == before);

        // Not a change at all: no library, a library without its folder,
        // an unknown one, a track without a place.
        const auto refusedAtStaging = [&](const QStringList &libraries, const QString &pioneer, const QString &engine,
                                          const std::string &path) {
            domain::ImportedTrack t = description(stickPath);
            t.stickPath = path;
            try {
                ImportTrackChange c(pathToUtf8(source), pathToQString(stick.root), pioneer, engine, t, libraries, 1);
            } catch (const std::invalid_argument &) {
                return true;
            }
            return false;
        };
        assert(refusedAtStaging({}, stick.pioneerPath(), stick.enginePath(), stickPath));
        assert(refusedAtStaging({QStringLiteral("engine")}, stick.pioneerPath(), QString(), stickPath));
        assert(refusedAtStaging({QStringLiteral("rekordbox")}, QString(), stick.enginePath(), stickPath));
        assert(refusedAtStaging({QStringLiteral("traktor")}, stick.pioneerPath(), stick.enginePath(), stickPath));
        assert(refusedAtStaging(AllThree, stick.pioneerPath(), stick.enginePath(), "Contents/a.flac"));
        // A place that would be beside the stick, or spelled two ways.
        assert(refusedAtStaging(AllThree, stick.pioneerPath(), stick.enginePath(), "/../outside.flac"));
        assert(refusedAtStaging(AllThree, stick.pioneerPath(), stick.enginePath(), "//Contents/a.flac"));
        assert(refusedAtStaging(AllThree, stick.pioneerPath(), stick.enginePath(), "/Contents\\a.flac"));
        assert(!refusedAtStaging(AllThree, stick.pioneerPath(), stick.enginePath(), stickPath));
    }
    std::cout << "case 4 (no sample rate, an occupied destination, a missing source: nothing written; a change that "
                 "could not be one is refused when staged) OK\n";

    // 5. Twenty files in one save, which is enough for the save to write
    //    scratch copies of the databases and put them in place at the
    //    end: all of them in every library, the second with a Camelot key
    //    that Engine holds as the same key; then Undo.
    {
        const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "import_track_many");
        const RemovedAfterwards stickGoes{stick.root};
        testing::levelImportCounter(stick);
        const Counts before = countsOf(stick);
        std::vector<std::shared_ptr<PendingChange>> changes;
        std::vector<fs::path> destinations;
        for (int i = 0; i < 20; ++i) {
            const std::string name = "many " + std::to_string(i) + ".flac";
            domain::ImportedTrack t = description("/Contents/Many/" + name);
            t.title = "Many " + std::to_string(i);
            if (i == 1) {
                t.key = "8A";
            }
            destinations.push_back(stick.root / "Contents" / "Many" / name);
            changes.push_back(std::make_shared<ImportTrackChange>(pathToUtf8(makeSource(computer, name)),
                                                                  pathToQString(stick.root), stick.pioneerPath(),
                                                                  stick.enginePath(), t, AllThree, 20));
        }
        const SaveLoopResult saved = testing::saveChanges(changes, stick.pioneerPath(), stick.enginePath());
        if (!saved.error.isEmpty()) {
            std::cerr << "save: " << saved.error.toStdString() << "\n";
        }
        assert(saved.error.isEmpty() && saved.appliedIds.size() == 20);
        const Counts after = countsOf(stick);
        assert(after.deviceLibrary == before.deviceLibrary + 20 && after.oneLibrary == before.oneLibrary + 20
               && after.engine == before.engine + 20);
        for (const fs::path &destination : destinations) {
            assert(testing::fileBytes(destination) == sourceBytes);
        }
        {
            const auto engine = infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()).readAll();
            const domain::Track *camelot = findByPath<void>(engine, pathToUtf8(destinations[1]));
            assert(camelot && camelot->key == "Am" && "8A is A minor, and Engine holds it");
            const auto pioneer = infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll();
            const domain::Track *asTagged = findByPath<void>(pioneer, pathToUtf8(destinations[1]));
            assert(asTagged && asTagged->key == "8A" && "rekordbox's row keeps the tag's spelling");
        }
        const SaveLoopResult undone = testing::undoSave(saved, stick.pioneerPath(), stick.enginePath());
        assert(undone.error.isEmpty() && countsOf(stick) == before);
        for (const fs::path &destination : destinations) {
            assert(!fs::exists(destination));
        }
    }
    std::cout << "case 5 (twenty imports in one save, through scratch copies; a Camelot key in Engine; Undo) OK\n";

    // 6. A change that fails takes the save back: the track imported
    //    before it is gone again, file and rows. The second file's place
    //    is taken between staging and saving.
    {
        const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "import_track_second_fails");
        const RemovedAfterwards stickGoes{stick.root};
        testing::levelImportCounter(stick);
        const Counts before = countsOf(stick);
        const fs::path first = stick.root / "Contents" / "Two" / "first.flac";
        const fs::path second = stick.root / "Contents" / "Two" / "second.flac";
        auto one = std::make_shared<ImportTrackChange>(pathToUtf8(source), pathToQString(stick.root), stick.pioneerPath(),
                                                       stick.enginePath(), description("/Contents/Two/first.flac"), AllThree, 2);
        // Occupied by a folder: nothing a copy could replace.
        fs::create_directories(second);
        auto two = std::make_shared<ImportTrackChange>(pathToUtf8(source), pathToQString(stick.root), stick.pioneerPath(),
                                                       stick.enginePath(), description("/Contents/Two/second.flac"), AllThree, 2);
        const SaveLoopResult saved = testing::saveChanges({one, two}, stick.pioneerPath(), stick.enginePath());
        assert(!saved.error.isEmpty() && saved.error.contains(QStringLiteral("not replaced")));
        assert(!fs::exists(first) && "the first track's file went with the save");
        // What was at the second place is not the save's to remove.
        assert(fs::is_directory(second) && countsOf(stick) == before);
    }
    std::cout << "case 6 (the second import fails: the first is taken back with it) OK\n";

    // 7. The leftover of an import that did not finish (a pulled stick)
    //    in a folder an import copies into goes with the next import's
    //    save; one in another folder stays. Neither is an audio file to
    //    the stick's scans (Free Up Space, the stray file scan), which
    //    walk past it.
    {
        const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "import_track_leftover");
        const RemovedAfterwards stickGoes{stick.root};
        testing::levelImportCounter(stick);
        const fs::path folder = stick.root / "Contents" / "Hand Built" / "From Disk";
        const fs::path other = stick.root / "Contents" / "Elsewhere";
        fs::create_directories(folder);
        fs::create_directories(other);
        const std::string suffix = infrastructure::track_import::ImportTempSuffix;
        const fs::path leftover = folder / ("pulled.flac" + suffix);
        const fs::path kept = other / ("pulled.flac" + suffix);
        std::ofstream(leftover, std::ios::binary) << std::string(64 * 1024, 'x');
        std::ofstream(kept, std::ios::binary) << std::string(64 * 1024, 'y');
        const auto walked = infrastructure::cleanup::walkAudioFiles(pathToUtf8(stick.root), {});
        assert(!walked.incomplete);
        for (const auto &file : walked.files) {
            assert(file.filePath.find(suffix) == std::string::npos && "a leftover is no audio file to a scan");
        }

        auto change = std::make_shared<ImportTrackChange>(pathToUtf8(source), pathToQString(stick.root), stick.pioneerPath(),
                                                          stick.enginePath(), description(stickPath), AllThree, 1);
        const SaveLoopResult saved = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
        assert(saved.error.isEmpty());
        assert(!fs::exists(leftover) && "swept from the folder the import copied into");
        assert(fs::exists(kept) && "a folder the import did not write into is not looked at");
        assert(testing::fileBytes(folder / pathFromUtf8("04 Imported S\xc3\xb6ng.flac")) == sourceBytes);
    }
    std::cout << "case 7 (a leftover in the folder an import copies into is swept; others are left alone) OK\n";

    // 8 and 9. The stick fills in the middle of a save, after the first
    //    track is on it whole (file, cover pictures, rows in every
    //    library): the save goes back and the stick holds the files it
    //    held, byte for byte. A full stick is played by a file where a
    //    folder has to be made, which fails the write the same way and
    //    needs no stick of a size: in 8 the second track's copy, in 9 its
    //    Engine row, written after its file, its pictures and its rows in
    //    the two Pioneer libraries.
    {
        // Every file under the stick and its bytes. The folders the save
        // made stay, empty (ImportTrackChange says so); a file is either
        // as it was or not there. Not counted: Seabass's own folder, which
        // keeps the log of the save and its backups, and SQLite's -shm
        // file, an index of the -wal file that SQLite makes again and
        // removes as it opens and closes the database.
        const auto snapshot = [](const fs::path &root) {
            std::map<std::string, std::string> files;
            for (auto at = fs::recursive_directory_iterator(root); at != fs::recursive_directory_iterator(); ++at) {
                const std::string relative = pathToGenericUtf8(fs::relative(at->path(), root));
                const bool sqliteIndex = relative.size() > 4 && relative.compare(relative.size() - 4, 4, "-shm") == 0;
                if (at->is_regular_file() && !at->is_symlink() && relative.rfind("Seabass/", 0) != 0 && !sqliteIndex) {
                    files.emplace(relative, testing::fileBytes(at->path()));
                }
            }
            return files;
        };
        const auto compareSnapshots = [](const std::map<std::string, std::string> &before,
                                         const std::map<std::string, std::string> &after) {
            for (const auto &[file, bytes] : after) {
                const auto was = before.find(file);
                if (was == before.end()) {
                    std::cerr << "new on the stick: " << file << "\n";
                } else if (was->second != bytes) {
                    std::cerr << "changed on the stick: " << file << "\n";
                }
            }
            for (const auto &[file, bytes] : before) {
                if (after.count(file) == 0) {
                    std::cerr << "gone from the stick: " << file << "\n";
                }
            }
            return before == after;
        };
        // Three small pictures, as the cover reader gives them.
        const CoverReader cover = [](const std::string &) {
            return std::optional<CoverPictures>(CoverPictures{std::string(2000, 's'), std::string(6000, 'm'),
                                                              std::string(12000, 'l')});
        };
        const auto run = [&](const std::string &name, const std::function<void(const testing::EngineChangeStick &)> &fill,
                             const QString &expected) {
            const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, name);
            const RemovedAfterwards stickGoes{stick.root};
            testing::levelImportCounter(stick);
            fill(stick);
            const auto before = snapshot(stick.root);
            const Counts counts = countsOf(stick);
            auto one = std::make_shared<ImportTrackChange>(pathToUtf8(source), pathToQString(stick.root), stick.pioneerPath(),
                                                           stick.enginePath(), description("/Contents/One/first.flac"),
                                                           AllThree, 2);
            auto two = std::make_shared<ImportTrackChange>(pathToUtf8(source), pathToQString(stick.root), stick.pioneerPath(),
                                                           stick.enginePath(), description("/Contents/Full/second.flac"),
                                                           AllThree, 2);
            one->setCover(cover);
            two->setCover(cover);
            const SaveLoopResult saved = testing::saveChanges({one, two}, stick.pioneerPath(), stick.enginePath());
            std::cout << "  " << name << ": " << saved.error.toStdString() << std::endl;
            assert(!saved.error.isEmpty() && saved.error.contains(expected));
            assert(saved.rolledBack && saved.appliedIds.isEmpty());
            assert(one->deviceLibraryId() > 0 && "the first track was written whole before the second failed");
            assert(compareSnapshots(before, snapshot(stick.root)) && "the stick holds what it held, byte for byte");
            assert(countsOf(stick) == counts);
        };
        // 8. The second file's copy: a file where its folder has to be.
        run("import_track_full_copy",
            [](const testing::EngineChangeStick &stick) {
                fs::create_directories(stick.root / "Contents");
                std::ofstream(stick.root / "Contents" / "Full", std::ios::binary) << "in the way";
            },
            QStringLiteral("could not create the folder"));
        std::cout << "case 8 (the stick fills at the second track's copy: the save goes back, the stick as it was) OK\n";
        // 9. The second's Engine row, after everything else of it: a row
        //    of Engine's names a file at its place already, so Engine
        //    refuses another.
        run("import_track_full_engine",
            [](const testing::EngineChangeStick &stick) {
                const std::string id = std::to_string(
                    testing::sqlScalar(stick.db, "SELECT min(id) FROM Track WHERE path IS NOT NULL;"));
                assert(testing::sqlExec(stick.db, "UPDATE Track SET path = '../Contents/Full/second.flac', "
                                                  "filename = 'second.flac' WHERE id = " + id + ";"));
            },
            QStringLiteral("not adding a second row"));
        std::cout << "case 9 (Engine fails late for the second track: the save goes back, the stick as it was) OK\n";
    }

    // 10. Which analysis files name a track's place: their PPTH spells it,
    //     zeros after the name taken for padding, and both spellings in
    //     Unicode's composed form; any other name is refused.
    {
        const std::string composed = "/Contents/Caf\xc3\xa9/Tr\xc3\xa4" "ck.mp3";
        const std::string decomposed = "/Contents/Cafe\xcc\x81/Tra\xcc\x88" "ck.mp3";
        assert(anlzNamesPlace(datNaming(composed), composed) && "the place as rekordbox writes it");
        assert(anlzNamesPlace(datNaming(composed, 7), composed) && "zeros after the name are padding");
        assert(anlzNamesPlace(datNaming(decomposed), composed) && "a decomposed PPTH names the composed place");
        assert(anlzNamesPlace(datNaming(composed), decomposed) && "and the other way round");
        assert(anlzNamesPlace(datNaming(decomposed, 3), composed) && "padded and decomposed at once");
        assert(!anlzNamesPlace(datNaming("/Contents/Other.mp3"), composed) && "another file's place is refused");
        assert(!anlzNamesPlace(datNaming("/Contents/Caf\xc3\xa9/Tr\xc3\xa4" "ck.mp3.bak"), composed) && "a longer name is refused");
        assert(!anlzNamesPlace(datNaming("/Contents/Caf\xc3\xa9/Tr\xc3\xa4"), composed) && "the start of the name is refused");
        assert(!anlzNamesPlace(datNaming("/contents/caf\xc3\xa9/tr\xc3\xa4" "ck.mp3"), composed) && "another case is another name");
        assert(!anlzNamesPlace(datNaming(composed + "   "), composed) && "trailing spaces are part of the name");
        assert(!anlzNamesPlace(datNaming(composed, 0), composed) && "a name without its zero is refused");
        std::string junkAfterZero = datNaming(composed + std::string(1, '\0') + "x");
        assert(!anlzNamesPlace(junkAfterZero, composed) && "only zeros may follow the name");
        assert(!anlzNamesPlace(datNaming(composed), "") && "no place, no match");
        assert(!anlzNamesPlace("no section here", composed));
        std::string cut = datNaming(composed);
        cut.resize(cut.size() - 4);
        assert(!anlzNamesPlace(cut, composed) && "a section cut short is refused");
        // A broken file whose PPTH names a header, or a path, longer than
        // the bytes it has: refused, never read past the end. Code that
        // read past the end would refuse most of these as well, since
        // what lies there does not spell the place; these cases catch it
        // only by its crash, or under a sanitizer (ASan) that sees the
        // read. What they hold is the answer once the bounds are checked.
        const auto setField = [](std::string bytes, size_t offset, std::uint32_t value) {
            const size_t at = bytes.find("PPTH") + offset;
            for (int i = 3; i >= 0; --i) {
                bytes[at + static_cast<size_t>(i)] = static_cast<char>(value & 0xFF);
                value >>= 8;
            }
            return bytes;
        };
        const std::string named = datNaming(composed);
        assert(!anlzNamesPlace(setField(named, 4, 0x7FFFFFF0u), composed) && "a header past the end is refused");
        assert(!anlzNamesPlace(setField(named, 4, static_cast<std::uint32_t>(named.size())), composed)
               && "a header just past the end is refused");
        assert(!anlzNamesPlace(setField(named, 12, 0x7FFFFFF0u), composed) && "a path past the end is refused");
        const std::uint32_t pathBytes = static_cast<std::uint32_t>(named.size() - named.find("PPTH") - 16);
        assert(!anlzNamesPlace(setField(named, 12, pathBytes + 2), composed)
               && "a path one character longer than what is left is refused");
        assert(anlzNamesPlace(setField(named, 12, pathBytes), composed) && "the exact length still passes");
        std::cout << "case 10 (a padded or decomposed PPTH names its place; another name does not) OK\n";
    }

    // 10b. (#509) Whose analysis files are that name another place than the
    //     track's, and the copy's path written anew.
    {
        const fs::path root = computer / "STICK509";
        fs::remove_all(root);
        const auto put = [&](const std::string &place) {
            const fs::path file = root / pathFromUtf8(place.substr(1));
            fs::create_directories(file.parent_path());
            std::ofstream(file, std::ios::binary) << place;
        };
        const std::string place = "/Contents/New/t.flac";
        const std::string dat = "/PIONEER/USBANLZ/P001/00000001/ANLZ0000.DAT";
        put(place);
        infrastructure::rekordbox::NewAnlzInput input;
        input.trackPath = "/Contents/Old/t.flac";
        input.durationMs = 20000.0;
        input.sampleRateHz = 44100;
        const auto files = infrastructure::rekordbox::buildAnlzFiles(input);
        const auto ownerOf = [&](const std::string &named, const ListedPlaces *listed,
                                 AnlzLength length = AnlzLength::Unknown, std::string *why = nullptr) {
            return anlzOwner(datNaming(named), place, pathToUtf8(root), dat, listed, length, why);
        };
        ListedPlaces listed;
        listed.places.insert(application::normalizedPathKey(place));
        listed.analysisFiles[application::normalizedPathKey(dat)] = 1;
        assert(ownerOf(place, &listed) == AnlzOwner::ThisPlace);
        assert(anlzOwner(files.ext, place, pathToUtf8(root), dat, &listed, AnlzLength::Fits) == AnlzOwner::FormerPlace
               && "a place where nothing is and no row points: the file had it before");
        assert(ownerOf("/Contents/Old/t.flac", &listed, AnlzLength::Unknown) == AnlzOwner::FormerPlace
               && "a length not known objects to nothing");
        assert(ownerOf("/Contents/Old/t.flac", &listed, AnlzLength::DoesNotFit) == AnlzOwner::AnotherFile
               && "made for a file of another length: another version's");
        assert(ownerOf("/Contents/new/T.flac", &listed, AnlzLength::DoesNotFit) == AnlzOwner::FormerPlace
               && "only another name is judged by the length");
        std::string why;
        assert(ownerOf("/Contents/Old/t.flac", nullptr, AnlzLength::Unknown, &why) == AnlzOwner::CannotTell
               && "not without the rows");
        assert(why.find("Export the playlist again") != std::string::npos && "what to do");
        // A Mac lists a name at that place and cannot open it: it may be a
        // file there (#477).
        infrastructure::doubtAboutNameForTesting = [](const fs::path &path) {
            return path.filename() == fs::path("t.flac") && path.parent_path().filename() == fs::path("Old")
                ? infrastructure::nameTroubleCode(infrastructure::NameTrouble::Unopenable)
                : std::error_code();
        };
        why.clear();
        const AnlzOwner doubted = ownerOf("/Contents/Old/t.flac", &listed, AnlzLength::Fits, &why);
        infrastructure::doubtAboutNameForTesting = {};
        assert(doubted == AnlzOwner::CannotTell && "a name there this computer cannot open: not known to be free");
        assert(why.find("/Contents/Old/t.flac") != std::string::npos && why.find("Rename") != std::string::npos
               && "says where, and what to do");

        // The length the files say, against the file's.
        const std::map<std::string, std::string> flat{{"DAT", files.dat}, {"EXT", files.ext}};
        assert(anlzLength(flat, 20.0) == AnlzLength::Fits && "the scroll waveform's 20 s");
        assert(anlzLength(flat, 20.0 + AnlzLengthToleranceSeconds - 0.1) == AnlzLength::Fits);
        assert(anlzLength(flat, 20.0 + AnlzLengthToleranceSeconds + 0.1) == AnlzLength::DoesNotFit && "longer");
        assert(anlzLength(flat, 20.0 - AnlzLengthToleranceSeconds - 0.1) == AnlzLength::DoesNotFit && "shorter");
        assert(anlzLength(flat, 0.0) == AnlzLength::Unknown && "the file's length not known");
        assert(anlzLength({{"DAT", files.dat}}, 20.0) == AnlzLength::Unknown && "no waveform and no beat");
        assert(anlzLength({{"EXT", "not an analysis file"}}, 20.0) == AnlzLength::Unknown);
        infrastructure::rekordbox::NewAnlzInput gridded = input;
        gridded.beats = domain::beatsFromMarkers({{0, 1000.0}, {37, 19500.0}}, 20000.0);  // the last at 19.5 s
        const auto withGrid = infrastructure::rekordbox::buildAnlzFiles(gridded);
        assert(anlzLength({{"DAT", withGrid.dat}}, 20.0) == AnlzLength::Fits);
        assert(anlzLength({{"DAT", withGrid.dat}}, 19.5 - AnlzLengthToleranceSeconds - 0.1) == AnlzLength::DoesNotFit
               && "a last beat past the file's end");
        assert(anlzLength({{"DAT", withGrid.dat}}, 600.0) == AnlzLength::Fits && "the grid says only a least length");
        ListedPlaces another = listed;
        another.places.insert(application::normalizedPathKey("/Contents/Old/t.flac"));
        assert(ownerOf("/Contents/Old/t.flac", &another) == AnlzOwner::AnotherFile && "a row of another track there");
        ListedPlaces shared = listed;
        shared.analysisFiles[application::normalizedPathKey(dat)] = 2;
        assert(ownerOf("/Contents/Old/t.flac", &shared) == AnlzOwner::AnotherFile
               && "another track's rows name the same analysis files");
        put("/Contents/Kept/t.flac");
        assert(ownerOf("/Contents/Kept/t.flac", &listed) == AnlzOwner::AnotherFile && "a file no row names is there");
        assert(ownerOf("/Contents/New/../Old/t.flac", &listed) == AnlzOwner::AnotherFile && "no way out of the place");
        assert(ownerOf("/Contents/Old/a:t.flac", &listed) == AnlzOwner::AnotherFile && "no colon");
        assert(ownerOf("/Contents\\Old\\t.flac", &listed) == AnlzOwner::AnotherFile && "no backslash");
        assert(ownerOf("Contents/Old/t.flac", &listed) == AnlzOwner::AnotherFile && "only from the root");
        assert(ownerOf("/Contents/new/T.flac", nullptr) == AnlzOwner::FormerPlace
               && "another spelling of its own name, no file of its own: the rows are not needed");
        // Where capitals tell files apart, that spelling can be a file of its
        // own. On APFS, NTFS and FAT it opens the track's own file.
        const bool capitalsTellApart = !fs::exists(root / "Contents" / "New" / "T.flac");
        put("/Contents/New/T.flac");
        assert(ownerOf("/Contents/New/T.flac", &listed)
                   == (capitalsTellApart ? AnlzOwner::AnotherFile : AnlzOwner::FormerPlace)
               && "that spelling a file of its own, or the track's own file");

        const std::optional<std::string> renamed = withAnlzPlace(files.dat, place);
        assert(renamed && anlzNamesPlace(*renamed, place) && !anlzNamesPlace(*renamed, input.trackPath));
        const auto before = infrastructure::rekordbox::AnlzFile::fromBytes(files.dat, "built");
        const auto after = infrastructure::rekordbox::AnlzFile::fromBytes(*renamed, "renamed");
        assert(before.sections.size() == after.sections.size());
        for (size_t i = 0; i < before.sections.size(); ++i) {
            assert(before.sections[i].fourcc == after.sections[i].fourcc);
            assert((before.sections[i].fourcc == 0x50505448 || before.sections[i].rawBytes == after.sections[i].rawBytes)
                   && "every section but the path as it was");
        }
        infrastructure::rekordbox::NewAnlzInput there = input;
        there.trackPath = place;
        assert(*renamed == infrastructure::rekordbox::buildAnlzFiles(there).dat && "as if built for the place");
        assert(withAnlzPlace(files.twoEx, "/Contents/\xc3\x89lan.flac").has_value());
        assert(!withAnlzPlace(files.dat, "Contents/t.flac") && "a place from the root only");
        assert(!withAnlzPlace("not an analysis file", place));
        std::cout << "case 10b (an earlier place of the file, or another file's: told apart; the copy's path written) OK\n";
    }

    // 11. A track with every file an import makes beside its audio file:
    //     three analysis files, two cover pictures in each Pioneer library
    //     and Engine's artwork file. Each is noted in the save's backup
    //     record before it is written, so that Undo takes it away again,
    //     and the notes of one track go into the record's manifest in one
    //     write: a write per file was a durable rewrite of the manifest
    //     each, and on a FAT32 stick mounted with `flush` a tenth of a
    //     second of waiting at every close. Batched, they still mean what
    //     they meant: a save that fails after the first track made all of
    //     its files takes every one of them away, and so does Undo.
    {
        const fs::path wav = computer / "analysed" / "analysed.wav";
        testing::writeSilentWav(wav, 44100, 10);
        auto analysis = std::make_shared<ImportAnalysis>();
        analysis->waveform.sampleRateHz = 44100;
        analysis->waveform.sampleCount = 10 * 44100;
        analysis->waveform.entries.assign(1500, domain::WaveformEntry{0.5f, 0.5f, 0.5f, 0.5f});
        for (int i = 0; i < 20; ++i) {
            analysis->beats.push_back({i * 500.0, i % 4 + 1});
        }
        analysis->bpm = 120.0;
        ImportAnalysis::Provenance provenance;
        provenance.fileSize = fs::file_size(wav);
        provenance.fileMtimeUnix = *fileMtimeUnixOf(pathToUtf8(wav));
        analysis->provenance = provenance;
        // Pictures a reader takes for JPEGs, each its own bytes, so that
        // Engine writes its artwork file and no two tracks share one.
        int picture = 0;
        const CoverReader jpegCover = [&picture](const std::string &) {
            const std::string jpeg = std::string("\xFF\xD8\xFF\xE0", 4) + std::to_string(++picture);
            return std::optional<CoverPictures>(CoverPictures{jpeg + std::string(2000, 's'), jpeg + std::string(6000, 'm'),
                                                              jpeg + std::string(12000, 'l')});
        };
        const auto importOf = [&](const testing::EngineChangeStick &stick, const std::string &stickPath, int count) {
            domain::ImportedTrack track = description(stickPath);
            track.sampleRateHz = 44100;
            track.durationSeconds = 10.0;
            auto change = std::make_shared<ImportTrackChange>(pathToUtf8(wav), pathToQString(stick.root), stick.pioneerPath(),
                                                              stick.enginePath(), track, AllThree, count);
            change->setCover(jpegCover);
            change->setAnalysis(analysis);
            return change;
        };
        // Every file under the stick and its bytes, as cases 8 and 9 take
        // them: not Seabass's own folder, nor SQLite's -shm index.
        const auto snapshot = [](const fs::path &root) {
            std::map<std::string, std::string> files;
            for (auto at = fs::recursive_directory_iterator(root); at != fs::recursive_directory_iterator(); ++at) {
                const std::string relative = pathToGenericUtf8(fs::relative(at->path(), root));
                const bool sqliteIndex = relative.size() > 4 && relative.compare(relative.size() - 4, 4, "-shm") == 0;
                if (at->is_regular_file() && !at->is_symlink() && relative.rfind("Seabass/", 0) != 0 && !sqliteIndex) {
                    files.emplace(relative, testing::fileBytes(at->path()));
                }
            }
            return files;
        };
        const auto newFiles = [](const std::map<std::string, std::string> &before,
                                 const std::map<std::string, std::string> &after) {
            std::set<std::string> made;
            for (const auto &[file, bytes] : after) {
                if (before.count(file) == 0) {
                    made.insert(file);
                }
            }
            return made;
        };
        // The files of one track besides its audio file and the catalogs.
        const auto madeBeside = [](const std::set<std::string> &made) {
            size_t anlz = 0, pioneerArt = 0, engineArt = 0;
            for (const std::string &file : made) {
                anlz += file.rfind("PIONEER/USBANLZ/", 0) == 0;
                pioneerArt += file.rfind("PIONEER/Artwork/", 0) == 0;
                engineArt += file.find("/Artwork/") != std::string::npos && file.rfind("PIONEER/", 0) != 0;
            }
            return std::tuple{anlz, pioneerArt, engineArt};
        };
        const auto manifestWritesOf = [&](const std::string &name, int tracks) {
            const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, name);
            const RemovedAfterwards stickGoes{stick.root};
            testing::levelImportCounter(stick);
            const auto before = snapshot(stick.root);
            std::vector<std::shared_ptr<PendingChange>> changes;
            for (int i = 0; i < tracks; ++i) {
                changes.push_back(importOf(stick, "/Contents/Analysed/" + std::to_string(i) + ".wav", tracks));
            }
            infrastructure::WorkCounters::instance().reset();
            const SaveLoopResult saved = testing::saveChanges(changes, stick.pioneerPath(), stick.enginePath());
            const std::uint64_t writes = infrastructure::WorkCounters::instance().snapshot().backupManifestWrites;
            if (!saved.error.isEmpty()) {
                std::cerr << "save: " << saved.error.toStdString() << "\n";
            }
            assert(saved.error.isEmpty());
            const auto after = snapshot(stick.root);
            const auto made = newFiles(before, after);
            const auto [anlz, pioneerArt, engineArt] = madeBeside(made);
            std::cout << "  " << name << ": " << tracks << " track(s), " << writes << " manifest write(s), " << anlz
                      << " analysis, " << pioneerArt << " Pioneer picture(s), " << engineArt << " Engine artwork file(s)\n";
            assert(anlz == 3u * tracks && pioneerArt == 4u * tracks && engineArt == 1u * tracks
                   && "every kind of file an import makes, made for every track");
            // Undo takes every one of them away again.
            const SaveLoopResult undone = testing::undoSave(saved, stick.pioneerPath(), stick.enginePath());
            assert(undone.error.isEmpty());
            const auto undoneFiles = snapshot(stick.root);
            for (const std::string &file : made) {
                if (undoneFiles.count(file) != 0) {
                    std::cerr << "left after Undo: " << file << "\n";
                }
            }
            assert(newFiles(before, undoneFiles).empty() && "Undo leaves none of the files the save made");
            return writes;
        };
        const std::uint64_t one = manifestWritesOf("import_track_batch_one", 1);
        const std::uint64_t three = manifestWritesOf("import_track_batch_three", 3);
        assert(three >= one);
        const std::uint64_t perTrack = (three - one) / 2;
        std::cout << "  manifest writes per track: " << perTrack << "\n";
        // One write declares every file the import makes for a track (ANLZ,
        // pictures, Engine artwork). The beat-grid copy into Engine adds one
        // more under its own label for the track's overview file.
        assert(perTrack <= 2 && "one manifest write per track for every file it makes, not one per file");

        // A save that fails late: the second track's Engine row, after the
        // first made all of its files and the second its own Pioneer ones.
        const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "import_track_batch_rollback");
        const RemovedAfterwards stickGoes{stick.root};
        testing::levelImportCounter(stick);
        const std::string id =
            std::to_string(testing::sqlScalar(stick.db, "SELECT min(id) FROM Track WHERE path IS NOT NULL;"));
        assert(testing::sqlExec(stick.db, "UPDATE Track SET path = '../Contents/Analysed/second.wav', "
                                          "filename = 'second.wav' WHERE id = " + id + ";"));
        const auto before = snapshot(stick.root);
        auto first = importOf(stick, "/Contents/Analysed/first.wav", 2);
        auto second = importOf(stick, "/Contents/Analysed/second.wav", 2);
        const SaveLoopResult saved = testing::saveChanges({first, second}, stick.pioneerPath(), stick.enginePath());
        assert(!saved.error.isEmpty() && saved.error.contains(QStringLiteral("not adding a second row")));
        assert(saved.rolledBack && saved.appliedIds.isEmpty());
        assert(first->deviceLibraryId() > 0 && first->engineId() > 0 && "the first track was written whole");
        const auto after = snapshot(stick.root);
        for (const std::string &file : newFiles(before, after)) {
            std::cerr << "left after the failed save: " << file << "\n";
        }
        assert(after == before && "the stick holds what it held, byte for byte");
        std::cout << "case 11 (one manifest write per track for the files it makes; a failed save and Undo take "
                     "every one away) OK\n";
    }

    // 12. The import tells the Engine session how many files one track
    //     closes on the stick (nine), which the session weighs on a FAT
    //     stick with "flush". rekordbox's and OneLibrary's sessions are
    //     told none: their choice stays as it was.
    {
        const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "import_track_closes");
        const RemovedAfterwards stickGoes{stick.root};
        testing::levelImportCounter(stick);
        std::vector<std::pair<std::string, int>> sessions;
        formatWriteSessionObserverForTesting() = [&sessions](const std::string &format, int closesPerItem) {
            sessions.emplace_back(format, closesPerItem);
        };
        std::vector<std::shared_ptr<PendingChange>> changes;
        for (int i = 0; i < 2; ++i) {
            const std::string name = "closes " + std::to_string(i) + ".flac";
            domain::ImportedTrack t = description("/Contents/Closes/" + name);
            t.title = "Closes " + std::to_string(i);
            changes.push_back(std::make_shared<ImportTrackChange>(pathToUtf8(makeSource(computer, name)),
                                                                  pathToQString(stick.root), stick.pioneerPath(),
                                                                  stick.enginePath(), t, AllThree, 2));
        }
        const SaveLoopResult saved = testing::saveChanges(changes, stick.pioneerPath(), stick.enginePath());
        formatWriteSessionObserverForTesting() = {};
        assert(saved.error.isEmpty() && saved.appliedIds.size() == 2);
        bool engine = false;
        for (const auto &[format, closes] : sessions) {
            std::cout << "  session " << format << " closes per item " << closes << "\n";
            if (format == "engine") {
                engine = true;
                assert(closes == 9);
            } else {
                assert(closes == 0);
            }
        }
        assert(engine && "the import opened an Engine session");
        std::cout << "case 12 (the import's nine closes per track reach the Engine session, and only it) OK\n";
    }

    // 13. A file copied ahead (CopyAhead) is renamed into its place by
    //     the save, not copied again: the source can be gone by then. Undo
    //     takes it away as it does a file the save copied. A copy that was
    //     not flushed or whose bytes changed on the stick is dropped and
    //     removed; one made for another place is dropped and left there,
    //     since it may be another track's. The track is then copied from
    //     the computer. A save after a cancelled copy ahead
    //     (removeCopied, no setCopiedAhead) copies as before.
    {
        using infrastructure::track_import::CopyAhead;
        using infrastructure::track_import::CopyAheadFile;
        const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "import_track_ahead");
        const RemovedAfterwards stickGoes{stick.root};
        testing::levelImportCounter(stick);
        const fs::path pdb = stick.pioneer / "rekordbox" / "export.pdb";
        const std::string pdbBefore = testing::fileBytes(pdb);
        const Counts before = countsOf(stick);
        const fs::path destination = stick.root / "Contents" / "Hand Built" / "From Disk" / pathFromUtf8("04 Imported S\xc3\xb6ng.flac");
        const fs::path waiting = infrastructure::track_import::waitingNameFor(destination);
        const auto makeChange = [&](const fs::path &from) {
            return std::make_shared<ImportTrackChange>(pathToUtf8(from), pathToQString(stick.root), stick.pioneerPath(),
                                                       stick.enginePath(), description(stickPath), AllThree, 1);
        };
        const auto copyAhead = [&](const fs::path &from, bool flush) {
            auto copy = std::make_unique<CopyAhead>(stick.root, std::vector<CopyAheadFile>{{from, destination}}, CopyAhead::Options{});
            startCopying(*copy);
            copy->wait();
            assert(copy->copied(0) && fs::exists(waiting) && !fs::exists(destination));
            if (flush) {
                assert(copy->flush().empty());
            }
            return copy;
        };

        {
            const fs::path ahead = makeSource(computer, "copied ahead.flac");
            auto copy = copyAhead(ahead, true);
            fs::remove(ahead);  // a second copy would fail now
            auto change = makeChange(ahead);
            change->setCopiedAhead(*copy->copied(0));
            const SaveLoopResult saved = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
            if (!saved.error.isEmpty()) {
                std::cerr << "save: " << saved.error.toStdString() << "\n";
            }
            assert(saved.error.isEmpty() && saved.appliedIds == QStringList{change->id()});
            assert(testing::fileBytes(destination) == sourceBytes && !fs::exists(waiting));
            assert(change->deviceLibraryId() > 0 && change->oneLibraryId() > 0 && change->engineId() > 0);
            const auto row = testing::sqlRows(stick.db, "SELECT fileBytes FROM Track WHERE id = " + std::to_string(change->engineId()) + ";");
            assert(row.size() == 1 && row[0][0] == std::to_string(sourceBytes.size()));
            assert(copy->removeCopied().empty() && fs::exists(destination) && "the saved file is never removed");

            const SaveLoopResult undone = testing::undoSave(saved, stick.pioneerPath(), stick.enginePath());
            assert(undone.error.isEmpty());
            assert(!fs::exists(destination) && !fs::exists(waiting));
            assert(countsOf(stick) == before && testing::fileBytes(pdb) == pdbBefore);
            std::cout << "case 13a (a file copied ahead is renamed into place, not copied twice; Undo takes it) OK\n";
        }
        {
            // A copy ahead the save cannot take is dropped, and the track
            // copied from the computer: not flushed or changed on the stick
            // (removed), or made for another place (left for its owner).
            const auto savedFromComputer = [&](const std::shared_ptr<ImportTrackChange> &change,
                                               const fs::path &left,
                                               bool removed = true) {
                const SaveLoopResult saved = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
                if (!saved.error.isEmpty()) {
                    std::cerr << "save: " << saved.error.toStdString() << "\n";
                }
                assert(saved.error.isEmpty() && saved.appliedIds == QStringList{change->id()});
                assert(testing::fileBytes(destination) == sourceBytes && "copied from the computer");
                if (removed) {
                    assert(!fs::exists(left) && "the copy ahead that was not taken is removed");
                } else {
                    assert(fs::exists(left) && "a copy ahead made for another place is not this track's to remove");
                }
                const SaveLoopResult undone = testing::undoSave(saved, stick.pioneerPath(), stick.enginePath());
                assert(undone.error.isEmpty() && !fs::exists(destination));
                assert(countsOf(stick) == before && testing::fileBytes(pdb) == pdbBefore);
            };
            auto copy = copyAhead(source, false);
            auto change = makeChange(source);
            change->setCopiedAhead(*copy->copied(0));
            savedFromComputer(change, waiting);
            assert(copy->removeCopied().empty());

            copy = copyAhead(source, true);
            {
                std::fstream out(waiting, std::ios::binary | std::ios::in | std::ios::out);
                out.seekp(1000);
                out.put(static_cast<char>(sourceBytes[1000] ^ 0x5a));
            }
            change = makeChange(source);
            change->setCopiedAhead(*copy->copied(0));
            savedFromComputer(change, waiting);
            assert(copy->removeCopied().empty());

            const fs::path elsewhere = stick.root / "Contents" / "Hand Built" / "From Disk" / "elsewhere.flac";
            const fs::path elsewhereWaiting = infrastructure::track_import::waitingNameFor(elsewhere);
            CopyAhead other(stick.root, {{source, elsewhere}}, CopyAhead::Options{});
            startCopying(other);
            other.wait();
            assert(other.flush().empty() && fs::exists(elsewhereWaiting));
            change = makeChange(source);
            change->setCopiedAhead(*other.copied(0));
            savedFromComputer(change, elsewhereWaiting, false);
            assert(!fs::exists(elsewhere));
            assert(other.removeCopied() == std::vector<fs::path>{elsewhereWaiting} && !fs::exists(elsewhereWaiting));

            // With the computer's file gone too, the change fails, and
            // nothing is written.
            const fs::path gone = makeSource(computer, "gone after the copy.flac");
            copy = copyAhead(gone, false);
            fs::remove(gone);
            change = makeChange(gone);
            change->setCopiedAhead(*copy->copied(0));
            const SaveLoopResult failed = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
            assert(!failed.error.isEmpty() && failed.appliedIds.isEmpty());
            assert(!fs::exists(destination) && !fs::exists(waiting));
            assert(countsOf(stick) == before && testing::fileBytes(pdb) == pdbBefore);
            std::cout << "case 13b (a copy ahead not flushed, changed on the stick or made for another place is "
                         "dropped, the last left for its owner, and the track copied from the computer; without "
                         "that file the change fails) OK\n";
        }
        {
            CopyAhead::Options options;
            options.chunkSize = 4096;
            CopyAhead *self = nullptr;
            options.progress = [&](std::size_t, std::uint64_t written) {
                if (written >= 8192) {
                    self->cancel();
                }
            };
            CopyAhead copy(stick.root, {{source, destination}}, options);
            self = &copy;
            startCopying(copy);
            copy.wait();
            assert(copy.cancelled() && !copy.copied(0));
            copy.removeCopied();
            assert(!fs::exists(waiting) && !fs::exists(destination));
            auto change = makeChange(source);
            const SaveLoopResult saved = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
            assert(saved.error.isEmpty() && saved.appliedIds == QStringList{change->id()});
            assert(testing::fileBytes(destination) == sourceBytes && !fs::exists(waiting));
            const SaveLoopResult undone = testing::undoSave(saved, stick.pioneerPath(), stick.enginePath());
            assert(undone.error.isEmpty() && !fs::exists(destination) && countsOf(stick) == before);
            std::cout << "case 13c (after a cancelled copy ahead the save copies as before) OK\n";
        }
        {
            // Three tracks copied ahead; the second's place is taken by
            // between its check and its rename. The save fails and takes
            // the first back; once the CopyAhead is gone no waiting file
            // is left.
            const fs::path folder = stick.root / "Contents" / "Hand Built" / "Ahead";
            std::vector<CopyAheadFile> files;
            std::vector<std::shared_ptr<PendingChange>> changes;
            for (const char *name : {"one.flac", "two.flac", "three.flac"}) {
                files.push_back({source, folder / name});
            }
            const fs::path taken = files[1].destination;
            {
                CopyAhead copy(stick.root, files, CopyAhead::Options{});
                startCopying(copy);
                copy.wait();
                assert(copy.flush().empty() && copy.onStickCount() == 3);
                for (std::size_t index = 0; index < files.size(); ++index) {
                    auto change = std::make_shared<ImportTrackChange>(
                        pathToUtf8(source), pathToQString(stick.root), stick.pioneerPath(), stick.enginePath(),
                        description("/Contents/Hand Built/Ahead/" + pathToUtf8(files[index].destination.filename())),
                        AllThree, 3);
                    change->setCopiedAhead(*copy.copied(index));
                    changes.push_back(change);
                }
                int adding = 0;
                application::CancellationToken token;
                SaveContext ctx(token, application::NullProgressReporter::instance(),
                                [&](const QString &text) {
                                    if (text.startsWith(QStringLiteral("Adding")) && ++adding == 2) {
                                        std::ofstream(taken) << "someone's";
                                    }
                                },
                                stick.pioneerPath(), stick.enginePath());
                const SaveLoopResult saved = runSaveLoop(changes, ctx);
                assert(adding == 2 && !saved.error.isEmpty() && saved.appliedIds.isEmpty());
                assert(saved.error.contains(QStringLiteral("not replaced")));
                assert(!fs::exists(files[0].destination) && "the first track's file went with the save");
                assert(countsOf(stick) == before && testing::fileBytes(pdb) == pdbBefore);
            }
            infrastructure::drainDeferredCloses();
            // The write lock keeps other Seabasses away, not a file manager
            // or a sync program: its file stays (#583).
            assert(fs::exists(taken) && testing::fileBytes(taken) == "someone's"
                   && "the other program's file is still there");
            std::vector<std::string> left;
            if (fs::exists(folder)) {
                for (const auto &entry : fs::directory_iterator(folder)) {
                    left.push_back(pathToUtf8(entry.path().filename()));
                }
            }
            assert(left == std::vector<std::string>{"two.flac"} && "no waiting file is left");
            fs::remove_all(folder);
            std::cout << "case 13d (a place taken at the rename fails the save; no waiting file is left after it) OK\n";
        }
        {
            // 13e. The copy ahead goes between its check and its rename (a
            //      sweep of a file no CopyAhead holds any more): the track
            //      is copied from the computer, not failed.
            auto copy = copyAhead(source, true);
            auto change = makeChange(source);
            change->setCopiedAhead(*copy->copied(0));
            bool removed = false;
            const SaveLoopResult saved = [&] {
                application::CancellationToken token;
                SaveContext ctx(token, application::NullProgressReporter::instance(),
                                [&](const QString &text) {
                                    if (text.startsWith(QStringLiteral("Adding")) && !removed) {
                                        removed = fs::remove(waiting);
                                    }
                                },
                                stick.pioneerPath(), stick.enginePath());
                return runSaveLoop(std::vector<std::shared_ptr<PendingChange>>{change}, ctx);
            }();
            infrastructure::drainDeferredCloses();
            if (!saved.error.isEmpty()) {
                std::cerr << "13e save: " << saved.error.toStdString() << "\n";
            }
            assert(removed && saved.error.isEmpty() && saved.appliedIds == QStringList{change->id()});
            assert(testing::fileBytes(destination) == sourceBytes && "copied from the computer");
            const SaveLoopResult undone = testing::undoSave(saved, stick.pioneerPath(), stick.enginePath());
            assert(undone.error.isEmpty() && !fs::exists(destination));
            assert(countsOf(stick) == before && testing::fileBytes(pdb) == pdbBefore);
            std::cout << "case 13e (a copy ahead gone by its rename: the track is copied from the computer) OK\n";
        }
    }

    // 14. A copy ahead the stick did not give its source's time (the copy
    //     keeps the time it was made at): the analysis is still of this
    //     file, compared with the time the source had when it was copied,
    //     and kept.
    {
        using infrastructure::track_import::CopyAhead;
        const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "import_track_ahead_time");
        const RemovedAfterwards stickGoes{stick.root};
        testing::levelImportCounter(stick);
        const fs::path wav = computer / "ahead time" / "analysed.wav";
        testing::writeSilentWav(wav, 44100, 10);
        fs::last_write_time(wav, fs::last_write_time(wav) - std::chrono::hours(24));
        auto analysis = std::make_shared<ImportAnalysis>();
        analysis->waveform.sampleRateHz = 44100;
        analysis->waveform.sampleCount = 10 * 44100;
        analysis->waveform.entries.assign(1500, domain::WaveformEntry{0.5f, 0.5f, 0.5f, 0.5f});
        for (int i = 0; i < 20; ++i) {
            analysis->beats.push_back({i * 500.0, i % 4 + 1});
        }
        analysis->bpm = 120.0;
        ImportAnalysis::Provenance provenance;
        provenance.fileSize = fs::file_size(wav);
        provenance.fileMtimeUnix = *fileMtimeUnixOf(pathToUtf8(wav));
        // What the ledger takes for a tempo range.
        provenance.tempoMin = infrastructure::local::formatTempoBpm(70.0);
        provenance.tempoMax = infrastructure::local::formatTempoBpm(180.0);
        analysis->provenance = provenance;
        const std::string place = "/Contents/Ahead Time/analysed.wav";
        const fs::path destination = stick.root / "Contents" / "Ahead Time" / "analysed.wav";
        CopyAhead copy(stick.root, {{wav, destination}}, CopyAhead::Options{});
        startCopying(copy);
        copy.wait();
        assert(copy.flush().empty() && copy.copied(0));
        // The time the stick kept: now, not the source's.
        const fs::path waiting = copy.copied(0)->waiting;
        const auto analysisFiles = [&stick] {
            std::size_t count = 0;
            const fs::path anlz = stick.root / "PIONEER" / "USBANLZ";
            if (fs::exists(anlz)) {
                for (auto at = fs::recursive_directory_iterator(anlz); at != fs::recursive_directory_iterator(); ++at) {
                    count += at->is_regular_file();
                }
            }
            return count;
        };
        const std::size_t analysedBefore = analysisFiles();
        fs::last_write_time(waiting, fs::file_time_type::clock::now());
        domain::ImportedTrack track = description(place);
        track.sampleRateHz = 44100;
        track.durationSeconds = 10.0;
        auto change = std::make_shared<ImportTrackChange>(pathToUtf8(wav),
                                                          pathToQString(stick.root),
                                                          stick.pioneerPath(),
                                                          stick.enginePath(),
                                                          track,
                                                          AllThree,
                                                          1);
        change->setAnalysis(analysis);
        change->setCopiedAhead(*copy.copied(0));
        const SaveLoopResult saved = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
        if (!saved.error.isEmpty()) {
            std::cerr << "save: " << saved.error.toStdString() << "\n";
        }
        assert(saved.error.isEmpty() && fs::exists(destination) && !fs::exists(waiting));
        assert(analysisFiles() == analysedBefore + 3 && "the analysis is kept: its three ANLZ files are written");
        // The ledger takes the file at its place on the stick, with the
        // time the stick gave it there.
        std::string ledgerError;
        const auto ledger = infrastructure::local::readAnalysisLedger(stick.root, &ledgerError);
        const std::optional<std::int64_t> onStick = fileMtimeUnixOf(pathToUtf8(destination));
        bool recorded = false;
        for (const auto &[key, entry] : ledger) {
            recorded = recorded
                || (entry.fileSize == fs::file_size(destination) && onStick && entry.fileMtimeUnix == *onStick);
        }
        if (!recorded) {
            std::cerr << "ledger (" << ledgerError << "), " << ledger.size() << " entries; on the stick "
                      << fs::file_size(destination) << " bytes at " << onStick.value_or(-1) << "\n";
            for (const auto &[key, entry] : ledger) {
                std::cerr << "  " << key << " " << entry.fileSize << " " << entry.fileMtimeUnix << "\n";
            }
        }
        assert(ledgerError.empty() && recorded && "the ledger records the renamed file with its time on the stick");
        std::cout << "case 14 (a copy ahead without its source's time keeps its analysis) OK\n";
    }

    // 15. A track copied from another stick that a restore has begun to
    //     replace since the save was asked (#342): nothing is read from
    //     there, the change fails saying why, and nothing is written.
    {
        const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "import_track_restored_source");
        const RemovedAfterwards stickGoes{stick.root};
        testing::levelImportCounter(stick);
        const fs::path other = computer / "OTHERSTICK";
        fs::create_directories(other / "Contents");
        const fs::path onOther = other / "Contents" / "song from disk.flac";
        fs::copy_file(source, onOther, fs::copy_options::overwrite_existing);
        const Counts before = countsOf(stick);
        const fs::path destination = stick.root / "Contents" / "Hand Built" / "From Disk" / pathFromUtf8("04 Imported S\xc3\xb6ng.flac");
        auto change = std::make_shared<ImportTrackChange>(pathToUtf8(onOther), pathToQString(stick.root), stick.pioneerPath(),
                                                          stick.enginePath(), description(stickPath), AllThree, 1);
        assert(change->sourcePaths() == QStringList{pathToQString(onOther)});
        {
            const auto restoring = infrastructure::holdStickForJob(other, "restore");
            infrastructure::StickJobGate::instance().setReadsRefused(other, true);
            const SaveLoopResult refused = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
            if (!refused.error.contains(QStringLiteral("is copied from right now, so nothing is read from it"))) {
                std::cerr << "save during the restore said: " << refused.error.toStdString() << "\n";
            }
            assert(refused.error.contains(QStringLiteral("is copied from right now, so nothing is read from it")));
            assert(!fs::exists(destination) && countsOf(stick) == before && "nothing is written");
        }
        std::cout << "case 15 (a track from a stick being restored is not read or imported) OK\n";
    }

    // 16. A track from another stick whose Engine row, by the id staged,
    //     is now another file's (a restore of that stick since the
    //     export was staged gives ids to other tracks, #342): nothing of
    //     that row's analysis is taken. With the track's rekordbox
    //     analysis there (read and checked as its own), Engine's grid and
    //     overview come from that; without, the save says the track went
    //     without them. The row of the track itself is taken as before.
    {
        const fs::path other = computer / "OTHERSTICK2";
        fs::remove_all(other);
        const fs::path otherEngine = other / "Engine Library";
        fs::create_directories(otherEngine);
        fs::copy(fixture / "engine" / "Database2", otherEngine / "Database2", fs::copy_options::recursive);
        // Row 1332 of the fixture holds a grid; its file is
        // "Engine Library/Contents/10d74b.mp3".
        const std::int64_t rowId = 1332;
        // An MP3 here: Engine takes a grid for one without counting its
        // samples, which these stand-in bytes do not have.
        const std::string mp3Place = "/Contents/Hand Built/From Disk/04 Imported.mp3";
        struct Imported
        {
            bool engineAnalysed = false;
            QStringList info;
        };
        const auto importFrom = [&](const fs::path &file, const std::string &name, const std::string &place,
                                    const std::string &analysisFile, std::int64_t row) {
            const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, name);
            const RemovedAfterwards stickGoes{stick.root};
            testing::levelImportCounter(stick);
            fs::create_directories(file.parent_path());
            fs::copy_file(source, file, fs::copy_options::overwrite_existing);
            auto change = std::make_shared<ImportTrackChange>(pathToUtf8(file), pathToQString(stick.root),
                                                              stick.pioneerPath(), stick.enginePath(),
                                                              description(place), AllThree, 1);
            StickTrackSource from;
            from.engineLibraryDir = pathToUtf8(otherEngine);
            from.engineTrackId = row;
            if (!analysisFile.empty()) {
                from.pioneerRoot = pathToUtf8(other / "PIONEER");
                from.analysisFile = analysisFile;
                from.bpm = 120.0;
            }
            change->setStickSource(from);
            const SaveLoopResult saved = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
            if (!saved.error.isEmpty()) {
                std::cerr << "the import said: " << saved.error.toStdString() << "\n";
            }
            assert(saved.error.isEmpty() && "the track is imported");
            return Imported{change->engineAnalysed(), saved.info};
        };
        const Imported fromAnotherFile =
            importFrom(other / "Contents" / "song from disk.flac", "import_track_other_row", stickPath, {}, rowId);
        if (fromAnotherFile.engineAnalysed) {
            std::cerr << "the new Engine row took the analysis of another file's row\n";
        }
        assert(!fromAnotherFile.engineAnalysed && "nothing of another file's row is taken");
        const QString told = QString::fromUtf8(
            "Imported S\xc3\xb6ng, Hand Built was copied without its Engine analysis: its row on the other stick is now "
            "another track's, and it has no rekordbox analysis there to take the grid from. It plays without a beat "
            "grid until Engine DJ or the player analyses it.");
        if (!fromAnotherFile.info.contains(told)) {
            std::cerr << "the save said: " << fromAnotherFile.info.join(QStringLiteral(" | ")).toStdString() << "\n";
        }
        assert(fromAnotherFile.info.contains(told) && "the save says what was left out");

        // The track's own rekordbox analysis on the other stick: a grid
        // at 120 BPM, naming the track's place.
        const std::string analysisFile = "/PIONEER/USBANLZ/P001/00000001/ANLZ0000.DAT";
        {
            infrastructure::rekordbox::NewAnlzInput input;
            input.trackPath = mp3Place;
            input.durationMs = 200500.0;
            input.sampleRateHz = 44100;
            for (int beat = 0; beat < 400; ++beat) {
                input.beats.push_back(domain::Beat{beat * 500.0, beat % 4 + 1});
            }
            const auto files = infrastructure::rekordbox::buildAnlzFiles(input);
            const fs::path folder = other / "PIONEER" / "USBANLZ" / "P001" / "00000001";
            fs::create_directories(folder);
            std::ofstream(folder / "ANLZ0000.DAT", std::ios::binary) << files.dat;
            std::ofstream(folder / "ANLZ0000.EXT", std::ios::binary) << files.ext;
            std::ofstream(folder / "ANLZ0000.2EX", std::ios::binary) << files.twoEx;
        }
        const Imported fromItsAnlz =
            importFrom(other / "Contents" / "04 Imported.mp3", "import_track_other_row_anlz", mp3Place, analysisFile, rowId);
        if (!fromItsAnlz.engineAnalysed) {
            std::cerr << "the track's own rekordbox analysis was not taken; the save said: "
                      << fromItsAnlz.info.join(QStringLiteral(" | ")).toStdString() << "\n";
        }
        assert(fromItsAnlz.engineAnalysed && "its checked rekordbox analysis gives Engine's grid");
        assert(fromItsAnlz.info.filter(QStringLiteral("without its Engine analysis")).isEmpty() && "nothing to tell");
        // This track's own row, never analysed there (row 183 has no grid;
        // its file is "Engine Library/Contents/10080d.mp3"): its checked
        // rekordbox analysis gives the grid as well.
        const Imported fromAnUnanalysedRow = importFrom(otherEngine / "Contents" / "10080d.mp3",
                                                        "import_track_unanalysed_row", mp3Place, analysisFile, 183);
        if (!fromAnUnanalysedRow.engineAnalysed) {
            std::cerr << "a row of the track with no analysis kept its rekordbox analysis out\n";
        }
        assert(fromAnUnanalysedRow.engineAnalysed && "an unanalysed row of its own falls back to its analysis files");

        const Imported fromItsOwn =
            importFrom(otherEngine / "Contents" / "10d74b.mp3", "import_track_own_row", stickPath, {}, rowId);
        assert(fromItsOwn.engineAnalysed && "the track's own row gives its analysis");

        // #415: a file that could not be read when the export was prepared
        // is not one that is unchanged.
        {
            const fs::path unread = other / "Contents" / "unread when prepared.mp3";
            fs::create_directories(unread.parent_path());
            if (seabass::testing::makeUnlookable(unread)) {
                const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "import_track_unread_source");
                const RemovedAfterwards stickGoes{stick.root};
                testing::levelImportCounter(stick);
                const Counts before = countsOf(stick);
                auto change = std::make_shared<ImportTrackChange>(pathToUtf8(unread), pathToQString(stick.root),
                                                                  stick.pioneerPath(), stick.enginePath(),
                                                                  description(stickPath), AllThree, 1);
                StickTrackSource from;
                from.engineLibraryDir = pathToUtf8(otherEngine);
                from.engineTrackId = rowId;
                change->setStickSource(from);
                fs::remove(unread);
                fs::copy_file(source, unread);
                const SaveLoopResult saved = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
                assert(saved.error.contains(QStringLiteral("could not be read when the export was prepared")));
                assert(countsOf(stick) == before);
            }
        }

        // Another stick in the other one's place halfway through the save
        // (#371): this track has no analysis files there to tell it by, so
        // the save asks which stick it is before it reads the row, and
        // goes back whole. The same stick goes on, asked twice.
        {
            const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "import_track_swapped_row");
            const RemovedAfterwards stickGoes{stick.root};
            testing::levelImportCounter(stick);
            const Counts before = countsOf(stick);
            const fs::path destination =
                stick.root / "Contents" / "Hand Built" / "From Disk" / pathFromUtf8("04 Imported S\xc3\xb6ng.flac");
            auto moment = std::make_shared<StickSourceMoment>();
            moment->stick = {pathToQString(other), QStringLiteral("STICK-A")};
            StickTrackSource from;
            from.engineLibraryDir = pathToUtf8(otherEngine);
            from.engineTrackId = rowId;
            from.moment = moment;
            for (const bool swapped : {true, false}) {
                auto change = std::make_shared<ImportTrackChange>(pathToUtf8(otherEngine / "Contents" / "10d74b.mp3"),
                                                                  pathToQString(stick.root), stick.pioneerPath(),
                                                                  stick.enginePath(), description(stickPath), AllThree, 1);
                change->setStickSource(from);
                int asked = 0;
                SaveContext ctx(application::CancellationToken::none(), application::NullProgressReporter::instance(),
                                nullptr, stick.pioneerPath(), stick.enginePath());
                ctx.setStickIdentityLookup([&](const QString &) -> std::optional<QString> {
                    return ++asked > 1 && swapped ? QStringLiteral("STICK-C") : QStringLiteral("STICK-A");
                });
                const SaveLoopResult saved = runSaveLoop({change}, ctx);
                if (swapped) {
                    if (!saved.error.contains(QStringLiteral("another stick is in its place")) || countsOf(stick) != before) {
                        std::cerr << "another stick before the row was read; the save said: \"" << saved.error.toStdString()
                                  << "\", asked " << asked << " time(s)\n";
                    }
                    assert(saved.error.contains(QStringLiteral("another stick is in its place")));
                    assert(!fs::exists(destination) && countsOf(stick) == before && "the save goes back whole");
                } else {
                    assert(saved.error.isEmpty() && change->engineAnalysed() && asked == 2 && "the same stick goes on");
                }
            }
        }
#ifndef _WIN32
        // The same file by another spelling: a folder linked to the one the
        // row names (a symlink or a bind mount on one side) is still its own.
        const fs::path linked = other / "Linked";
        fs::remove_all(linked);
        fs::create_directory_symlink(otherEngine / "Contents", linked);
        const Imported throughALink = importFrom(linked / "10d74b.mp3", "import_track_linked_row", stickPath, {}, rowId);
        assert(throughALink.engineAnalysed && "the row's file reached through a link is its own");
#endif
        std::cout << "case 16 (an Engine row that is another file's now gives nothing of its own) OK\n";
    }

    // 17. A track of another stick copied ahead, then changed there
    //     before the save (a restore of that stick since, #342): the
    //     copy ahead is dropped and the file copied as it is now, so the
    //     file and what is read with it there are of one track.
    {
        using infrastructure::track_import::CopyAhead;
        using infrastructure::track_import::CopyAheadFile;
        const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "import_track_ahead_other");
        const RemovedAfterwards stickGoes{stick.root};
        testing::levelImportCounter(stick);
        const fs::path other = computer / "OTHERSTICK3";
        fs::remove_all(other);
        const fs::path onOther = makeSource(other / "Contents", "song from disk.flac");
        const fs::path destination = stick.root / "Contents" / "Hand Built" / "From Disk" / pathFromUtf8("04 Imported S\xc3\xb6ng.flac");
        auto copy = std::make_unique<CopyAhead>(stick.root, std::vector<CopyAheadFile>{{onOther, destination}}, CopyAhead::Options{});
        startCopying(*copy);
        copy->wait();
        assert(copy->copied(0) && copy->flush().empty());
        // Another file at that place now: other bytes, another size.
        const std::string nowBytes = sourceBytes + std::string(4096, 'x');
        std::ofstream(onOther, std::ios::binary | std::ios::trunc) << nowBytes;
        auto change = std::make_shared<ImportTrackChange>(pathToUtf8(onOther), pathToQString(stick.root), stick.pioneerPath(),
                                                          stick.enginePath(), description(stickPath), AllThree, 1);
        change->setStickSource(StickTrackSource{});
        change->setCopiedAhead(*copy->copied(0));
        const SaveLoopResult saved = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
        if (!saved.error.isEmpty()) {
            std::cerr << "save: " << saved.error.toStdString() << "\n";
        }
        assert(saved.error.isEmpty());
        const bool asNow = testing::fileBytes(destination) == nowBytes;
        if (!asNow) {
            std::cerr << "the stick got the file as it was copied ahead, not as it is on the other stick now\n";
        }
        assert(asNow && "the file is copied as it is now");
        copy->removeCopied();
        std::cout << "case 17 (a copy ahead of a track of another stick that changed there is not used) OK\n";
    }

#ifndef _WIN32
    // 18. The same copy ahead whose source's time is an hour off and its
    //     size the same: a Windows FAT volume across a summer-time switch,
    //     not another file. The copy ahead is taken, not made again.
    {
        using infrastructure::track_import::CopyAhead;
        using infrastructure::track_import::CopyAheadFile;
        const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "import_track_ahead_dst");
        const RemovedAfterwards stickGoes{stick.root};
        testing::levelImportCounter(stick);
        const fs::path other = computer / "OTHERSTICK4";
        fs::remove_all(other);
        const fs::path onOther = makeSource(other / "Contents", "song from disk.flac");
        const fs::path destination = stick.root / "Contents" / "Hand Built" / "From Disk" / pathFromUtf8("04 Imported S\xc3\xb6ng.flac");
        auto copy = std::make_unique<CopyAhead>(stick.root, std::vector<CopyAheadFile>{{onOther, destination}}, CopyAhead::Options{});
        startCopying(*copy);
        copy->wait();
        assert(copy->copied(0) && copy->flush().empty());
        // A second name for the copy, so that its inode stays taken: a
        // file copied again cannot get its number back.
        const fs::path keep = other / "kept copy";
        fs::create_hard_link(copy->copied(0)->waiting, keep);
        struct stat waitingInfo {
        };
        assert(::stat(copy->copied(0)->waiting.c_str(), &waitingInfo) == 0);
        fs::last_write_time(onOther, copy->copied(0)->sourceModified + std::chrono::hours(1));
        auto change = std::make_shared<ImportTrackChange>(pathToUtf8(onOther), pathToQString(stick.root), stick.pioneerPath(),
                                                          stick.enginePath(), description(stickPath), AllThree, 1);
        change->setStickSource(StickTrackSource{});
        change->setCopiedAhead(*copy->copied(0));
        const SaveLoopResult saved = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
        if (!saved.error.isEmpty()) {
            std::cerr << "save: " << saved.error.toStdString() << "\n";
        }
        assert(saved.error.isEmpty());
        struct stat placed {
        };
        assert(::stat(destination.c_str(), &placed) == 0);
        if (placed.st_ino != waitingInfo.st_ino) {
            std::cerr << "the copy ahead was made again for a source an hour off\n";
        }
        assert(placed.st_ino == waitingInfo.st_ino && "the copy ahead is taken");
        fs::remove(keep);
        copy->removeCopied();
        std::cout << "case 18 (a copy ahead whose source is an hour off on FAT is still taken) OK\n";
    }
#endif

    // 19. A track of another stick staged, and its file there another one
    //     at the save (a restore of that stick, another program, #342):
    //     the staged cues and details would go with a file they were not
    //     read for. The save fails saying why, and nothing is written. A
    //     file whose time is exactly an hour off, its size the same (a
    //     Windows FAT volume across a summer-time switch), is the same.
    {
        const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "import_track_restaged");
        const RemovedAfterwards stickGoes{stick.root};
        testing::levelImportCounter(stick);
        const fs::path other = computer / "OTHERSTICK5";
        fs::remove_all(other);
        const fs::path onOther = makeSource(other / "Contents", "song from disk.flac");
        const fs::path destination = stick.root / "Contents" / "Hand Built" / "From Disk" / pathFromUtf8("04 Imported S\xc3\xb6ng.flac");
        const Counts before = countsOf(stick);
        const auto staged = [&] {
            auto change = std::make_shared<ImportTrackChange>(pathToUtf8(onOther), pathToQString(stick.root),
                                                              stick.pioneerPath(), stick.enginePath(),
                                                              description(stickPath), AllThree, 1);
            change->setStickSource(StickTrackSource{});
            return change;
        };
        {
            auto change = staged();
            // Named by the other stick's folder, as it is mounted.
            StickTrackSource named;
            named.pioneerRoot = pathToUtf8(other / "PIONEER");
            change->setStickSource(named);
            std::ofstream(onOther, std::ios::binary | std::ios::trunc) << sourceBytes + std::string(4096, 'y');
            const SaveLoopResult refused = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
            const QString expected = QString::fromUtf8(
                "Imported S\xc3\xb6ng, Hand Built was not exported: its file on OTHERSTICK5 changed after the "
                "export was prepared (a restore or another program replaced it), so the cue points and details read "
                "for it may belong to the old file. Nothing was written. Discard these changes and export the "
                "playlist again.");
            if (!refused.error.contains(expected)) {
                std::cerr << "a save of a file replaced since it was staged said: " << refused.error.toStdString()
                          << "\n";
            }
            assert(refused.error.contains(expected));
            assert(!fs::exists(destination) && countsOf(stick) == before && "nothing is written");
        }
        {
            auto change = staged();
            fs::last_write_time(onOther, fs::last_write_time(onOther) + std::chrono::hours(1));
            const SaveLoopResult saved = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
            if (!saved.error.isEmpty()) {
                std::cerr << "a file an hour off said: " << saved.error.toStdString() << "\n";
            }
            assert(saved.error.isEmpty() && fs::exists(destination) && "an hour off on FAT is the same file");
        }
        std::cout << "case 19 (a track of another stick replaced since it was staged is not imported) OK\n";
    }

    // 20. A track of another stick whose cue points come from rekordbox,
    //     set on rekordbox's grid, and whose Engine row there (1332 of the
    //     fixture, with a grid and the mark of Engine's rekordbox import)
    //     has a grid of its own (#454):
    //     a. rekordbox's grid 30 ms later than Engine's: Engine's would put
    //        the three cue points off the beat, so rekordbox's analysis
    //        goes in, and the save says so with the number;
    //     b. the same with the cue points Engine's: Engine's grid;
    //     c. Engine's beat data that does not decode: rekordbox's grid,
    //        and the save says it could not be told;
    //     d. no rekordbox analysis file there, or one with no beat or one:
    //        no Engine analysis at all, and the save says the track plays
    //        without a grid;
    //     e. Engine's cues stayed behind (#433): rekordbox's grid, and only
    //        the one note of it;
    //     f. the two grids alike, with and without the mark: Engine's;
    //     g. an MP3 with a LAME lead-in, Engine's grid where the lead-in
    //        puts rekordbox's on Engine's timeline: alike, so Engine's,
    //        with and without the mark (no false alarm, #50).
    {
        int failed = 0;
        const auto expect = [&failed](bool ok, const std::string &what) {
            if (!ok) {
                std::cerr << "FAILED: 20" << what << "\n";
                ++failed;
            }
        };
        const std::int64_t rowId = 1332;
        const std::string place = "/Contents/Hand Built/From Disk/04 Imported.mp3";
        const std::string analysisFile = "/PIONEER/USBANLZ/P001/00000001/ANLZ0000.DAT";
        const std::vector<domain::Beat> engineBeats =
            infrastructure::engine::readBeatGrid(pathToUtf8(fixture / "engine"), std::to_string(rowId));
        assert(engineBeats.size() > 100 && "row 1332 of the fixture has a grid");
        const auto shifted = [](std::vector<domain::Beat> beats, double ms) {
            for (domain::Beat &beat : beats) {
                beat.timeMs += ms;
            }
            return beats;
        };
        const auto sqlExec = [](const fs::path &db, const std::string &sql) {
            sqlite3 *handle = nullptr;
            assert(sqlite3_open(pathToUtf8(db).c_str(), &handle) == SQLITE_OK);
            char *error = nullptr;
            const int done = sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, &error);
            if (done != SQLITE_OK) {
                std::cerr << sql << ": " << (error ? error : "?") << "\n";
            }
            sqlite3_free(error);
            sqlite3_close(handle);
            assert(done == SQLITE_OK);
        };
        // The other stick: the fixture's Engine library, `sql` run on it,
        // `audio` as row 1332's file, and an analysis file with `anlzBeats`
        // (only its DAT, with neither preview waveform, for `datOnly`).
        const auto otherStick = [&](const std::string &name, const std::string &sql,
                                    const std::optional<std::vector<domain::Beat>> &anlzBeats, const fs::path &audio,
                                    bool datOnly = false) {
            const fs::path other = computer / name;
            fs::remove_all(other);
            const fs::path otherEngine = other / "Engine Library";
            fs::create_directories(otherEngine / "Contents");
            fs::copy(fixture / "engine" / "Database2", otherEngine / "Database2", fs::copy_options::recursive);
            if (!sql.empty()) {
                sqlExec(otherEngine / "Database2" / "m.db", sql);
            }
            fs::copy_file(audio, otherEngine / "Contents" / "10d74b.mp3");
            if (anlzBeats) {
                infrastructure::rekordbox::NewAnlzInput input;
                input.trackPath = place;
                input.durationMs = 200500.0;
                input.sampleRateHz = 44100;
                input.beats = *anlzBeats;
                const auto files = infrastructure::rekordbox::buildAnlzFiles(input);
                const fs::path folder = other / "PIONEER" / "USBANLZ" / "P001" / "00000001";
                fs::create_directories(folder);
                std::ofstream(folder / "ANLZ0000.DAT", std::ios::binary) << files.dat;
                if (!datOnly) {
                    std::ofstream(folder / "ANLZ0000.EXT", std::ios::binary) << files.ext;
                    std::ofstream(folder / "ANLZ0000.2EX", std::ios::binary) << files.twoEx;
                }
            }
            return other;
        };
        const auto hotAt = [](const std::vector<domain::Beat> &beats) {
            std::vector<domain::CuePoint> cues;
            int number = 1;
            for (const std::size_t beat : {16, 48, 80}) {
                domain::CuePoint cue;
                cue.kind = domain::CuePoint::Kind::Hot;
                cue.hotCueNumber = number++;
                cue.positionMs = beats.at(beat).timeMs;
                cues.push_back(cue);
            }
            return cues;
        };
        struct Exported
        {
            bool analysed = false;
            // No overview and no beat data on the new row.
            bool noAnalysis = false;
            std::vector<domain::Beat> grid;
            QStringList said;
            std::string log;
        };
        const auto exportFrom = [&](const fs::path &other, const std::string &name, const std::string &cuesFrom,
                                    const std::vector<domain::CuePoint> &cues, bool stayBehind = false) {
            const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, name);
            const RemovedAfterwards stickGoes{stick.root};
            testing::levelImportCounter(stick);
            auto change = std::make_shared<ImportTrackChange>(pathToUtf8(other / "Engine Library" / "Contents" / "10d74b.mp3"),
                                                              pathToQString(stick.root), stick.pioneerPath(),
                                                              stick.enginePath(), description(place), AllThree, 1);
            StickTrackSource from;
            from.engineLibraryDir = pathToUtf8(other / "Engine Library");
            from.engineTrackId = rowId;
            from.pioneerRoot = pathToUtf8(other / "PIONEER");
            from.analysisFile = analysisFile;
            from.bpm = 120.0;
            from.cues = cues;
            from.cuesFrom = cuesFrom;
            from.engineCuesStayBehind = stayBehind;
            change->setStickSource(from);
            const SaveLoopResult saved = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
            if (!saved.error.isEmpty()) {
                std::cerr << name << ": the import said: " << saved.error.toStdString() << "\n";
            }
            assert(saved.error.isEmpty() && "the track is imported");
            Exported out;
            out.analysed = change->engineAnalysed();
            const auto columns = testing::sqlRows(stick.db, "SELECT overviewWaveFormData IS NULL AND beatData IS NULL "
                                                            "FROM PerformanceData WHERE trackId = "
                                                                + std::to_string(change->engineId()) + ";");
            out.noAnalysis = columns.empty() || columns[0][0] == "1";
            out.grid = infrastructure::engine::readBeatGrid(stick.engineUtf8(), std::to_string(change->engineId()));
            out.said = saved.notes + saved.info;
            out.log = testing::fileBytes(infrastructure::paths::stickOperationLog(stick.root));
            return out;
        };
        // Whether `grid` has a beat within a millisecond of each of `at`'s
        // beats 16, 48 and 80.
        const auto beatsAt = [](const std::vector<domain::Beat> &grid, const std::vector<domain::Beat> &at) {
            if (grid.empty()) {
                return false;
            }
            for (const std::size_t beat : {16, 48, 80}) {
                const double want = at.at(beat).timeMs;
                const bool closeBy = std::any_of(grid.begin(), grid.end(),
                                              [&](const domain::Beat &b) { return std::fabs(b.timeMs - want) < 1.0; });
                if (!closeBy) {
                    return false;
                }
            }
            return true;
        };
        const auto saidOf = [](const Exported &done, const QString &text) {
            return !done.said.filter(text).isEmpty();
        };
        const QString rekordboxGridNote = QStringLiteral("got the beat grid of its rekordbox analysis in Engine DJ");
        const QString noGridNote = QStringLiteral("went into Engine DJ without a beat grid");
        const auto anyNote = [&](const Exported &done) {
            return saidOf(done, rekordboxGridNote) || saidOf(done, noGridNote);
        };
        const auto said = [](const Exported &done) { return done.said.join(QStringLiteral(" | ")).toStdString(); };

        const std::vector<domain::Beat> rekordboxBeats = shifted(engineBeats, 30.0);
        const std::vector<domain::CuePoint> cues = hotAt(rekordboxBeats);
        const fs::path apart = otherStick("OTHERSTICK454", {}, rekordboxBeats, source);

        // a.
        const Exported a = exportFrom(apart, "import_track_454a", "rekordbox", cues);
        expect(a.analysed && beatsAt(a.grid, rekordboxBeats) && !beatsAt(a.grid, engineBeats),
               "a: Engine gets rekordbox's grid, not the other stick's Engine grid");
        expect(saidOf(a, QString::fromUtf8("\"Imported S\xc3\xb6ng, Hand Built\" ") + rekordboxGridNote)
                   && saidOf(a, QStringLiteral("would have put 3 of them off the beat")),
               "a: the save says so, with the number: " + said(a));
        expect(a.log.find("Engine's grid on the other stick would put 3 of them off the beat, rekordbox's analysis went in")
                   != std::string::npos,
               "a: the log has the answer");
        expect(a.log.find("and its Engine analysis, left out") != std::string::npos,
               "a: the log does not say Engine's analysis came along");
        std::cout << "case 20a (rekordbox's cue points, Engine's grid 30 ms apart: rekordbox's grid) done\n";

        // b.
        const Exported b = exportFrom(apart, "import_track_454b", "engine", cues);
        expect(b.analysed && beatsAt(b.grid, engineBeats) && !anyNote(b), "b: Engine's cue points keep Engine's grid");
        std::cout << "case 20b (Engine's cue points: Engine's grid) done\n";

        // c.
        const fs::path undecodable = otherStick(
            "OTHERSTICK454c", "UPDATE PerformanceData SET beatData = x'00112233445566778899' WHERE trackId = 1332;",
            rekordboxBeats, source);
        const Exported c = exportFrom(undecodable, "import_track_454c", "rekordbox", cues);
        expect(c.analysed && beatsAt(c.grid, rekordboxBeats), "c: beat data that does not decode: rekordbox's grid");
        expect(saidOf(c, rekordboxGridNote) && saidOf(c, QStringLiteral("could not be compared with them")),
               "c: the save says they could not be compared: " + said(c));
        std::cout << "case 20c (Engine's beat data does not decode: rekordbox's grid) done\n";

        // d. Cue points set against no grid of rekordbox's: Engine's
        //    analysis goes in, nothing said.
        const std::string noGridLog =
            "which has no beat grid of the track; Engine's analysis on the other stick goes in";
        const fs::path noAnlz = otherStick("OTHERSTICK454d", {}, std::nullopt, source);
        const Exported d = exportFrom(noAnlz, "import_track_454d", "rekordbox", cues);
        expect(d.analysed && beatsAt(d.grid, engineBeats) && !anyNote(d),
               "d: no rekordbox analysis there: Engine's analysis, nothing said: " + said(d));
        expect(d.log.find(noGridLog) != std::string::npos && d.log.find("left out") == std::string::npos,
               "d: the log says why Engine's goes in, and that it came along");
        const fs::path oneBeat =
            otherStick("OTHERSTICK454d1", {}, std::vector<domain::Beat>{rekordboxBeats.front()}, source);
        const Exported d1 = exportFrom(oneBeat, "import_track_454d1", "rekordbox", cues);
        expect(d1.analysed && beatsAt(d1.grid, engineBeats) && !anyNote(d1) && d1.log.find(noGridLog) != std::string::npos,
               "d: an analysis file of one beat is no grid: Engine's analysis: " + said(d1));
        const fs::path noBeats = otherStick("OTHERSTICK454d0", {}, std::vector<domain::Beat>{}, source);
        const Exported d0 = exportFrom(noBeats, "import_track_454d0", "rekordbox", cues);
        expect(d0.analysed && beatsAt(d0.grid, engineBeats) && !anyNote(d0) && d0.log.find(noGridLog) != std::string::npos,
               "d: an analysis file without a grid: Engine's analysis: " + said(d0));
        std::cout << "case 20d (no rekordbox grid there: Engine's analysis) done\n";

        // h. rekordbox's grid, Engine's 30 ms apart, and neither preview
        //    waveform: rekordbox's analysis cannot go in, and nothing says
        //    it did.
        const fs::path noPreview = otherStick("OTHERSTICK454h", {}, rekordboxBeats, source, true);
        const Exported h = exportFrom(noPreview, "import_track_454h", "rekordbox", cues);
        expect(!h.analysed && h.noAnalysis && h.grid.empty(), "h: no preview waveform: no Engine analysis");
        expect(!saidOf(h, rekordboxGridNote) && saidOf(h, noGridNote)
                   && saidOf(h, QStringLiteral("would have put 3 of them off the beat"))
                   && saidOf(h, QStringLiteral("could not go in instead: it has no overview waveform")),
               "h: the save says it has no grid, and why: " + said(h));
        expect(h.log.find("rekordbox's analysis went in") == std::string::npos
                   && h.log.find("and rekordbox's analysis did not go in either (it has no overview waveform)")
                          != std::string::npos,
               "h: the log says what was written");
        std::cout << "case 20h (no preview waveform: no Engine analysis, said as it is) done\n";

        // e.
        const Exported e = exportFrom(apart, "import_track_454e", "rekordbox", cues, true);
        expect(e.analysed && beatsAt(e.grid, rekordboxBeats), "e: Engine's cues stayed behind: rekordbox's grid");
        expect(e.said.filter(rekordboxGridNote).size() == 1 && e.said.filter(QStringLiteral("only Engine DJ has")).isEmpty(),
               "e: one note, the #433 one not said again: " + said(e));
        std::cout << "case 20e (Engine's cues stayed behind: rekordbox's grid, one note) done\n";

        // f.
        for (const bool marked : {true, false}) {
            const std::string mark = marked ? "with" : "without";
            const fs::path alike = otherStick(
                "OTHERSTICK454f", marked ? "" : "UPDATE PerformanceData SET thirdPartySourceId = NULL WHERE trackId = 1332;",
                engineBeats, source);
            const Exported f = exportFrom(alike, "import_track_454f", "rekordbox", hotAt(engineBeats));
            expect(f.analysed && beatsAt(f.grid, engineBeats) && !anyNote(f),
                   "f: grids alike, " + mark + " the mark: Engine's grid, nothing said: " + said(f));
        }
        std::cout << "case 20f (grids alike: Engine's) done\n";

        // g.
        const fs::path lame = fixture.parent_path() / "beat-click" / "beats-D-lame-44100.mp3";
        assert(fs::is_regular_file(lame));
        const double leadInMs = infrastructure::engine::engineCueShiftMs(infrastructure::audio::readMp3LeadIn(pathToUtf8(lame)));
        assert(leadInMs > 40.0 && "a LAME lead-in, rekordbox's timeline ahead of Engine's");
        const std::vector<domain::Beat> onRekordbox = shifted(engineBeats, leadInMs);
        for (const bool marked : {true, false}) {
            const std::string mark = marked ? "with" : "without";
            const fs::path mp3 = otherStick(
                "OTHERSTICK454g", marked ? "" : "UPDATE PerformanceData SET thirdPartySourceId = NULL WHERE trackId = 1332;",
                onRekordbox, lame);
            const Exported g = exportFrom(mp3, "import_track_454g", "rekordbox", hotAt(onRekordbox));
            expect(g.analysed && beatsAt(g.grid, engineBeats) && !anyNote(g),
                   "g: an MP3 whose grids agree once the lead-in is taken into account, " + mark
                       + " the mark: Engine's grid, nothing said: " + said(g));
        }
        std::cout << "case 20g (an MP3 with a lead-in, grids alike: Engine's) done\n";

        if (failed > 0) {
            std::cerr << failed << " check(s) of case 20 failed\n";
            return 1;
        }
    }

    // 21. Taken in place.
    {
        const auto inPlace = [&](const testing::EngineChangeStick &stick, const std::string &place) {
            auto change = std::make_shared<ImportTrackChange>(pathToUtf8(stick.root / pathFromUtf8(place.substr(1))),
                                                              pathToQString(stick.root), stick.pioneerPath(), stick.enginePath(),
                                                              description(place), AllThree, 1);
            change->takeInPlace();
            return change;
        };
        const std::string place = "/My Music/loose s\xc3\xb6ng.flac";
        const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "import_track_in_place");
        const RemovedAfterwards stickGoes{stick.root};
        testing::levelImportCounter(stick);
        const fs::path file = makeSource(stick.root / "My Music", pathToUtf8(pathFromUtf8("loose s\xc3\xb6ng.flac")));
        const auto untouched = [&, time = fs::last_write_time(file)] {
            return testing::fileBytes(file) == sourceBytes && fs::last_write_time(file) == time;
        };
        const auto audioOnStick = [&] {
            size_t count = 0;
            for (const auto &entry : fs::recursive_directory_iterator(stick.root)) {
                count += entry.path().extension() == ".flac" ? 1 : 0;
            }
            return count;
        };
        makeSource(stick.root / "Contents", "other.flac");
        const size_t audioBefore = audioOnStick();
        const Counts before = countsOf(stick);
        // Removed from the libraries once and waiting for Free Up Space,
        // beside another file that is.
        const fs::path listFile = infrastructure::paths::stickPendingDeletions(stick.root);
        infrastructure::cleanup::PendingDeletionManifest waiting(pathToUtf8(listFile), pathToUtf8(stick.root));
        for (const fs::path &each : {file, stick.root / "Contents" / "other.flac"}) {
            infrastructure::cleanup::PendingDeletion entry;
            entry.format = "rekordbox";
            entry.filePath = pathToUtf8(each);
            entry.backupId = "an earlier save";
            waiting.append(entry);
        }
        const std::string listBefore = testing::fileBytes(listFile);
        // And noted as deleted, which its file stayed for.
        const fs::path companion = infrastructure::paths::stickRekordboxBaselineMore(stick.root);
        fs::create_directories(companion.parent_path());
        std::string noteError;
        assert(infrastructure::local::noteTracksDeleted(stick.root,
                                                        {{"2026-12-25", "Hand Built", "Imported", 200, place.substr(1)},
                                                         {"2026-12-25", "A", "Other", 4, "Contents/other.flac"}},
                                                        [](const std::string &) {}, &noteError));
        const std::string notesBefore = testing::fileBytes(companion);
        const auto unusedFiles = [&] {
            application::CatalogTracks catalogs;
            catalogs.rekordbox = infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll();
            catalogs.oneLibrary = infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)).readAll();
            catalogs.engine = infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()).readAll();
            std::set<std::string> unused;
            for (const auto &each : application::findUnreferencedFiles(
                     infrastructure::cleanup::walkAudioFiles(pathToUtf8(stick.root), {}, infrastructure::cleanup::LinkedRoot::Refuse).files, catalogs).unreferenced) {
                unused.insert(each.filePath);
            }
            return unused;
        };
        assert(unusedFiles().count(pathToGenericUtf8(file)) == 1);
        auto change = inPlace(stick, place);
        assert(change->sourcePaths().isEmpty() && "the stick saved is no source to wait for");
        const SaveLoopResult saved = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
        if (!saved.error.isEmpty()) {
            std::cerr << "save: " << saved.error.toStdString() << "\n";
        }
        assert(saved.error.isEmpty() && saved.appliedIds.size() == 1 && untouched() && audioOnStick() == audioBefore);
        const Counts after = countsOf(stick);
        assert(after.deviceLibrary == before.deviceLibrary + 1 && after.oneLibrary == before.oneLibrary + 1
               && after.engine == before.engine + 1);
        for (const auto &tracks : {infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll(),
                                   infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)).readAll(),
                                   infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()).readAll()}) {
            assert(findByPath<void>(tracks, pathToUtf8(file)) && "every library names it where it is");
        }
        assert(pdbFileSizeOf(testing::fileBytes(stick.pioneer / "rekordbox" / "export.pdb"), change->deviceLibraryId())
               == sourceBytes.size());
        assert(unusedFiles().count(pathToGenericUtf8(file)) == 0 && "Library Health and Free Up Space see it in use");
        assert(waiting.list().size() == 1 && waiting.list()[0].filePath == pathToUtf8(stick.root / "Contents" / "other.flac")
               && "in use again: no longer waiting to be deleted");
        const auto notes = infrastructure::local::deletedTracks(stick.root);
        assert(notes.size() == 1 && notes[0].title == "Other" && "nor noted as deleted; another's note stays");
        const SaveLoopResult undone = testing::undoSave(saved, stick.pioneerPath(), stick.enginePath());
        assert(undone.error.isEmpty() && countsOf(stick) == before);
        assert(untouched() && "Undo leaves the person's file");
        assert(testing::fileBytes(listFile) == listBefore && "and it waits again as before");
        assert(testing::fileBytes(companion) == notesBefore && "and is noted as deleted again");

        // Gone by the save: no rows. Back by an Undo or not, it is never
        // listed as a file of the save.
        const fs::path aside = computer / "aside.flac";
        fs::rename(file, aside);
        auto gone = inPlace(stick, place);
        const SaveLoopResult without = testing::saveChanges({gone}, stick.pioneerPath(), stick.enginePath());
        assert(!without.error.isEmpty() && without.appliedIds.isEmpty() && countsOf(stick) == before && !fs::exists(file));
        fs::rename(aside, file);

        // Changed since it was staged: other tags of the same length, or
        // another file. The details staged are not written for it.
        for (const bool otherSize : {false, true}) {
            auto staged = inPlace(stick, place);
            const auto time = fs::last_write_time(file);
            std::string other = sourceBytes;
            otherSize ? other.append("more") : other.replace(other.size() - 4, 4, "more");
            std::ofstream(file, std::ios::binary) << other;
            fs::last_write_time(file, otherSize ? time : time + std::chrono::seconds(10));
            const SaveLoopResult changed = testing::saveChanges({staged}, stick.pioneerPath(), stick.enginePath());
            assert(changed.error.contains(QStringLiteral("changed after you added it")) && changed.appliedIds.isEmpty());
            assert(countsOf(stick) == before && testing::fileBytes(file) == other);
            std::ofstream(file, std::ios::binary) << sourceBytes;
            fs::last_write_time(file, time);
        }
        const std::string listNow = testing::fileBytes(listFile);

        // A library that refuses its row, after export.pdb was written.
        {
            infrastructure::onelibrary::SqlCipherLibrary lib;
            infrastructure::onelibrary::SqlCipherDb raw(
                lib, pathToUtf8(stick.pioneer / "rekordbox" / "exportLibrary.db"), false);
            raw.exec(infrastructure::onelibrary::oneLibraryKeyPragma(pathToUtf8(stick.pioneer / "rekordbox" / "exportLibrary.db")));
            raw.exec("ALTER TABLE content ADD COLUMN somethingNew integer;");
        }
        auto refused = inPlace(stick, place);
        const SaveLoopResult failed = testing::saveChanges({refused}, stick.pioneerPath(), stick.enginePath());
        assert(!failed.error.isEmpty() && failed.error.contains(QStringLiteral("content table")) && failed.appliedIds.isEmpty());
        assert(countsOf(stick) == before && untouched() && "a failed save leaves the person's file");
        assert(testing::fileBytes(listFile) == listNow && "and the list of files waiting to be deleted");

        // Engine, written last, refuses its row: the list was rewritten and
        // both rekordbox libraries were written by then. Alone, and as the
        // second of two tracks of one save, the first of which went in.
        for (const bool second : {false, true}) {
            const testing::EngineChangeStick last =
                testing::makeEngineChangeStick(fixture, second ? "import_track_second_refused" : "import_track_engine_refused");
            const RemovedAfterwards lastGoes{last.root};
            testing::levelImportCounter(last);
            const fs::path own = makeSource(last.root / "My Music", pathToUtf8(pathFromUtf8("loose s\xc3\xb6ng.flac")));
            const fs::path first = makeSource(last.root / "My Music", "first.flac");
            const auto times = std::pair(fs::last_write_time(own), fs::last_write_time(first));
            const fs::path list = infrastructure::paths::stickPendingDeletions(last.root);
            infrastructure::cleanup::PendingDeletionManifest manifest(pathToUtf8(list), pathToUtf8(last.root));
            for (const fs::path &each : {own, first}) {
                infrastructure::cleanup::PendingDeletion entry;
                entry.format = "rekordbox";
                entry.filePath = pathToUtf8(each);
                entry.backupId = "an earlier save";
                manifest.append(entry);
            }
            const std::string asListed = testing::fileBytes(list);
            const Counts rows = countsOf(last);
            assert(testing::sqlExec(last.db, "CREATE TRIGGER seabass_test_refuse BEFORE INSERT ON Track WHEN NEW.path LIKE "
                                             "'%loose%' BEGIN SELECT RAISE(ABORT, 'refused by the test'); END;"));
            std::vector<std::shared_ptr<PendingChange>> changes;
            if (second) {
                changes.push_back(inPlace(last, "/My Music/first.flac"));
            }
            changes.push_back(inPlace(last, place));
            const SaveLoopResult stopped = testing::saveChanges(changes, last.pioneerPath(), last.enginePath());
            if (!stopped.error.contains(QStringLiteral("refused by the test"))) {
                std::cerr << "save: " << stopped.error.toStdString() << "\n";
            }
            assert(stopped.error.contains(QStringLiteral("refused by the test")) && stopped.appliedIds.isEmpty());
            assert(countsOf(last) == rows && "no library keeps a row of the save");
            assert(testing::fileBytes(own) == sourceBytes && testing::fileBytes(first) == sourceBytes
                   && times == std::pair(fs::last_write_time(own), fs::last_write_time(first)) && "both files as they were");
            assert(testing::fileBytes(list) == asListed && "both wait to be deleted as before");
        }
        std::cout << "case 21b (Engine refuses last, alone and for the second of two: files and list as before) OK\n";
        std::cout << "case 21 (on the stick already: in every library where it is; a save, a failed save and Undo leave the "
                     "file alone) OK\n";
    }

    // 22. (#509) A track of another stick whose analysis file names the
    //     place its file had before Library Health put the spelling of its
    //     name right, only the capital of an accented letter: "élan" for
    //     "Élan", both composed (as on Windows), and the accent stored
    //     apart as well (as a Mac stores it). Its rows name the place it
    //     has now. It goes in like any other: the copy's analysis files
    //     name that place, the other stick's stay as they were. Where the
    //     other stick holds both spellings as two files, the analysis may
    //     be the other one's, and the track is still refused.
    {
        const std::string folder = "/Contents/Hand Built/From Disk/";
        const std::string place = folder + "\xc3\x89lan.flac";        // "Élan"
        const std::string windows = folder + "\xc3\xa9lan.flac";      // "élan"
        const std::string mac = folder + "e\xcc\x81lan.flac";         // "e" and a combining acute
        const std::string analysisFile = "/PIONEER/USBANLZ/P001/00000001/ANLZ0000.DAT";
        const std::vector<std::string> extensions{"DAT", "EXT", "2EX"};
        // The other stick: the track's file at `place`, a file of another
        // track at `twin` where given, and analysis files naming `named`.
        const auto otherStick = [&](const std::string &name, const std::string &named, const std::string &twin) {
            const fs::path other = computer / name;
            fs::remove_all(other);
            const fs::path file = other / pathFromUtf8(place.substr(1));
            fs::create_directories(file.parent_path());
            fs::copy_file(source, file);
            if (!twin.empty()) {
                std::ofstream(other / pathFromUtf8(twin.substr(1)), std::ios::binary) << sourceBytes << "another track";
            }
            infrastructure::rekordbox::NewAnlzInput input;
            input.trackPath = named;
            input.durationMs = 200500.0;
            input.sampleRateHz = 44100;
            for (int beat = 0; beat < 400; ++beat) {
                input.beats.push_back(domain::Beat{beat * 500.0, beat % 4 + 1});
            }
            const auto files = infrastructure::rekordbox::buildAnlzFiles(input);
            const fs::path anlz = other / "PIONEER" / "USBANLZ" / "P001" / "00000001";
            fs::create_directories(anlz);
            std::ofstream(anlz / "ANLZ0000.DAT", std::ios::binary) << files.dat;
            std::ofstream(anlz / "ANLZ0000.EXT", std::ios::binary) << files.ext;
            std::ofstream(anlz / "ANLZ0000.2EX", std::ios::binary) << files.twoEx;
            return other;
        };
        const auto filesOf = [&](const fs::path &root, const std::string &dat) {
            std::map<std::string, std::string> files;
            const std::string stem = dat.substr(0, dat.size() - 3);
            for (const std::string &extension : extensions) {
                files[extension] = testing::fileBytes(root / pathFromUtf8((stem + extension).substr(1)));
            }
            return files;
        };
        struct Exported
        {
            SaveLoopResult saved;
            // The copy's analysis files, by extension; none where it has no row.
            std::map<std::string, std::string> copied;
        };
        const auto exportFrom = [&](const fs::path &other, const std::string &name) {
            const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, name);
            const RemovedAfterwards stickGoes{stick.root};
            testing::levelImportCounter(stick);
            auto change = std::make_shared<ImportTrackChange>(pathToUtf8(other / pathFromUtf8(place.substr(1))),
                                                              pathToQString(stick.root), stick.pioneerPath(),
                                                              stick.enginePath(), description(place), AllThree, 1);
            StickTrackSource from;
            from.pioneerRoot = pathToUtf8(other / "PIONEER");
            from.analysisFile = analysisFile;
            from.bpm = 120.0;
            change->setStickSource(from);
            Exported out;
            out.saved = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
            const auto tracks = infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll();
            const domain::Track *row = findByPath<void>(tracks, pathToUtf8((stick.root / pathFromUtf8(place.substr(1))).make_preferred()));
            if (row != nullptr && !row->analysisFile.empty()) {
                out.copied = filesOf(stick.root, row->analysisFile);
            }
            return out;
        };
        for (const auto &[how, named] : {std::pair<std::string, std::string>{"windows", windows}, {"mac", mac}}) {
            const fs::path other = otherStick("OTHERSTICK509" + how, named, {});
            const auto before = filesOf(other, analysisFile);
            const Exported done = exportFrom(other, "import_track_509" + how);
            if (!done.saved.error.isEmpty()) {
                std::cerr << how << ": the import said: " << done.saved.error.toStdString() << "\n";
            }
            assert(done.saved.error.isEmpty() && "the track whose name was put right is imported");
            assert(done.copied.size() == 3 && "its copy has its three analysis files");
            for (const auto &[extension, bytes] : done.copied) {
                if (!anlzNamesPlace(bytes, place)) {
                    std::cerr << how << ": the copy's ." << extension << " does not name " << place << "\n";
                }
                assert(anlzNamesPlace(bytes, place) && "the copy's analysis files name the place it has now");
                assert(!anlzNamesPlace(bytes, named) && "and not the old spelling");
                // Only the path differs: the grid and waveforms are the
                // other stick's, as they were.
                const auto copy = infrastructure::rekordbox::AnlzFile::fromBytes(bytes, "the copy");
                const auto kept = infrastructure::rekordbox::AnlzFile::fromBytes(before.at(extension), "the other stick's");
                assert(copy.sections.size() == kept.sections.size());
                for (size_t i = 0; i < copy.sections.size(); ++i) {
                    assert(copy.sections[i].fourcc == kept.sections[i].fourcc
                           && (copy.sections[i].fourcc == 0x50505448 || copy.sections[i].rawBytes == kept.sections[i].rawBytes)
                           && "every section but the path as it was");
                }
            }
            assert(filesOf(other, analysisFile) == before && "the other stick's analysis files are not written");
            std::cout << "case 22 " << how << " (an accented capital put right: imported, its copy naming the place) OK\n";
        }
        {
            const fs::path other = otherStick("OTHERSTICK509twin", windows, windows);
            // APFS, NTFS and FAT take both spellings for one file, so no other
            // track can be there.
            if (fs::equivalent(other / pathFromUtf8(place.substr(1)), other / pathFromUtf8(windows.substr(1)))) {
                std::cout << "case 22 twin NOT CHECKED here: this disk takes both spellings for one file\n";
            } else {
                const Exported done = exportFrom(other, "import_track_509twin");
                if (!done.saved.error.contains(QStringLiteral("is not the one of"))) {
                    std::cerr << "twin: the import said: " << done.saved.error.toStdString() << "\n";
                }
                assert(done.saved.error.contains(QStringLiteral("is not the one of")) && done.copied.empty()
                       && "both spellings two files there: the analysis may be the other's, refused");
                std::cout << "case 22 twin (both spellings two files on the other stick: refused) OK\n";
            }
        }
    }

    // 23. (#550) A track of another stick copied onto a stick where a
    //     player saved a file of its own, with cues, in the place the
    //     copy's analysis files go: the copy's cues on pads B and E (the
    //     second only in its .EXT), named, and the player's on pad C. All
    //     three go into the copy's files, both rekordbox libraries and
    //     Engine, the names kept. With the player's cue near pad E, or a
    //     copy without an .EXT, the player's file stays and the track goes
    //     in without analysis files, said.
    {
        const std::string place = "/Contents/Hand Built/From Disk/05 Carried.flac";
        const std::string analysisFile = "/PIONEER/USBANLZ/P001/00000001/ANLZ0000.DAT";
        const auto cueAt = [](int pad, double ms, const std::string &name) {
            domain::CuePoint cue;
            cue.kind = domain::CuePoint::Kind::Hot;
            cue.hotCueNumber = pad;
            cue.positionMs = ms;
            cue.comment = name;
            return cue;
        };
        const auto otherStick = [&](const std::string &name, bool withExt) {
            const fs::path other = computer / name;
            fs::remove_all(other);
            const fs::path file = other / pathFromUtf8(place.substr(1));
            fs::create_directories(file.parent_path());
            fs::copy_file(source, file);
            infrastructure::rekordbox::NewAnlzInput input;
            input.trackPath = place;
            input.durationMs = 200500.0;
            input.sampleRateHz = 44100;
            for (int beat = 0; beat < 400; ++beat) {
                input.beats.push_back(domain::Beat{beat * 500.0, beat % 4 + 1});
            }
            const auto files = infrastructure::rekordbox::buildAnlzFiles(input);
            const fs::path anlz = other / "PIONEER" / "USBANLZ" / "P001" / "00000001";
            fs::create_directories(anlz);
            std::ofstream(anlz / "ANLZ0000.DAT", std::ios::binary) << files.dat;
            std::ofstream(anlz / "ANLZ0000.EXT", std::ios::binary) << files.ext;
            std::ofstream(anlz / "ANLZ0000.2EX", std::ios::binary) << files.twoEx;
            infrastructure::rekordbox::RekordboxCueWriter writer(pathToUtf8(other / "PIONEER"));
            writer.setWritesCueNames(true);
            const bool written = writer.writeCuesToAnalysisFile(analysisFile, {cueAt(2, 10000.0, "Break"), cueAt(5, 60000.0, "Drop")});
            assert(written);
            if (!withExt) {
                fs::remove(anlz / "ANLZ0000.EXT");
            }
            return other;
        };
        // The player's file in the players' folder of `place` on the stick,
        // its hot cue list holding pad C at `ms`.
        const auto playerFile = [&](const testing::EngineChangeStick &stick, double ms, bool grid) {
            infrastructure::rekordbox::AnlzFile stub = infrastructure::rekordbox::AnlzFile::readRaw(
                pathToUtf8(fixture.parent_path() / "player_anlz_stubs" / "P076" / "0001FF6E" / "ANLZ0000.DAT"));
            for (auto &section : stub.sections) {
                if (section.fourcc == 0x50505448) {
                    section.rawBytes = infrastructure::rekordbox::anlzPathSection(place);
                } else if (section.fourcc == 0x5051545A && grid) {
                    // One beat, set on the player: 120 BPM at 100 ms.
                    std::string beat(16, '\0');
                    beat[1] = 1;
                    beat[2] = 0x2E;
                    beat[3] = static_cast<char>(0xE0);
                    beat[7] = 100;
                    section.rawBytes = section.rawBytes.substr(0, 20) + std::string("\0\0\0\1", 4) + beat;
                    section.rawBytes.replace(8, 4, std::string("\0\0\0\x28", 4));
                } else if (section.fourcc == 0x50434F42
                           && infrastructure::rekordbox::readU32BE(section.rawBytes, 12) == infrastructure::rekordbox::CueListTypeHot) {
                    infrastructure::rekordbox::LegacyCueEntry entry;
                    entry.hotCueNumber = 3;
                    entry.timeMs = static_cast<std::uint32_t>(ms);
                    section.rawBytes = infrastructure::rekordbox::AnlzLegacyCueCodec::encodeCues({entry}, infrastructure::rekordbox::CueListTypeHot);
                }
            }
            const fs::path at = stick.root / pathFromUtf8(infrastructure::rekordbox::anlzFolderFor(place).substr(1)) / "ANLZ0000.DAT";
            fs::create_directories(at.parent_path());
            const std::string bytes = stub.toBytes();
            std::ofstream(at, std::ios::binary) << bytes;
            return std::pair<fs::path, std::string>{at, bytes};
        };
        struct Carried
        {
            SaveLoopResult saved;
            std::vector<domain::CuePoint> rekordbox, oneLibrary, engine;
            std::string analysisFile;
        };
        const auto exportOnto = [&](const fs::path &other, const std::string &name, double playerMs, std::pair<fs::path, std::string> *planted,
                                    bool grid = false,
                                    const std::function<void(const testing::EngineChangeStick &)> &plant = {}) {
            const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, name);
            testing::levelImportCounter(stick);
            if (plant) {
                plant(stick);
            } else {
                *planted = playerFile(stick, playerMs, grid);
            }
            auto change = std::make_shared<ImportTrackChange>(pathToUtf8(other / pathFromUtf8(place.substr(1))),
                                                              pathToQString(stick.root), stick.pioneerPath(),
                                                              stick.enginePath(), description(place), AllThree, 1);
            StickTrackSource from;
            from.pioneerRoot = pathToUtf8(other / "PIONEER");
            from.analysisFile = analysisFile;
            from.bpm = 120.0;
            from.cues = {cueAt(2, 10000.0, "Break"), cueAt(5, 60000.0, "Drop")};
            from.cuesFrom = "rekordbox";
            change->setStickSource(from);
            Carried out;
            out.saved = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
            const std::string wanted = pathToUtf8((stick.root / pathFromUtf8(place.substr(1))).make_preferred());
            const auto rows = infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll();
            if (const domain::Track *row = findByPath<void>(rows, wanted)) {
                out.rekordbox = row->cues;
                out.analysisFile = row->analysisFile;
            }
            const auto oneRows = infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)).readAll();
            if (const domain::Track *row = findByPath<void>(oneRows, wanted)) {
                out.oneLibrary = row->cues;
            }
            for (const auto &row : infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()).readAll()) {
                if (row.filePath.ends_with("05 Carried.flac")) {
                    out.engine = row.cues;
                }
            }
            return out;
        };
        const auto padsOf = [](const std::vector<domain::CuePoint> &cues) {
            std::map<int, std::pair<double, std::string>> pads;
            for (const domain::CuePoint &cue : cues) {
                if (cue.kind == domain::CuePoint::Kind::Hot) {
                    pads[cue.hotCueNumber] = {cue.positionMs, cue.comment};
                }
            }
            return pads;
        };
        const auto show = [&](const std::string &what, const std::vector<domain::CuePoint> &cues) {
            std::cerr << "  " << what << ":";
            for (const auto &[pad, at] : padsOf(cues)) {
                std::cerr << " " << pad << "@" << at.first << "\"" << at.second << "\"";
            }
            std::cerr << "\n";
        };
        {
            std::pair<fs::path, std::string> planted;
            const Carried done = exportOnto(otherStick("OTHERSTICK550", true), "import_track_550", 30000.0, &planted);
            if (!done.saved.error.isEmpty()) {
                std::cerr << "the import said: " << done.saved.error.toStdString() << "\n";
            }
            assert(done.saved.error.isEmpty());
            show("rekordbox", done.rekordbox);
            show("OneLibrary", done.oneLibrary);
            show("Engine", done.engine);
            assert(done.analysisFile == infrastructure::rekordbox::anlzFolderFor(place) + "/ANLZ0000.DAT" && "the player's place");
            for (const auto *cues : {&done.rekordbox, &done.oneLibrary}) {
                const auto pads = padsOf(*cues);
                assert(pads.size() == 3 && pads.count(2) && pads.count(3) && pads.count(5) && "pads B, C and E");
                assert(pads.at(2).second == "Break" && pads.at(5).second == "Drop" && "the copy's names kept");
                assert(std::fabs(pads.at(3).first - 30000.0) < 1.0 && "the player's cue where it saved it");
            }
            const auto enginePads = padsOf(done.engine);
            assert(enginePads.size() == 3 && enginePads.count(2) && enginePads.count(3) && enginePads.count(5) && "Engine has the player's cue too");
            // Engine keeps cues in samples; this test's audio reads at
            // another rate, which moves every cue by the same factor.
            assert(std::fabs(enginePads.at(3).first / enginePads.at(2).first - 3.0) < 0.01 && "where the player saved it");
            assert(enginePads.at(2).second == "Break" && enginePads.at(5).second == "Drop");
            std::cout << "case 23a (a player's file with a cue: the copy's pads B and E, named, and the player's C, in all three libraries) OK\n";
        }
        {
            std::pair<fs::path, std::string> planted;
            const Carried done = exportOnto(otherStick("OTHERSTICK550b", true), "import_track_550b", 60020.0, &planted);
            assert(done.saved.error.isEmpty());
            assert(done.analysisFile.empty() && "no analysis files where the player's cue takes pad E's place");
            assert(testing::fileBytes(planted.first) == planted.second && "the player's file as it was");
            assert(!done.saved.notes.filter(QStringLiteral("a player saved cue points for it")).isEmpty() && "said");
            std::cout << "case 23b (the player's cue at the copy's pad E: the player's file kept, no analysis files, said) OK\n";
        }
        {
            std::pair<fs::path, std::string> planted;
            const Carried done = exportOnto(otherStick("OTHERSTICK550c", false), "import_track_550c", 30000.0, &planted);
            if (!done.saved.error.isEmpty()) {
                std::cerr << "no .EXT: the import said: " << done.saved.error.toStdString() << "\n";
            }
            assert(done.saved.error.isEmpty() && "a copy without an .EXT still goes in");
            assert(done.analysisFile.empty() && testing::fileBytes(planted.first) == planted.second
                   && "its cues cannot all be read: the player's file kept");
            std::cout << "case 23c (a copy without an .EXT onto a player's cues: kept, the track in without analysis files) OK\n";
        }
        {
            std::pair<fs::path, std::string> planted;
            const Carried done = exportOnto(otherStick("OTHERSTICK550d", true), "import_track_550d", 30000.0, &planted, true);
            if (!done.saved.error.isEmpty()) {
                std::cerr << "grid: the import said: " << done.saved.error.toStdString() << "\n";
            }
            assert(done.saved.error.isEmpty());
            if (!done.analysisFile.empty()) {
                std::cerr << "grid: the copy has " << done.analysisFile << "\n";
            }
            assert(done.analysisFile.empty() && testing::fileBytes(planted.first) == planted.second
                   && "a player's file with a grid and cues: kept as for a clash");
            assert(!done.saved.notes.filter(QStringLiteral("a player saved cue points for it")).isEmpty() && "said");
            std::cout << "case 23d (a player's file with a grid and a cue: kept, the track in without analysis files, said) OK\n";
        }
        {
            // A track deleted and imported again: its old set (a .DAT with a
            // grid and cues, and an .EXT) still in the folder, named by no
            // row. A whole set is no player's file: the copy takes ANLZ0001,
            // with its waveform, and the old set stays as it was.
            const fs::path other = otherStick("OTHERSTICK550e", true);
            const fs::path from = other / "PIONEER" / "USBANLZ" / "P001" / "00000001";
            std::map<std::string, std::string> old;
            fs::path stickRoot;
            std::pair<fs::path, std::string> unused;
            const Carried done = exportOnto(other, "import_track_550e", 0.0, &unused, false,
                                            [&](const testing::EngineChangeStick &stick) {
                                                stickRoot = stick.root;
                                                const fs::path folder =
                                                    stick.root / pathFromUtf8(infrastructure::rekordbox::anlzFolderFor(place).substr(1));
                                                fs::create_directories(folder);
                                                for (const std::string extension : {"DAT", "EXT"}) {
                                                    fs::copy_file(from / ("ANLZ0000." + extension), folder / ("ANLZ0000." + extension));
                                                    old[pathToUtf8(folder / ("ANLZ0000." + extension))] =
                                                        testing::fileBytes(folder / ("ANLZ0000." + extension));
                                                }
                                            });
            if (!done.saved.error.isEmpty()) {
                std::cerr << "old set: the import said: " << done.saved.error.toStdString() << "\n";
            }
            assert(done.saved.error.isEmpty());
            if (done.analysisFile != infrastructure::rekordbox::anlzFolderFor(place) + "/ANLZ0001.DAT") {
                std::cerr << "old set: the copy has '" << done.analysisFile << "'\n";
            }
            assert(done.analysisFile == infrastructure::rekordbox::anlzFolderFor(place) + "/ANLZ0001.DAT" && "the next number");
            const std::string stem = infrastructure::rekordbox::anlzFolderFor(place).substr(1) + "/ANLZ0001.";
            assert(fs::exists(stickRoot / pathFromUtf8(stem + "EXT")) && fs::exists(stickRoot / pathFromUtf8(stem + "2EX"))
                   && "with its waveform");
            for (const auto &[path, bytes] : old) {
                assert(testing::fileBytes(fs::path(path)) == bytes && "the old set as it was");
            }
            std::cout << "case 23e (an old set with a grid, cues and an .EXT, named by no row: the copy takes ANLZ0001, "
                         "with its waveform) OK\n";
        }
    }

    // 23f. A song of 9 MB: once all of it is written the line says that the
    //      copy is checked, and no longer how much is copied.
    {
        const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "import_track_status");
        const RemovedAfterwards stickGoes{stick.root};
        testing::levelImportCounter(stick);
        const fs::path big = stick.root.parent_path() / "import_track_status_big.flac";
        const RemovedAfterwards bigGoes{big};
        fs::copy_file(source, big, fs::copy_options::overwrite_existing);
        fs::resize_file(big, 9u << 20);
        QStringList said;
        const SaveLoopResult saved = [&] {
            application::CancellationToken token;
            SaveContext ctx(token, application::NullProgressReporter::instance(),
                            [&](const QString &text) {
                                if (text.startsWith(QStringLiteral("Copying"))) {
                                    said.append(text);
                                }
                            },
                            stick.pioneerPath(), stick.enginePath());
            return runSaveLoop({std::make_shared<ImportTrackChange>(
                                   pathToUtf8(big), pathToQString(stick.root), stick.pioneerPath(), stick.enginePath(),
                                   description("/Contents/Hand Built/Big/big.flac"), AllThree, 3)},
                               ctx);
        }();
        infrastructure::drainDeferredCloses();
        const bool right = saved.error.isEmpty() && said.size() == 3 && said[1] == said[0] + QStringLiteral(" (8 of 9 MB)")
            && said[2] == said[0] + QStringLiteral(": checking the copy");
        if (!right) {
            std::cerr << "23f: " << said.join(QStringLiteral(" | ")).toStdString() << "; " << saved.error.toStdString() << "\n";
        }
        assert(right);
        std::cout << "case 23f (a big song's copy is said to be checked) OK\n";
    }

    // 24. The second song's place is taken while it is copied, and the first
    //     song, in place already, is replaced by another file.
    {
        const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "import_track_raced");
        const RemovedAfterwards stickGoes{stick.root};
        testing::levelImportCounter(stick);
        const Counts before = countsOf(stick);
        const fs::path folder = stick.root / "Contents" / "Hand Built" / "Raced";
        std::vector<std::shared_ptr<PendingChange>> changes;
        for (const char *name : {"kept.flac", "one.flac", "two.flac"}) {
            changes.push_back(std::make_shared<ImportTrackChange>(
                pathToUtf8(source), pathToQString(stick.root), stick.pioneerPath(), stick.enginePath(),
                description(std::string("/Contents/Hand Built/Raced/") + name), AllThree, 3));
        }
        int copying = 0;
        const SaveLoopResult saved = [&] {
            application::CancellationToken token;
            SaveContext ctx(token, application::NullProgressReporter::instance(),
                            [&](const QString &text) {
                                if (text.startsWith(QStringLiteral("Copying")) && ++copying == 3) {
                                    std::ofstream(folder / "one.flac", std::ios::binary | std::ios::trunc) << "someone's one";
                                    std::ofstream(folder / "two.flac", std::ios::binary) << "someone's two";
                                }
                            },
                            stick.pioneerPath(), stick.enginePath());
            return runSaveLoop(changes, ctx);
        }();
        infrastructure::drainDeferredCloses();
        if (copying != 3 || !saved.error.contains(QStringLiteral("not replaced"))) {
            std::cerr << "24: " << copying << " copies, " << saved.error.toStdString() << "\n";
        }
        assert(copying == 3 && saved.error.contains(QStringLiteral("not replaced")) && saved.appliedIds.isEmpty());
        assert(!fs::exists(folder / "kept.flac") && "Seabass's own copy goes with the save");
        assert(fs::exists(folder / "two.flac") && testing::fileBytes(folder / "two.flac") == "someone's two"
               && "the file in the way of the copy is still there");
        assert(fs::exists(folder / "one.flac") && testing::fileBytes(folder / "one.flac") == "someone's one"
               && "and so is the one put over a song of this save");
        assert(countsOf(stick) == before && saved.rolledBack);
        std::cout << "case 24 (another program's files in the songs' places stay when the save goes back) OK\n";
    }

    // 25. The rename is done and answers with an error all the same, for a
    //     song copied by the save and one copied ahead: it is the save's own,
    //     goes with it, and is not called anyone else's (#583).
#ifdef _WIN32
    std::cout << "case 25 NOT RUN: Windows has no seam for the rename's answer\n";
#else
    {
        const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "import_track_told_wrong");
        const RemovedAfterwards stickGoes{stick.root};
        testing::levelImportCounter(stick);
        const Counts before = countsOf(stick);
        const fs::path destination = stick.root / "Contents" / "Hand Built" / "From Disk" / pathFromUtf8("04 Imported S\xc3\xb6ng.flac");
        for (const bool ahead : {false, true}) {
            infrastructure::track_import::CopyAhead copy(stick.root, {{source, destination}},
                                                         infrastructure::track_import::CopyAhead::Options{});
            auto change = std::make_shared<ImportTrackChange>(pathToUtf8(source), pathToQString(stick.root), stick.pioneerPath(),
                                                              stick.enginePath(), description(stickPath), AllThree, 1);
            if (ahead) {
                startCopying(copy);
                copy.wait();
                assert(copy.flush().empty() && copy.copied(0));
                change->setCopiedAhead(*copy.copied(0));
            }
            int renames = 0;
            infrastructure::NoReplaceRenameCalls calls;
            calls.atomicRename = [&](const char *from, const char *to) {
                if (fs::path(to) != destination || fs::exists(destination)) {
                    errno = EEXIST;
                    return -1;
                }
                ++renames;
                fs::rename(from, to);
                errno = EIO;
                return -1;
            };
            infrastructure::setNoReplaceRenameCallsForTests(calls);
            const SaveLoopResult saved = testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
            infrastructure::setNoReplaceRenameCallsForTests({});
            infrastructure::drainDeferredCloses();
            if (renames != 1 || !saved.rolledBack || fs::exists(destination)) {
                std::cerr << "25, " << (ahead ? "ahead: " : "copied: ") << renames << " renames, " << saved.error.toStdString() << "\n";
            }
            assert(renames == 1 && !saved.error.isEmpty() && saved.rolledBack);
            assert(!fs::exists(destination) && "the save's own song goes with it");
            assert(!saved.error.contains(QStringLiteral("not the copy Seabass made")));
            assert(countsOf(stick) == before);
        }
        std::cout << "case 25 (a rename done that answers with an error: the song goes with the save) OK\n";
    }
#endif

    // 26. (#640) A stick with rekordbox's library only: a song imported
    //     and saved, then an Engine library or a OneLibrary made that lists
    //     it too. Undo Last Save knows nothing of that library, so it does
    //     not take the song from it. Nor where it can't read that library;
    //     and one that does not list the song stops nothing.
    {
        const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "import_track_newer_library");
        const RemovedAfterwards stickGoes{stick.root};
        const fs::path destination = stick.root / "Contents" / "Hand Built" / "From Disk" / pathFromUtf8("04 Imported S\xc3\xb6ng.flac");
        const fs::path pdb = stick.pioneer / "rekordbox" / "export.pdb";
        const fs::path oneLibrary = stick.pioneer / "rekordbox" / "exportLibrary.db";
        const fs::path aside = stick.root.parent_path() / "import_track_newer_library_aside";
        const RemovedAfterwards asideGoes{aside};
        fs::remove_all(aside);
        fs::create_directories(aside);
        // What the two libraries look like without the song and with it.
        fs::copy(stick.engine, aside / "engine-without", fs::copy_options::recursive);
        fs::copy_file(oneLibrary, aside / "one-without.db");
        const auto import = [&](const QStringList &libraries, const QString &enginePath) {
            const SaveLoopResult saved = testing::saveChanges(
                {std::make_shared<ImportTrackChange>(pathToUtf8(source), pathToQString(stick.root), stick.pioneerPath(), enginePath,
                                                     description(stickPath), libraries, 1)},
                stick.pioneerPath(), enginePath);
            if (!saved.error.isEmpty()) {
                std::cerr << "save: " << saved.error.toStdString() << "\n";
            }
            assert(saved.error.isEmpty() && fs::exists(destination));
            return saved;
        };
        const SaveLoopResult all = import(AllThree, stick.enginePath());
        fs::copy(stick.engine, aside / "engine-with", fs::copy_options::recursive);
        fs::copy_file(oneLibrary, aside / "one-with.db");
        fs::copy_file(pdb, aside / "pdb-with.pdb");
        assert(testing::undoSave(all, stick.pioneerPath(), stick.enginePath()).error.isEmpty() && !fs::exists(destination));
        const auto onlyRekordbox = [&] {
            fs::remove_all(stick.engine);
            for (const char *of : {"", "-wal", "-shm", "-journal"}) {
                fs::remove(pathFromUtf8(pathToUtf8(oneLibrary) + of));
            }
        };
        onlyRekordbox();
        const std::string pdbBefore = testing::fileBytes(pdb);

        const SaveLoopResult saved = import({QStringLiteral("rekordbox")}, QString());
        const std::string pdbSaved = testing::fileBytes(pdb);
        assert(pdbSaved != pdbBefore);
        const auto refused = [&](const char *when, const QString &library, const QString &why) {
            const SaveLoopResult undone = testing::undoSave(saved, stick.pioneerPath(), QString());
            const bool asItWas = fs::exists(destination) && testing::fileBytes(destination) == sourceBytes
                && testing::fileBytes(pdb) == pdbSaved;
            if (undone.error.isEmpty() || !asItWas || !undone.error.contains(library) || !undone.error.contains(why)
                || undone.undoNewerWork || undone.undoRecordsGone) {
                std::cerr << "FAILED, 26, " << when << ": " << (asItWas ? "" : "the stick changed, ")
                          << "the undo said: " << undone.error.toStdString() << "\n";
                return false;
            }
            return true;
        };
        const QString engineIs = QStringLiteral("the Engine library");
        const QString oneIs = QStringLiteral("OneLibrary there uses it too");
        const QString song = QString::fromUtf8("04 Imported S\xc3\xb6ng.flac");
        // One that does not read: Undo asks, and the song stays with a yes.
        const auto asks = [&](const char *when) {
            const SaveLoopResult undone = testing::undoSave(saved, stick.pioneerPath(), QString());
            const bool asItWas = fs::exists(destination) && testing::fileBytes(destination) == sourceBytes
                && testing::fileBytes(pdb) == pdbSaved;
            if (asItWas && undone.undoAsk.size() == 1 && undone.error.contains(QStringLiteral("can't read the Engine library"))
                && undone.error.contains(QStringLiteral("the song stays on the stick"))) {
                return true;
            }
            std::cerr << "FAILED, 26, " << when << ": " << (asItWas ? "" : "the stick changed, ")
                      << "the undo said: " << undone.error.toStdString() << "\n";
            return false;
        };

        fs::copy(aside / "engine-with", stick.engine, fs::copy_options::recursive);
        const bool engineAsked = refused("an Engine library made since lists the song", engineIs, song);
        assert(engineAsked);
        // Something in the way of its database: nobody can tell.
        fs::remove(stick.engine / "Database2" / "m.db");
        fs::create_directories(stick.engine / "Database2" / "m.db");
        const bool folderAsked = asks("a folder where Engine's database belongs");
        assert(folderAsked);
        fs::remove(stick.engine / "Database2" / "m.db");
        std::ofstream(stick.engine / "Database2" / "m.db", std::ios::binary) << std::string(8192, 'x');
        const bool damagedAsked = asks("an Engine database that is none");
        assert(damagedAsked);
        onlyRekordbox();
        fs::copy_file(aside / "one-with.db", oneLibrary);
        const bool oneAsked = refused("a OneLibrary made since lists the song", oneIs, song);
        assert(oneAsked);

        // The place in another spelling: letter case, and the accent as a
        // letter and a mark, as a Mac writes it. It is the same file.
        onlyRekordbox();
        fs::copy(aside / "engine-with", stick.engine, fs::copy_options::recursive);
        const bool respelled = testing::sqlExec(
            stick.db, "UPDATE Track SET path = replace(replace(path, 'Hand Built', 'HAND built'), 'S\xc3\xb6ng', 'So\xcc\x88ng') "
                      "WHERE path LIKE '%Hand Built/From Disk/%';");
        assert(respelled && testing::sqlScalar(stick.db, "SELECT count(*) FROM Track WHERE path LIKE '%HAND built%So\xcc\x88ng.flac' "
                                                         "AND instr(path, 'HAND built') > 0;") == 1);
        const bool spellingAsked = refused("an Engine library with another spelling of its place", engineIs, song);
        assert(spellingAsked);

        // An undo with its own settings, `atStatus` told what it says it does.
        const auto undoAs = [&](const std::shared_ptr<RestoreBackupsChange> &undo, const std::function<void(const QString &)> &atStatus) {
            application::CancellationToken token;
            SaveContext ctx(token, application::NullProgressReporter::instance(), atStatus, stick.pioneerPath(), QString());
            return runSaveLoop({undo}, ctx);
        };
        const auto nothingWent = [&](const char *when, const SaveLoopResult &undone, const QString &says) {
            const bool asItWas = fs::exists(destination) && testing::fileBytes(destination) == sourceBytes
                && testing::fileBytes(pdb) == pdbSaved;
            if (asItWas && undone.undoOtherLibrary && undone.undoAsk.empty() && undone.error.contains(says)) {
                return true;
            }
            std::cerr << "FAILED, 26, " << when << ": " << (asItWas ? "" : "the stick changed, ")
                      << "the undo said: " << undone.error.toStdString() << "\n";
            return false;
        };

        // After a save that did not finish: refused too, with no question a
        // yes to would not help.
        onlyRekordbox();
        fs::copy(aside / "engine-with", stick.engine, fs::copy_options::recursive);
        {
            const auto undo = std::make_shared<RestoreBackupsChange>(saved.backups);
            undo->compareAfterCutOff({}, false);
            const bool kept = nothingWent("after a save that did not finish", undoAs(undo, {}), song);
            assert(kept);
        }
        // Carry On's put-back: its save can stop before it has copied the
        // song again. In its own words: the session says who speaks.
        {
            const auto undo = std::make_shared<RestoreBackupsChange>(saved.backups);
            undo->keepWrittenTimes();
            const SaveLoopResult putBack = undoAs(undo, {});
            const bool kept = nothingWent("before Carry On's put-back", putBack, song);
            assert(kept && !putBack.error.contains(QStringLiteral("Undo Last Save"))
                   && putBack.error.contains(QStringLiteral("discard your changes")));
        }

        // Made while the undo copies what it is about to replace: after its
        // first look, which a OneLibrary without the song shows is over.
        {
            onlyRekordbox();
            fs::copy_file(aside / "one-without.db", oneLibrary);
            bool looking = false;
            bool made = false;
            const testing::ReadStops atCopies([&](const fs::path &read) -> std::optional<std::size_t> {
                if (looking && !made && read == destination) {
                    made = true;
                    fs::copy(aside / "engine-with", stick.engine, fs::copy_options::recursive);
                }
                return std::nullopt;
            });
            const SaveLoopResult undone = undoAs(std::make_shared<RestoreBackupsChange>(saved.backups), [&](const QString &text) {
                looking = looking || text == QStringLiteral("Checking which songs OneLibrary uses");
            });
            const bool kept = nothingWent("a library made as the undo copies", undone, engineIs);
            assert(looking && made && kept);
        }
        // And made while it checks the backups, which it does when a file is
        // damaged, here the song itself: the last look before it writes.
        {
            onlyRekordbox();
            bool made = false;
            SaveLoopResult undone;
            {
                const testing::ReadStops damaged(destination, 3);
                undone = undoAs(std::make_shared<RestoreBackupsChange>(saved.backups), [&](const QString &text) {
                    if (!made && text.startsWith(QStringLiteral("Checking the backups of that save"))) {
                        made = true;
                        fs::copy(aside / "engine-with", stick.engine, fs::copy_options::recursive);
                    }
                });
            }
            const bool kept = nothingWent("a library made as the undo checks the backups", undone, engineIs);
            assert(made && kept);
        }

        // Engine 1.x: Seabass does not read it, so it stops nothing. The log
        // says so, once.
        const fs::path log = pathFromUtf8(infrastructure::backup::operationLogForStickRoot(pathToUtf8(stick.root)));
        const auto saidOfEngine1x = [&] {
            const std::string text = fs::exists(log) ? testing::fileBytes(log) : std::string();
            int times = 0;
            for (std::size_t at = text.find("Engine 1.x library"); at != std::string::npos; at = text.find("Engine 1.x library", at + 1)) {
                ++times;
            }
            return times;
        };
        assert(saidOfEngine1x() == 0);

        // Both there and without the song: neither is in the way.
        onlyRekordbox();
        fs::copy(aside / "engine-without", stick.engine, fs::copy_options::recursive);
        fs::copy_file(aside / "one-without.db", oneLibrary);
        const std::string engineBefore = testing::fileBytes(stick.engine / "Database2" / "m.db");
        const SaveLoopResult undone = testing::undoSave(saved, stick.pioneerPath(), QString());
        if (!undone.error.isEmpty()) {
            std::cerr << "undo: " << undone.error.toStdString() << "\n";
        }
        assert(undone.error.isEmpty() && !fs::exists(destination) && testing::fileBytes(pdb) == pdbBefore);
        assert(testing::fileBytes(stick.engine / "Database2" / "m.db") == engineBefore);

        // The other way round: imported into Engine alone, and an export.pdb
        // since that lists it; then an Engine 1.x library beside one that
        // does not.
        onlyRekordbox();
        fs::remove(pdb);
        fs::copy(aside / "engine-without", stick.engine, fs::copy_options::recursive);
        const auto importIntoEngine = [&] {
            const SaveLoopResult done = testing::saveChanges(
                {std::make_shared<ImportTrackChange>(pathToUtf8(source), pathToQString(stick.root), QString(), stick.enginePath(),
                                                     description(stickPath), QStringList{QStringLiteral("engine")}, 1)},
                QString(), stick.enginePath());
            if (!done.error.isEmpty()) {
                std::cerr << "save: " << done.error.toStdString() << "\n";
            }
            assert(done.error.isEmpty() && fs::exists(destination));
            return done;
        };
        const SaveLoopResult intoEngine = importIntoEngine();
        fs::copy_file(aside / "pdb-with.pdb", pdb);
        const std::string engineSaved = testing::fileBytes(stick.engine / "Database2" / "m.db");
        const SaveLoopResult pdbListsIt = testing::undoSave(intoEngine, QString(), stick.enginePath());
        if (!pdbListsIt.undoOtherLibrary) {
            std::cerr << "undo: " << pdbListsIt.error.toStdString() << "\n";
        }
        assert(pdbListsIt.undoOtherLibrary && pdbListsIt.error.contains(QStringLiteral("the rekordbox library")));
        assert(fs::exists(destination) && testing::fileBytes(stick.engine / "Database2" / "m.db") == engineSaved);
        fs::remove(pdb);
        assert(testing::undoSave(intoEngine, QString(), stick.enginePath()).error.isEmpty() && !fs::exists(destination));

        std::ofstream(pdb, std::ios::binary) << pdbBefore;
        onlyRekordbox();
        const SaveLoopResult again = import({QStringLiteral("rekordbox")}, QString());
        fs::create_directories(stick.engine);
        std::ofstream(stick.engine / "m.db", std::ios::binary) << "an Engine 1.x library";
        assert(testing::undoSave(again, stick.pioneerPath(), QString()).error.isEmpty() && !fs::exists(destination));
        if (saidOfEngine1x() != 1) {
            std::cerr << "the log speaks of Engine 1.x " << saidOfEngine1x() << " times\n";
        }
        assert(saidOfEngine1x() == 1);

        // A library that does not read, and the yes: the song stays, all
        // else goes back. Beside the song an analysis file and a cover, as
        // an import of a prepared track makes them.
        const fs::path analysis = stick.pioneer / "USBANLZ" / "P7AA" / "0000AAAA" / "ANLZ0000.DAT";
        const fs::path cover = stick.pioneer / "Artwork" / "00099" / "a990.jpg";
        const std::string junk(8192, 'x');
        // And one the save made anew, with the file it could not read set
        // aside beside it (Analyse Again): that one goes back to its place.
        const fs::path anew = stick.pioneer / "USBANLZ" / "P7AA" / "0000BBBB" / "ANLZ0000.DAT";
        const fs::path setAside = fs::path(anew) += ".unreadable";
        const std::string asBefore = "as it was before that save";
        for (const auto &round : {std::pair{true, false}, std::pair{false, false}, std::pair{true, true}, std::pair{false, true}}) {
            const bool engineIsDamaged = round.first;
            const bool readsAfterAll = round.second;
            const std::string which = std::string(engineIsDamaged ? "Engine" : "OneLibrary") + (readsAfterAll ? ", reads after all" : "");
            fs::remove(destination);
            onlyRekordbox();
            fs::remove(analysis);
            fs::remove(cover);
            fs::remove(anew);
            fs::remove(setAside);
            SaveLoopResult prepared = import({QStringLiteral("rekordbox")}, QString());
            const std::string pdbPrepared = testing::fileBytes(pdb);
            {
                infrastructure::backup::FilesystemBackupStore store(prepared.backups.front().backupDir.toStdString(),
                                                                    pathToUtf8(stick.root));
                UndoableBackup more = prepared.backups.front();
                more.id = QString::fromStdString(
                    store.backup({}, "created", {pathToUtf8(analysis), pathToUtf8(cover), pathToUtf8(anew)}).id);
                store.recordMoved(more.id.toStdString(), pathToUtf8(anew), pathToUtf8(setAside), asBefore.size());
                more.identity.clear();
                prepared.backups.push_back(more);
                for (const fs::path &file : {analysis, cover, anew}) {
                    fs::create_directories(file.parent_path());
                    std::ofstream(file, std::ios::binary) << "made by that save";
                }
                std::ofstream(setAside, std::ios::binary) << asBefore;
            }
            const auto damage = [&](const fs::path &database) {
                fs::remove_all(database);
                fs::create_directories(database.parent_path());
                std::ofstream(database, std::ios::binary) << junk;
            };
            const fs::path engineDb = stick.engine / "Database2" / "m.db";
            const fs::path damaged = engineIsDamaged ? engineDb : oneLibrary;
            damage(damaged);
            const auto press = [&](const UndoAsked &yes, const std::function<void(const QString &)> &atStatus = {}) {
                const auto undo = std::make_shared<RestoreBackupsChange>(prepared.backups);
                undo->allowOver(yes);
                return undoAs(undo, atStatus);
            };
            const auto nothingChanged = [&] {
                return fs::exists(destination) && fs::exists(analysis) && fs::exists(cover) && fs::exists(setAside)
                    && testing::fileBytes(pdb) == pdbPrepared;
            };
            const auto told = [&](const char *when, const SaveLoopResult &undone, bool ok) {
                if (!ok) {
                    std::cerr << "FAILED, 26, " << which << ", " << when << ": " << undone.error.toStdString() << " / "
                              << undone.notes.join(QStringLiteral(" / ")).toStdString() << "\n";
                }
                return ok;
            };
            const SaveLoopResult first = press({});
            const bool asked = told("asked", first, first.undoAsk.size() == 1 && nothingChanged());
            assert(asked);
            if (readsAfterAll) {
                // It reads by the time of the yes, and does not list the
                // song: that was for a library Seabass can't look into, so
                // the song goes as in any undo, and nothing is said of it.
                const auto readable = [&] {
                    fs::remove_all(engineIsDamaged ? stick.engine : oneLibrary);
                    if (engineIsDamaged) {
                        fs::copy(aside / "engine-without", stick.engine, fs::copy_options::recursive);
                    } else {
                        fs::copy_file(aside / "one-without.db", oneLibrary);
                    }
                };
                // Until a later look, when it can't be read again: it may list
                // the song by then, and the yes was not for that. While the
                // undo copies what it replaces, then while it checks the
                // backups, which it does when the song itself is damaged.
                for (const bool whileCopying : {true, false}) {
                    readable();
                    bool looked = false;
                    bool damagedAgain = false;
                    SaveLoopResult anewAsked;
                    {
                        const testing::ReadStops reads([&](const fs::path &read) -> std::optional<std::size_t> {
                            if (read != destination) {
                                return std::nullopt;
                            }
                            if (!whileCopying) {
                                return 3;
                            }
                            if (looked && !damagedAgain) {
                                damagedAgain = true;
                                damage(damaged);
                            }
                            return std::nullopt;
                        });
                        anewAsked = press(first.undoAsk, [&](const QString &text) {
                            looked = looked || text.startsWith(QStringLiteral("Checking which songs "));
                            if (!whileCopying && looked && !damagedAgain
                                && text.startsWith(QStringLiteral("Checking the backups of that save"))) {
                                damagedAgain = true;
                                damage(damaged);
                            }
                        });
                    }
                    const bool asksAnew = told(whileCopying ? "damaged again while it copies" : "damaged again while it checks the backups",
                                               anewAsked, damagedAgain && !anewAsked.undoAsk.empty() && nothingChanged());
                    assert(asksAnew);
                }
                readable();
                const SaveLoopResult went = press(first.undoAsk);
                const bool allWent = told("reads and does not list it", went, went.error.isEmpty() && !fs::exists(destination)
                    && !fs::exists(analysis) && !fs::exists(cover) && testing::fileBytes(anew) == asBefore
                    && testing::fileBytes(pdb) == pdbBefore
                    && !went.notes.join(QLatin1Char(' ')).contains(QStringLiteral("that save copied")));
                assert(allWent);
                continue;
            }
            // Another one that does not read since: asked anew, about both.
            const fs::path other = engineIsDamaged ? oneLibrary : engineDb;
            damage(other);
            const SaveLoopResult both = press(first.undoAsk);
            const bool askedAnew = told("asked anew", both, both.undoAsk.size() == 2 && nothingChanged()
                && both.error.contains(QStringLiteral("OneLibrary and the Engine library")));
            assert(askedAnew);
            if (engineIsDamaged) {
                onlyRekordbox();
            } else {
                fs::remove_all(stick.engine);
            }
            if (engineIsDamaged) {
                // It reads again and lists the song, by the look before the
                // first write: refused, whatever was said.
                damage(damaged);
                bool looking = false;
                bool readsAgain = false;
                const testing::ReadStops atCopies([&](const fs::path &read) -> std::optional<std::size_t> {
                    if (looking && !readsAgain && read == pdb) {
                        readsAgain = true;
                        fs::remove_all(stick.engine);
                        fs::copy(aside / "engine-with", stick.engine, fs::copy_options::recursive);
                    }
                    return std::nullopt;
                });
                const SaveLoopResult lists = press(first.undoAsk, [&](const QString &text) {
                    looking = looking || text == QStringLiteral("Checking which songs the Engine library uses");
                });
                const bool refusedNow = told("reads again and lists it", lists, readsAgain && lists.undoOtherLibrary && nothingChanged());
                assert(refusedNow);
                onlyRekordbox();
            }
            damage(damaged);
            const SaveLoopResult yes = press(first.undoAsk);
            // What the damaged library may name stays beside the song: only
            // OneLibrary shares rekordbox's folder.
            const QString note = yes.notes.join(QLatin1Char(' '));
            const bool stays = told("after the yes", yes, yes.error.isEmpty() && fs::exists(destination)
                && testing::fileBytes(destination) == sourceBytes && testing::fileBytes(pdb) == pdbBefore
                && testing::fileBytes(damaged) == junk && fs::exists(analysis) != engineIsDamaged && fs::exists(cover) != engineIsDamaged
                && note.contains(QStringLiteral("One song that save copied stays on the stick"))
                && testing::fileBytes(anew) == asBefore && !fs::exists(setAside)
                // The song and where it is: no page lists one that no library has.
                && note.contains(QStringLiteral("whether it is used: \u201c04 Imported S\u00f6ng.flac\u201d in Contents/Hand Built/From Disk."))
                && note.contains(QStringLiteral("delete it there with a file manager"))
                && !note.contains(QStringLiteral("Clean Up Duplicates")));
            assert(stays);
            // No later undo takes it without the same look.
            if (engineIsDamaged) {
                fs::remove_all(stick.engine);
                fs::copy(aside / "engine-with", stick.engine, fs::copy_options::recursive);
                const SaveLoopResult later = press({});
                const bool stillThere = told("a later undo", later, !later.error.isEmpty() && fs::exists(destination));
                assert(stillThere);
            }
        }
        // Five songs: three are named, all are in the log.
        {
            fs::remove(destination);
            onlyRekordbox();
            SaveLoopResult many = import({QStringLiteral("rekordbox")}, QString());
            infrastructure::backup::FilesystemBackupStore store(many.backups.front().backupDir.toStdString(), pathToUtf8(stick.root));
            const fs::path folder = stick.root / "Contents" / "Made Up";
            fs::create_directories(folder);
            std::vector<std::string> songs;
            for (const char *name : {"1.mp3", "2.mp3", "3.mp3", "4.mp3"}) {
                songs.push_back(pathToUtf8(folder / name));
            }
            UndoableBackup more = many.backups.front();
            more.id = QString::fromStdString(store.backup({}, "created", songs).id);
            more.identity.clear();
            many.backups.push_back(more);
            for (const std::string &file : songs) {
                std::ofstream(pathFromUtf8(file), std::ios::binary) << "copied by that save";
            }
            fs::create_directories(stick.engine / "Database2");
            std::ofstream(stick.engine / "Database2" / "m.db", std::ios::binary) << junk;
            const SaveLoopResult asks = undoAs(std::make_shared<RestoreBackupsChange>(many.backups), {});
            const auto undo = std::make_shared<RestoreBackupsChange>(many.backups);
            undo->allowOver(asks.undoAsk);
            const SaveLoopResult undone = undoAs(undo, {});
            const QString note = undone.notes.join(QLatin1Char(' '));
            if (!undone.error.isEmpty() || !note.contains(QStringLiteral("5 songs that save copied stay on the stick"))) {
                std::cerr << "FAILED, 26, five songs: " << undone.error.toStdString() << " / " << note.toStdString() << "\n";
            }
            assert(undone.error.isEmpty() && fs::exists(destination));
            assert(note.contains(QStringLiteral("5 songs that save copied stay on the stick")));
            assert(note.contains(QStringLiteral("\u201c1.mp3\u201d in Contents/Made Up, \u201c2.mp3\u201d in Contents/Made Up "
                                                "and 2 more, every one in the log.")));
            const std::string logged = testing::fileBytes(log);
            for (const std::string &file : songs) {
                assert(fs::exists(pathFromUtf8(file)) && logged.find("copied by that save: " + file) != std::string::npos);
            }
        }
        std::cout << "case 26 (Undo keeps a song that a library made since lists, or that it can't tell of) OK\n";
    }

    std::cout << "import_track_change_test: all cases passed\n";
    return 0;
}
