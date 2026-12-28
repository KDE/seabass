// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// stageTrackImport: a plan of files turned into the changes of one save,
// and that save run on a copy of the anonymized fixture as a stick with
// all three libraries. The tags and audio properties come from readers
// of this test's own (the staging is what is tested, not TagLib).
// 1. Files a library could not list are left out with their reason, and
//    the rest are staged; a long comment is cut rather than costing the
//    track.
// 2. The save: a new playlist, the tracks in it in the order offered, in
//    every library.
// 3. A second import into that playlist at its top.
// 4. Undo.

#include <algorithm>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>

#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/track_import_staging.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "audio_file_fixture.hpp"
#include "engine_change_fixture.hpp"

#include <djinterop/djinterop.hpp>

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;

namespace
{

// What the test says each source file's tags and audio are.
struct Fake
{
    domain::TrackTags tags;
    application::FileMetadata audio;
    bool readable = true;
};
std::map<std::string, Fake> files;

class FakeTags : public application::TrackTagReader
{
public:
    std::optional<domain::TrackTags> read(const std::string &file) override
    {
        const auto found = files.find(file);
        return found == files.end() || !found->second.readable ? std::nullopt : std::optional(found->second.tags);
    }
};

class FakeProbe : public application::TrackMetadataProbe
{
public:
    std::optional<application::FileMetadata> read(const std::string &file) override
    {
        const auto found = files.find(file);
        return found == files.end() || !found->second.readable ? std::nullopt : std::optional(found->second.audio);
    }
};

// One file on the computer with its made-up tags, and its plan entry.
domain::ImportPlanEntry offer(const fs::path &computer, const std::string &name, const std::string &title,
                              const std::string &destination)
{
    fs::create_directories(computer);
    const fs::path file = computer / name;
    std::ofstream(file, std::ios::binary) << "audio of " << name << std::string(4000, 'x');
    Fake fake;
    fake.tags.title = title;
    fake.tags.artist = "Stager";
    fake.tags.album = "Staged";
    fake.tags.bpm = 124.0;
    fake.audio.durationSeconds = 100.5;
    fake.audio.bitrate = 320;
    fake.audio.sampleRate = 44100;
    files[pathToUtf8(file)] = fake;
    domain::ImportPlanEntry entry;
    entry.offered.file.filePath = pathToUtf8(file);
    entry.offered.file.fileSizeBytes = fs::file_size(file);
    entry.offered.readable = true;
    entry.verdict = domain::ImportVerdict::Import;
    entry.destination = destination;
    return entry;
}

// The files of the playlist `name` in one library, in order, as the
// reader of that library lists them.
template <typename Reader>
std::vector<std::string> playlistOf(Reader &&reader, const std::string &name)
{
    std::map<int, std::string> byPosition;
    for (const auto &track : reader.readAll()) {
        for (const auto &membership : track.playlists) {
            if (membership.name == name) {
                assert(byPosition.emplace(membership.position, track.filePath).second && "one track per place");
            }
        }
    }
    std::vector<std::string> ordered;
    for (const auto &[position, file] : byPosition) {
        ordered.push_back(file);
    }
    return ordered;
}

const QStringList AllThree{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")};

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: track_import_staging_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = pathFromUtf8(argv[1]);
    testing::sandboxSeabassHome(testing::scratchRoot() / "track_import_staging_home");
    const fs::path computer = testing::scratchRoot() / "track_import_staging_computer";
    fs::remove_all(computer);
    const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "track_import_staging_stick");
    testing::levelImportCounter(stick);
    ImportTarget target{pathToQString(stick.root), stick.pioneerPath(), stick.enginePath(), AllThree};
    FakeTags tags;
    FakeProbe probe;
    // A file on the stick in the system's separators, as the readers give it (#208).
    const auto onStick = [&](const std::string &destination) {
        return pathToUtf8((stick.root / pathFromUtf8(destination)).make_preferred());
    };

    // 1. Six entries: three good ones, one the plan already settled, one
    //    that cannot be read, one whose title no page holds; and one with
    //    a comment far too long, which is cut.
    domain::ImportPlan plan;
    plan.entries.push_back(offer(computer, "one.mp3", "One", "Contents/Stager/Staged/one.mp3"));
    plan.entries.push_back(offer(computer, "two.mp3", "Two", "Contents/Stager/Staged/two.mp3"));
    plan.entries.push_back(offer(computer, "settled.mp3", "Settled", "Contents/Stager/Staged/settled.mp3"));
    plan.entries.back().verdict = domain::ImportVerdict::AlreadyOnStick;
    plan.entries.push_back(offer(computer, "broken.mp3", "Broken", "Contents/Stager/Staged/broken.mp3"));
    files[plan.entries.back().offered.file.filePath].readable = false;
    plan.entries.push_back(offer(computer, "endless.mp3", "", "Contents/Stager/Staged/endless.mp3"));
    for (int i = 0; i < 2500; ++i) {
        files[plan.entries.back().offered.file.filePath].tags.title += "\xc3\xa9";
    }
    plan.entries.push_back(offer(computer, "wordy.mp3", "Wordy", "Contents/Stager/Staged/wordy.mp3"));
    for (int i = 0; i < 2500; ++i) {
        files[plan.entries.back().offered.file.filePath].tags.comment += "\xc3\xa9";
    }
    plan.entries.push_back(offer(computer, "norate.mp3", "No Rate", "Contents/Stager/Staged/norate.mp3"));
    files[plan.entries.back().offered.file.filePath].audio.sampleRate = 0;

    const StagedImport staged =
        stageTrackImport(plan, target, tags, probe, "2026-11-25", ImportPlaylist{"Staged Import", true, std::nullopt});
    assert(staged.staged.size() == 3 && staged.leftOut.size() == 3);
    assert(staged.leftOut[0].sourceFile == pathToUtf8(computer / "broken.mp3")
           && staged.leftOut[0].why.find("could not be read") != std::string::npos);
    assert(staged.leftOut[1].sourceFile == pathToUtf8(computer / "endless.mp3")
           && staged.leftOut[1].why.find("do not fit a page") != std::string::npos);
    assert(staged.leftOut[2].sourceFile == pathToUtf8(computer / "norate.mp3")
           && staged.leftOut[2].why.find("sample rate") != std::string::npos);
    // The playlist first, then import and entry per file, tied together.
    assert(staged.changes.size() == 1 + 3 * 2);
    assert(std::dynamic_pointer_cast<CreatePlaylistChange>(staged.changes[0]) && staged.refusal.empty());
    // The new playlist is one unit with the first import: a cancel
    // before it would otherwise leave the playlist behind, empty.
    assert(staged.changes[0]->unitKeys().contains(staged.changes[1]->unitKeys().last())
           && !staged.changes[0]->unitKeys().contains(staged.changes[3]->unitKeys().last()));
    for (size_t i = 1; i < staged.changes.size(); i += 2) {
        const auto import = std::dynamic_pointer_cast<ImportTrackChange>(staged.changes[i]);
        const auto entry = std::dynamic_pointer_cast<AddToPlaylistChange>(staged.changes[i + 1]);
        assert(import && entry && entry->playlistEdited() == QStringLiteral("Staged Import"));
        bool shared = false;
        for (const QString &key : import->unitKeys()) {
            shared = shared || (key != import->id() && entry->unitKeys().contains(key));
        }
        assert(shared && "a cancel keeps a track and its playlist entry together");
        assert(import->owner() == entry->owner() && "one page's save");
    }
    std::cout << "case 1 (three staged with their playlist entries; an unreadable file, a title no page holds and a "
                 "file without a sample rate left out, each with its reason) OK\n";

    // 2. The save.
    const std::vector<std::string> expected = {onStick("Contents/Stager/Staged/one.mp3"), onStick("Contents/Stager/Staged/two.mp3"),
                                               onStick("Contents/Stager/Staged/wordy.mp3")};
    const SaveLoopResult saved = testing::saveChanges(staged.changes, stick.pioneerPath(), stick.enginePath());
    if (!saved.error.isEmpty()) {
        std::cerr << "save: " << saved.error.toStdString() << "\n";
    }
    assert(saved.error.isEmpty() && saved.skippedIds.isEmpty() && saved.appliedIds.size() == 7);
    assert(playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)), "Staged Import") == expected);
    assert(playlistOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)), "Staged Import") == expected);
    assert(playlistOf(infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()), "Staged Import") == expected);
    assert(!fs::exists(stick.root / "Contents" / "Stager" / "Staged" / "broken.mp3")
           && !fs::exists(stick.root / "Contents" / "Stager" / "Staged" / "endless.mp3")
           && !fs::exists(stick.root / "Contents" / "Stager" / "Staged" / "settled.mp3"));
    {
        // The long comment: its first 250 characters in the row.
        const auto tracks = infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll();
        std::string comment;
        for (const auto &t : tracks) {
            if (t.filePath == expected[2]) {
                comment = t.comment;
            }
        }
        assert(comment.size() == 500 && "250 characters of two bytes each");
    }
    std::cout << "case 2 (one save: the playlist made, three tracks in it in order in all three libraries) OK\n";

    // 3. One more, dropped at the top of the playlist that now exists.
    domain::ImportPlan more;
    more.entries.push_back(offer(computer, "zero.mp3", "Zero", "Contents/Stager/Staged/zero.mp3"));
    const StagedImport second = stageTrackImport(more, target, tags, probe, "2026-11-25", ImportPlaylist{"Staged Import", false, 0});
    assert(second.changes.size() == 3 && second.leftOut.empty() && second.note.empty());
    const SaveLoopResult savedSecond = testing::saveChanges(second.changes, stick.pioneerPath(), stick.enginePath());
    if (!savedSecond.error.isEmpty()) {
        std::cerr << "save: " << savedSecond.error.toStdString() << "\n";
    }
    assert(savedSecond.error.isEmpty() && savedSecond.appliedIds.size() == 3);
    std::vector<std::string> withZero = expected;
    withZero.insert(withZero.begin(), onStick("Contents/Stager/Staged/zero.mp3"));
    assert(playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)), "Staged Import") == withZero);
    assert(playlistOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)), "Staged Import") == withZero);
    assert(playlistOf(infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()), "Staged Import") == withZero);
    std::cout << "case 3 (a file dropped at the top of the playlist is first in it, in all three libraries) OK\n";

    // 4. Undo of that second save: the playlist is the three again.
    const SaveLoopResult undone = testing::undoSave(savedSecond, stick.pioneerPath(), stick.enginePath());
    assert(undone.error.isEmpty());
    assert(!fs::exists(pathFromUtf8(withZero[0])));
    assert(playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)), "Staged Import") == expected);
    assert(playlistOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)), "Staged Import") == expected);
    assert(playlistOf(infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()), "Staged Import") == expected);
    std::cout << "case 4 (Undo: the dropped file and its entry are gone, the playlist as before) OK\n";

    // 4b. Three files dropped between the first and the second track:
    //     they stand there in the order offered.
    {
        domain::ImportPlan middle;
        for (const char *name : {"m1", "m2", "m3"}) {
            middle.entries.push_back(offer(computer, std::string(name) + ".mp3", name,
                                           std::string("Contents/Stager/Staged/") + name + ".mp3"));
        }
        const StagedImport dropped =
            stageTrackImport(middle, target, tags, probe, "2026-11-25", ImportPlaylist{"Staged Import", false, 1});
        // Three imports, each with its entry at the end, and one move of
        // the run: not a rewrite of the playlist per file.
        assert(dropped.refusal.empty() && dropped.note.empty() && dropped.changes.size() == 7);
        for (size_t i = 1; i < 6; i += 2) {
            const auto entry = std::dynamic_pointer_cast<AddToPlaylistChange>(dropped.changes[i]);
            assert(entry && !entry->toIndex());
        }
        const auto run = std::dynamic_pointer_cast<PlaceInPlaylistChange>(dropped.changes[6]);
        assert(run && run->toIndex() == 1 && run->files().size() == 3);
        const SaveLoopResult savedDrop = testing::saveChanges(dropped.changes, stick.pioneerPath(), stick.enginePath());
        assert(savedDrop.error.isEmpty() && savedDrop.appliedIds.size() == 7);
        const std::vector<std::string> order = {expected[0],
                                                onStick("Contents/Stager/Staged/m1.mp3"),
                                                onStick("Contents/Stager/Staged/m2.mp3"),
                                                onStick("Contents/Stager/Staged/m3.mp3"),
                                                expected[1],
                                                expected[2]};
        assert(playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)), "Staged Import") == order);
        assert(playlistOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)), "Staged Import") == order);
        assert(playlistOf(infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()), "Staged Import") == order);
    }
    std::cout << "case 4b (three files dropped at a place stand there in the order offered) OK\n";

    // 4c. The playlist asked of the stick: nothing is staged for one
    //     that is not in every library, for a new one in a folder, or for
    //     libraries that are not the stick's.
    {
        domain::ImportPlan one;
        one.entries.push_back(offer(computer, "p.mp3", "P", "Contents/Stager/Staged/p.mp3"));
        const auto refusalOf = [&](const ImportTarget &where, const ImportPlaylist &playlist) {
            const StagedImport result = stageTrackImport(one, where, tags, probe, "2026-11-25", playlist);
            assert((result.refusal.empty()) == (!result.changes.empty()));
            return result.refusal;
        };
        assert(refusalOf(target, {"Never Made", false, std::nullopt}).find("is not in every library") != std::string::npos);
        assert(refusalOf(target, {"A Folder/New", true, std::nullopt}).find("cannot hold a \"/\"") != std::string::npos);
        ImportTarget two = target;
        two.libraries = QStringList{QStringLiteral("rekordbox"), QStringLiteral("engine")};
        assert(refusalOf(two, {"Staged Import", false, std::nullopt}).find("are not the ones") != std::string::npos);
        // A playlist only Engine has.
        auto engineOnly = std::make_shared<CreatePlaylistChange>(stick.pioneerPath(), stick.enginePath(), "Engine Alone",
                                                                 QStringList{QStringLiteral("engine")});
        assert(testing::saveChanges({engineOnly}, stick.pioneerPath(), stick.enginePath()).error.isEmpty());
        const std::string alone = refusalOf(target, {"Engine Alone", false, std::nullopt});
        assert(alone.find("is not in every library") != std::string::npos && alone.find("rekordbox") != std::string::npos
               && alone.find("(not in rekordbox, OneLibrary)") != std::string::npos);
        // Made new, it is made where it is missing, and the tracks listed everywhere.
        assert(refusalOf(target, {"Engine Alone", true, std::nullopt}).empty());
        assert(refusalOf(target, {"Staged Import", false, std::nullopt}).empty());
    }
    std::cout << "case 4c (a playlist not in every library, a new one in a folder, other libraries than the stick's: "
                 "nothing staged, with the reason) OK\n";

    // 4d. Undo of a save that made the playlist, on a stick of its own:
    //     the playlist, the files and the rows are gone.
    {
        const testing::EngineChangeStick other = testing::makeEngineChangeStick(fixture, "track_import_staging_undo");
        testing::levelImportCounter(other);
        ImportTarget there{pathToQString(other.root), other.pioneerPath(), other.enginePath(), AllThree};
        domain::ImportPlan two;
        two.entries.push_back(offer(computer, "u1.mp3", "U1", "Contents/Stager/Undo/u1.mp3"));
        two.entries.push_back(offer(computer, "u2.mp3", "U2", "Contents/Stager/Undo/u2.mp3"));
        const size_t rowsBefore = infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(other.pioneer)).readAll().size();
        const StagedImport made = stageTrackImport(two, there, tags, probe, "2026-11-25", ImportPlaylist{"To Undo", true, std::nullopt});
        const SaveLoopResult savedMade = testing::saveChanges(made.changes, other.pioneerPath(), other.enginePath());
        assert(savedMade.error.isEmpty() && savedMade.appliedIds.size() == 5);
        assert(playlistOf(infrastructure::engine::LibdjinteropEngineReader(other.engineUtf8()), "To Undo").size() == 2);
        const SaveLoopResult undoneMade = testing::undoSave(savedMade, other.pioneerPath(), other.enginePath());
        assert(undoneMade.error.isEmpty());
        assert(!fs::exists(other.root / "Contents" / "Stager" / "Undo" / "u1.mp3")
               && !fs::exists(other.root / "Contents" / "Stager" / "Undo" / "u2.mp3"));
        assert(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(other.pioneer)).readAll().size() == rowsBefore);
        const PlaylistWhereabouts gone = playlistWhereabouts(other.pioneerPath(), other.enginePath(), "To Undo");
        assert(gone.having.isEmpty() && gone.onStick.size() == 3 && "the playlist is in no library again");
    }
    std::cout << "case 4d (Undo of the save that made the playlist: playlist, files and rows gone) OK\n";

    // 4e. An export.pdb whose track table cannot start a new page (its
    //     empty candidate is a page in use, as some real sticks have it):
    //     the batch is rehearsed, the tracks the last page has no room
    //     for are left out, and the save of the rest goes through instead
    //     of failing at the first that does not fit and taking the ones
    //     before it back.
    {
        const testing::EngineChangeStick full = testing::makeEngineChangeStick(fixture, "track_import_staging_full");
        testing::levelImportCounter(full);
        const fs::path pdbFile = full.pioneer / "rekordbox" / "export.pdb";
        std::string pdb = testing::fileBytes(pdbFile);
        const auto u32 = [&](size_t at) {
            return static_cast<std::uint32_t>(static_cast<unsigned char>(pdb[at]) | (static_cast<unsigned char>(pdb[at + 1]) << 8)
                                              | (static_cast<unsigned char>(pdb[at + 2]) << 16)
                                              | (static_cast<unsigned char>(pdb[at + 3]) << 24));
        };
        for (std::uint32_t table = 0; table < u32(8); ++table) {
            const size_t entry = 28 + 16 * table;
            if (u32(entry) == 0) {
                // empty_candidate: the table's own first page.
                for (int i = 0; i < 4; ++i) {
                    pdb[entry + 4 + i] = pdb[entry + 8 + i];
                }
            }
        }
        std::ofstream(pdbFile, std::ios::binary | std::ios::trunc) << pdb;
        ImportTarget there{pathToQString(full.root), full.pioneerPath(), full.enginePath(), AllThree};
        domain::ImportPlan many;
        for (int i = 0; i < 30; ++i) {
            const std::string name = "f" + std::to_string(i) + ".mp3";
            many.entries.push_back(offer(computer, name, "F" + std::to_string(i), "Contents/Stager/Full/" + name));
        }
        const StagedImport fitted = stageTrackImport(many, there, tags, probe, "2026-11-25", std::nullopt);
        assert(fitted.staged.size() + fitted.leftOut.size() == 30);
        assert(!fitted.leftOut.empty() && fitted.staged.size() < 30 && "a page holds some ten track rows, not thirty");
        for (const LeftOut &left : fitted.leftOut) {
            assert(left.why.find("page") != std::string::npos);
        }
        assert(fitted.changes.size() == fitted.staged.size() && !fitted.staged.empty() && "some fit the last page");
        {
            const SaveLoopResult savedFitted = testing::saveChanges(fitted.changes, full.pioneerPath(), full.enginePath());
            if (!savedFitted.error.isEmpty()) {
                std::cerr << "save: " << savedFitted.error.toStdString() << "\n";
            }
            assert(savedFitted.error.isEmpty() && savedFitted.appliedIds.size() == static_cast<qsizetype>(fitted.changes.size()));
        }
        std::cout << "case 4e (an export.pdb that cannot grow: " << fitted.staged.size() << " of 30 staged and saved, "
                  << fitted.leftOut.size() << " left out before the save) OK\n";
    }

    // 4f. A folder is not a playlist: nothing is staged into its path,
    //     whether it is asked for as it is or as one to make.
    {
        const testing::EngineChangeStick foldered = testing::makeEngineChangeStick(fixture, "track_import_staging_folder");
        testing::levelImportCounter(foldered);
        {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(foldered.pioneer / "rekordbox" / "export.pdb"));
            rows.createPlaylist(0, "Sets", true);
            assert(rows.commit());
            infrastructure::onelibrary::OneLibraryCueWriter writer(pathToUtf8(foldered.pioneer));
            writer.createPlaylist("", "Sets", true);
            infrastructure::engine::createEnginePlaylist(foldered.engineUtf8(), std::vector<std::string>{"Sets", "Inner"});
        }
        ImportTarget there{pathToQString(foldered.root), foldered.pioneerPath(), foldered.enginePath(), AllThree};
        assert(playlistWhereabouts(foldered.pioneerPath(), foldered.enginePath(), "Sets").having.size() == 3
               && "the lookup alone takes the folder for a playlist");
        domain::ImportPlan one;
        one.entries.push_back(offer(computer, "s.mp3", "S", "Contents/Stager/Sets/s.mp3"));
        for (const bool create : {false, true}) {
            const StagedImport into =
                stageTrackImport(one, there, tags, probe, "2026-11-25", ImportPlaylist{"Sets", create, std::nullopt});
            assert(into.changes.empty() && into.refusal.find("is a folder") != std::string::npos);
        }
    }
    std::cout << "case 4f (a folder at the playlist's path: nothing staged, with the reason) OK\n";

    // 4i. createWhereMissing (Browse's Own Recordings): made in the
    //     libraries that lack the playlist and only there, nothing made
    //     where none does, refused for a folder or a name held twice; the
    //     staged set without it is what it was.
    {
        const testing::EngineChangeStick spread = testing::makeEngineChangeStick(fixture, "track_import_staging_where_missing");
        testing::levelImportCounter(spread);
        const QString pioneerQ = spread.pioneerPath();
        const QString engineQ = spread.enginePath();
        const auto plant = [&](const std::string &name, const QStringList &libraries) {
            const auto made = std::make_shared<CreatePlaylistChange>(pioneerQ, engineQ, name, libraries);
            assert(testing::saveChanges({made}, pioneerQ, engineQ).error.isEmpty());
        };
        plant("Everywhere", AllThree);
        plant("Two Have", QStringList{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")});
        plant("Foldered", QStringList{QStringLiteral("onelibrary"), QStringLiteral("engine")});
        {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(spread.pioneer / "rekordbox" / "export.pdb"));
            rows.createPlaylist(0, "Foldered", true);
            assert(rows.commit());
            // "Odd/Twice" spelled by two of Engine's playlists: one of that
            // name, and "Twice" inside "Odd".
            auto db = djinterop::engine::load_database(spread.engineUtf8());
            db.create_root_playlist("Odd/Twice");
            db.create_root_playlist("Odd").create_sub_playlist("Twice");
        }
        ImportTarget there{pathToQString(spread.root), pioneerQ, engineQ, AllThree};
        domain::ImportPlan one;
        one.entries.push_back(offer(computer, "w.mp3", "W", "Contents/Stager/Spread/w.mp3"));
        const auto whereMissing = [](const std::string &name) {
            ImportPlaylist playlist{name, false, std::nullopt};
            playlist.createWhereMissing = true;
            return playlist;
        };
        const auto stage = [&](const ImportPlaylist &playlist) {
            return stageTrackImport(one, there, tags, probe, "2026-11-25", playlist);
        };
        const auto idsOf = [](const StagedImport &staged) {
            std::vector<QString> ids;
            for (const auto &change : staged.changes) {
                ids.push_back(change->id());
            }
            return ids;
        };
        const auto creates = [](const StagedImport &staged) {
            return std::count_if(staged.changes.begin(), staged.changes.end(), [](const auto &change) {
                return std::dynamic_pointer_cast<CreatePlaylistChange>(change) != nullptr;
            });
        };
        // Lacking in none: nothing made, the set as without the flag.
        const StagedImport everywhere = stage(whereMissing("Everywhere"));
        assert(everywhere.refusal.empty() && everywhere.createdIn.isEmpty() && creates(everywhere) == 0);
        assert(idsOf(everywhere) == idsOf(stage({"Everywhere", false, std::nullopt})));
        // Lacking in all: made in all three, as a new playlist is.
        const StagedImport nowhere = stage(whereMissing("Nowhere"));
        assert(nowhere.refusal.empty() && nowhere.createdIn == AllThree && creates(nowhere) == 1);
        assert(idsOf(nowhere) == idsOf(stage({"Nowhere", true, std::nullopt})));
        // Lacking in Engine: made there only; without the flag refused as
        // before.
        const StagedImport two = stage(whereMissing("Two Have"));
        assert(two.refusal.empty() && (two.createdIn == QStringList{QStringLiteral("engine")}) && creates(two) == 1);
        const auto made = std::dynamic_pointer_cast<CreatePlaylistChange>(two.changes.front());
        assert(made && (made->formatsTouched() == QStringList{QStringLiteral("engine")}));
        const StagedImport plain = stage({"Two Have", false, std::nullopt});
        assert(plain.changes.empty() && plain.createdIn.isEmpty()
               && plain.refusal.find("is not in every library on the stick (not in Engine DJ)") != std::string::npos);
        // A folder in rekordbox, a name Engine holds twice: nothing.
        const StagedImport foldered = stage(whereMissing("Foldered"));
        assert(foldered.changes.empty() && foldered.createdIn.isEmpty()
               && foldered.refusal.find("is a folder in rekordbox") != std::string::npos);
        const StagedImport twice = stage(whereMissing("Odd/Twice"));
        assert(twice.changes.empty() && twice.createdIn.isEmpty()
               && twice.refusal.find("More than one playlist is called \"Odd/Twice\" in Engine DJ,") != std::string::npos);
        // Saved: the playlist once in every library, the track in it.
        const SaveLoopResult saved = testing::saveChanges(two.changes, pioneerQ, engineQ);
        assert(saved.error.isEmpty() && saved.skippedIds.isEmpty());
        for (const char *catalog : {"rekordbox", "onelibrary", "engine"}) {
            const PlaylistPathsRead paths = playlistPathsIn(catalog, pathToUtf8(std::string(catalog) == "engine" ? spread.engine
                                                                                               : spread.pioneer));
            assert(paths.error.empty());
            assert(std::count(paths.paths.begin(), paths.paths.end(), "Two Have") == 1 && "once in each library");
        }
        const std::vector<std::string> w{pathToUtf8(spread.root / "Contents" / "Stager" / "Spread" / "w.mp3")};
        assert(playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(spread.pioneer)), "Two Have") == w);
        assert(playlistOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(spread.pioneer)), "Two Have") == w);
        assert(playlistOf(infrastructure::engine::LibdjinteropEngineReader(spread.engineUtf8()), "Two Have") == w);
        // A library that cannot be read (a folder where Engine's database
        // should be) is not one that lacks the playlist: refused, saying
        // so, rather than made there a second time.
        const fs::path engineDb = spread.engine / "Database2" / "m.db";
        const fs::path aside = engineDb.parent_path() / "m.db.aside";
        fs::rename(engineDb, aside);
        fs::create_directory(engineDb);
        const StagedImport unread = stage(whereMissing("Nowhere"));
        assert(unread.changes.empty() && unread.createdIn.isEmpty()
               && unread.refusal.find("The playlists of Engine DJ on the stick could not be read") != std::string::npos);
        fs::remove(engineDb);
        fs::rename(aside, engineDb);
    }
    std::cout << "case 4i (made where missing: only in the libraries that lack it, nowhere when none does; a folder "
                 "or a name held twice refused; the set without it unchanged) OK\n";

    // 4j. "Odd/Kid" is Kid in the folder Odd for rekordbox and OneLibrary,
    //     and one top-level playlist of that name for Engine (#324): no
    //     library lacks the path, and yet nothing is staged into it. Where
    //     the three agree, the tracks go in as before.
    {
        const testing::EngineChangeStick twins = testing::makeEngineChangeStick(fixture, "track_import_staging_twins");
        testing::levelImportCounter(twins);
        const QString pioneerQ = twins.pioneerPath();
        const QString engineQ = twins.enginePath();
        {
            infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(twins.pioneer / "rekordbox" / "export.pdb"));
            const auto odd = rows.createPlaylist(0, "Odd", true);
            rows.createPlaylist(odd, "Kid", false);
            rows.createPlaylist(odd, "Same", false);
            assert(rows.commit());
            infrastructure::onelibrary::OneLibraryCueWriter writer(pathToUtf8(twins.pioneer));
            writer.createPlaylist("", "Odd", true);
            writer.createPlaylist("Odd", "Kid", false);
            writer.createPlaylist("Odd", "Same", false);
            auto db = djinterop::engine::load_database(twins.engineUtf8());
            db.create_root_playlist("Odd/Kid");
            db.create_root_playlist("Odd").create_sub_playlist("Same");
        }
        ImportTarget there{pathToQString(twins.root), pioneerQ, engineQ, AllThree};
        domain::ImportPlan one;
        one.entries.push_back(offer(computer, "k.mp3", "K", "Contents/Stager/Twins/k.mp3"));
        const auto stage = [&](const ImportPlaylist &playlist) {
            return stageTrackImport(one, there, tags, probe, "2026-11-25", playlist);
        };
        for (const std::optional<int> at : {std::optional<int>(), std::optional<int>(0)}) {
            const StagedImport into = stage({"Odd/Kid", false, at});
            assert(into.changes.empty() && into.refusal.find("different playlists") != std::string::npos);
        }
        // Told which is meant: the library it is another one in is named.
        ImportPlaylist told{"Odd/Kid", false, std::nullopt};
        told.wanted = domain::PlaylistPath::of({"Odd", "Kid"});
        const StagedImport toldInto = stage(told);
        assert(toldInto.changes.empty()
               && toldInto.refusal.find("in Engine DJ it is another playlist that reads the same") != std::string::npos);
        // One playlist in all three: the first at its end, the second at
        // its top.
        std::vector<std::string> inIt;
        for (const char *name : {"k", "top"}) {
            domain::ImportPlan next;
            next.entries.push_back(offer(computer, std::string(name) + ".mp3", name,
                                         "Contents/Stager/Twins/" + std::string(name) + ".mp3"));
            ImportPlaylist into{"Odd/Same", false, inIt.empty() ? std::optional<int>() : std::optional<int>(0)};
            into.wanted = domain::PlaylistPath::of({"Odd", "Same"});
            const StagedImport same = stageTrackImport(next, there, tags, probe, "2026-11-25", into);
            assert(same.refusal.empty() && same.note.empty() && !same.changes.empty());
            const SaveLoopResult saved = testing::saveChanges(same.changes, pioneerQ, engineQ);
            assert(saved.error.isEmpty() && saved.skippedIds.isEmpty());
            inIt.insert(inIt.begin(),
                        pathToUtf8(twins.root / "Contents" / "Stager" / "Twins" / (std::string(name) + ".mp3")));
        }
        assert(playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(twins.pioneer)), "Odd/Same") == inIt);
        assert(playlistOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(twins.pioneer)), "Odd/Same") == inIt);
        assert(playlistOf(infrastructure::engine::LibdjinteropEngineReader(twins.engineUtf8()), "Odd/Same") == inIt);
    }
    std::cout << "case 4j (a path that is another playlist in one library: nothing staged; one playlist in folders "
                 "in all three: in it) OK\n";

    // 4g. An export.pdb whose playlist-entries table cannot start a new
    //     page: the move of the run to its place would rewrite the
    //     playlist onto pages the table cannot have. Rehearsed, it is not
    //     staged, the tracks go to the end and the save goes through.
    {
        const testing::EngineChangeStick tight = testing::makeEngineChangeStick(fixture, "track_import_staging_entries");
        testing::levelImportCounter(tight);
        const fs::path pdbFile = tight.pioneer / "rekordbox" / "export.pdb";
        std::string pdb = testing::fileBytes(pdbFile);
        const auto u32 = [&](size_t at) {
            return static_cast<std::uint32_t>(static_cast<unsigned char>(pdb[at]) | (static_cast<unsigned char>(pdb[at + 1]) << 8)
                                              | (static_cast<unsigned char>(pdb[at + 2]) << 16)
                                              | (static_cast<unsigned char>(pdb[at + 3]) << 24));
        };
        bool found = false;
        for (std::uint32_t table = 0; table < u32(8); ++table) {
            const size_t entry = 28 + 16 * table;
            if (u32(entry) == 8) {
                // playlist entries: empty_candidate made the table's own first page.
                for (int i = 0; i < 4; ++i) {
                    pdb[entry + 4 + i] = pdb[entry + 8 + i];
                }
                found = true;
            }
        }
        assert(found);
        std::ofstream(pdbFile, std::ios::binary | std::ios::trunc) << pdb;
        // The fixture's longest playlist that all three libraries have.
        std::map<std::string, size_t> sizes;
        for (const auto &track : infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(tight.pioneer)).readAll()) {
            for (const auto &membership : track.playlists) {
                ++sizes[membership.name];
            }
        }
        std::string longest;
        for (const auto &[name, size] : sizes) {
            const PlaylistWhereabouts where = playlistWhereabouts(tight.pioneerPath(), tight.enginePath(), name);
            if (where.having.size() == 3 && where.several.isEmpty() && (longest.empty() || size > sizes[longest])) {
                longest = name;
            }
        }
        assert(!longest.empty());
        const std::vector<std::string> before =
            playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(tight.pioneer)), longest);
        // Engine's copy of it, which need not be as long as rekordbox's.
        const std::vector<std::string> engineBefore =
            playlistOf(infrastructure::engine::LibdjinteropEngineReader(tight.engineUtf8()), longest);
        ImportTarget there{pathToQString(tight.root), tight.pioneerPath(), tight.enginePath(), AllThree};
        domain::ImportPlan two;
        two.entries.push_back(offer(computer, "t1.mp3", "T1", "Contents/Stager/Tight/t1.mp3"));
        two.entries.push_back(offer(computer, "t2.mp3", "T2", "Contents/Stager/Tight/t2.mp3"));
        const StagedImport atTop = stageTrackImport(two, there, tags, probe, "2026-11-25", ImportPlaylist{longest, false, 0});
        assert(atTop.refusal.empty() && atTop.staged.size() == 2);
        assert(atTop.note.find("end of") != std::string::npos && atTop.changes.size() == 4 && "no move is staged");
        const SaveLoopResult savedTight = testing::saveChanges(atTop.changes, tight.pioneerPath(), tight.enginePath());
        if (!savedTight.error.isEmpty()) {
            std::cerr << "save: " << savedTight.error.toStdString() << "\n";
        }
        assert(savedTight.error.isEmpty() && savedTight.appliedIds.size() == 4);
        std::vector<std::string> after = before;
        after.push_back(pathToUtf8(tight.root / "Contents" / "Stager" / "Tight" / "t1.mp3"));
        after.push_back(pathToUtf8(tight.root / "Contents" / "Stager" / "Tight" / "t2.mp3"));
        assert(playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(tight.pioneer)), longest) == after);
        std::vector<std::string> engineAfter = engineBefore;
        engineAfter.insert(engineAfter.end(), after.end() - 2, after.end());
        assert(playlistOf(infrastructure::engine::LibdjinteropEngineReader(tight.engineUtf8()), longest) == engineAfter);
        std::cout << "case 4g (a playlist of " << before.size()
                  << " whose entries cannot be rewritten: the two tracks at its end, no move staged, saved) OK\n";
    }

    // 4h. A file where a folder of the destination has to be: left out.
    {
        std::ofstream(stick.root / "Contents" / "Blocked") << "a file, not a folder";
        domain::ImportPlan under;
        under.entries.push_back(offer(computer, "b.mp3", "B", "Contents/Blocked/Album/b.mp3"));
        const StagedImport blocked = stageTrackImport(under, target, tags, probe, "2026-11-25", std::nullopt);
        assert(blocked.changes.empty() && blocked.leftOut.size() == 1
               && blocked.leftOut[0].why.find("a file is where the folder") != std::string::npos);
        fs::remove(stick.root / "Contents" / "Blocked");
    }
    std::cout << "case 4h (a file where the destination's folder has to be: left out) OK\n";

    // 4k. A file at the destination that this Mac lists and cannot open
    //     (#477): a copy would be a second file of its name. Left out.
    {
        domain::ImportPlan closed;
        closed.entries.push_back(offer(computer, "b.mp3", "B", "Contents/Closed/b.mp3"));
        infrastructure::doubtAboutNameForTesting = [&](const fs::path &path) {
            return path == stick.root / "Contents" / "Closed" / "b.mp3"
                ? infrastructure::nameTroubleCode(infrastructure::NameTrouble::Unopenable)
                : std::error_code();
        };
        const StagedImport left = stageTrackImport(closed, target, tags, probe, "2026-11-25", std::nullopt);
        infrastructure::doubtAboutNameForTesting = nullptr;
        assert(left.changes.empty() && left.leftOut.size() == 1
               && left.leftOut[0].why.find("this Mac cannot open it") != std::string::npos);
        // Staged before the doubt, it is asked again at Save.
        const StagedImport staged = stageTrackImport(closed, target, tags, probe, "2026-11-25", std::nullopt);
        assert(!staged.changes.empty());
        infrastructure::doubtAboutNameForTesting = [&](const fs::path &path) {
            return path == stick.root / "Contents" / "Closed" / "b.mp3"
                ? infrastructure::nameTroubleCode(infrastructure::NameTrouble::Unopenable)
                : std::error_code();
        };
        const auto saved = testing::saveChanges(staged.changes, stick.pioneerPath(), stick.enginePath());
        infrastructure::doubtAboutNameForTesting = nullptr;
        if (!saved.error.contains("this Mac cannot open it")) {
            std::cerr << "4k: the save says: " << saved.error.toStdString() << "\n";
        }
        assert(saved.error.contains("this Mac cannot open it") && saved.appliedIds.isEmpty());
        assert(!fs::exists(stick.root / "Contents" / "Closed" / "b.mp3"));
    }
    std::cout << "case 4k (a file at the destination a Mac cannot open: left out) OK\n";

    // 5. Nothing to stage is no change at all, not a lone playlist.
    domain::ImportPlan none;
    none.entries.push_back(offer(computer, "settled2.mp3", "Settled", "Contents/Stager/Staged/settled2.mp3"));
    none.entries.back().verdict = domain::ImportVerdict::PossibleDuplicate;
    assert(stageTrackImport(none, target, tags, probe, "2026-11-25", ImportPlaylist{"Never Made", true, std::nullopt}).changes.empty());
    {
        bool refused = false;
        try {
            (void)stageTrackImport(plan, target, tags, probe, "2026-11-25", ImportPlaylist{"Staged Import", false, -1});
        } catch (const std::invalid_argument &) {
            refused = true;
        }
        assert(refused && "a place below 0 is not a place");
        // A file whose place was taken since the plan was made is left
        // out, not staged to fail.
        domain::ImportPlan taken;
        taken.entries.push_back(offer(computer, "one again.mp3", "One Again", "Contents/Stager/Staged/one.mp3"));
        const StagedImport none2 = stageTrackImport(taken, target, tags, probe, "2026-11-25", std::nullopt);
        assert(none2.changes.empty() && none2.leftOut.size() == 1
               && none2.leftOut[0].why.find("on the stick already") != std::string::npos);
    }
    for (const char *date : {"", "25-11-2026"}) {
        bool refused = false;
        try {
            (void)stageTrackImport(plan, target, tags, probe, date, std::nullopt);
        } catch (const std::invalid_argument &) {
            refused = true;
        }
        assert(refused);
    }
    // Without a playlist: the imports alone.
    domain::ImportPlan loose;
    loose.entries.push_back(offer(computer, "loose.mp3", "Loose", "Contents/Stager/Staged/loose.mp3"));
    assert(stageTrackImport(loose, target, tags, probe, "2026-11-25", std::nullopt).changes.size() == 1);

    // 6. A track of another stick (#347): the other stick's picture when
    //    it names one, else the file's own embedded cover, as any import
    //    takes it; no cover where neither has one.
    {
        namespace audio = seabass::test_fixture::audio;
        // A 1x1 PNG, enough for a front cover TagLib finds.
        const std::string png = std::string(
            "\x89PNG\r\n\x1a\n"
            "\x00\x00\x00\x0d" "IHDR" "\x00\x00\x00\x01\x00\x00\x00\x01\x08\x06\x00\x00\x00" "\x1f\x15\xc4\x89"
            "\x00\x00\x00\x0a" "IDAT" "\x78\x9c\x63\x00\x01\x00\x00\x05\x00\x01" "\x0d\x0a\x2d\xb4"
            "\x00\x00\x00\x00" "IEND" "\xae\x42\x60\x82",
            67);
        const auto stickFile = [&](const std::string &name, bool embedded) {
            domain::ImportPlan one;
            one.entries.push_back(offer(computer, name, "Covered", "Contents/Stager/Covers/" + name));
            const fs::path file = pathFromUtf8(one.entries.back().offered.file.filePath);
            audio::writeFile(file, (embedded ? audio::id3Tag({audio::apicFrame(3, png)}) : audio::id3Tag({}))
                                       + audio::mp3Frames(8));
            one.entries.back().offered.file.fileSizeBytes = fs::file_size(file);
            return one;
        };
        int coverReads = 0;
        int pictureReads = 0;
        const auto coverOf = [&](const ImportTarget &where, const domain::ImportPlan &one) {
            const StagedImport staged = stageTrackImport(one, where, tags, probe, "2026-11-25", std::nullopt);
            assert(staged.changes.size() == 1 && staged.leftOut.empty());
            const auto import = std::dynamic_pointer_cast<ImportTrackChange>(staged.changes.front());
            assert(import);
            return import->withCover();
        };
        ImportTarget fromStick = target;
        std::string artwork;
        fromStick.stickSource = [&](const std::string &) {
            StickTrackSource source;
            source.artworkFile = artwork;
            return std::optional<StickTrackSource>(source);
        };
        fromStick.coverReader = [&](const std::string &) {
            ++coverReads;
            return std::optional<CoverPictures>();
        };
        fromStick.pictureReader = [&](const std::string &) {
            ++pictureReads;
            return std::optional<CoverPictures>();
        };
#ifdef SEABASS_HAVE_TAGLIB
        assert(coverOf(fromStick, stickFile("embedded.mp3", true)) && "no picture on the other stick: the file's own cover");
        assert(!coverOf(fromStick, stickFile("bare.mp3", false)) && "neither has a cover: none");
        ImportTarget noReader = fromStick;
        noReader.coverReader = nullptr;
        assert(!coverOf(noReader, stickFile("unread.mp3", true)) && "no reader for the file's cover: none");
#else
        std::cout << "case 6: built without TagLib, the file's own cover is not looked for\n";
#endif
        // The other stick's picture, for a file with none of its own: the
        // cover comes from the picture, not the file.
        artwork = "/PIONEER/Artwork/00001/a1.jpg";
        assert(coverOf(fromStick, stickFile("pictured.mp3", false)) && "the other stick's picture");
        assert(coverReads == 0 && pictureReads == 0 && "covers are read at the save, not when staged");
    }
    std::cout << "case 6 (a track of another stick: its picture, else the file's own cover) OK\n";

    // 7. The playlists of a folder (#461): three found playlists sharing
    //    tracks, one of them naming a track twice and one a track the
    //    stick has already. Each playlist made before the first import,
    //    its entries after the imports in its own order; one save, every
    //    playlist in order in all three libraries.
    {
        const testing::EngineChangeStick found = testing::makeEngineChangeStick(fixture, "track_import_staging_found");
        testing::levelImportCounter(found);
        ImportTarget there{pathToQString(found.root), found.pioneerPath(), found.enginePath(), AllThree};
        const auto onFound = [&](const std::string &destination) {
            return pathToUtf8((found.root / pathFromUtf8(destination)).make_preferred());
        };
        // A track on the stick in every library: imported by a save of its own.
        domain::ImportPlan first;
        first.entries.push_back(offer(computer, "kept0.mp3", "Kept", "Contents/Found/kept0.mp3"));
        const StagedImport keptStaged = stageTrackImport(first, there, tags, probe, "2026-12-27", std::nullopt);
        assert(keptStaged.changes.size() == 1);
        assert(testing::saveChanges(keptStaged.changes, found.pioneerPath(), found.enginePath()).error.isEmpty());

        domain::ImportPlan plan7;
        for (const char *name : {"x1", "x2", "x3"}) {
            plan7.entries.push_back(
                offer(computer, std::string(name) + ".mp3", name, std::string("Contents/Found/") + name + ".mp3"));
        }
        plan7.entries.push_back(offer(computer, "kept.mp3", "Kept", "Contents/Found/kept.mp3"));
        plan7.entries.back().verdict = domain::ImportVerdict::AlreadyOnStick;
        plan7.entries.back().existingPath = onFound("Contents/Found/kept0.mp3");
        const auto src = [&](const char *name) { return pathToUtf8(computer / name); };
        const auto newList = [](const std::string &name, std::vector<std::string> sources) {
            ImportPlaylist list;
            list.path = name;
            list.titles = {name};
            list.create = true;
            list.mustBeNew = true;
            list.sources = std::move(sources);
            return list;
        };
        const std::vector<ImportPlaylist> lists = {
            newList("Found A", {src("x2.mp3"), src("x1.mp3"), src("kept.mp3"), src("x1.mp3")}),
            newList("Found B", {src("x3.mp3"), src("x2.mp3")}),
            newList("Found C", {src("kept.mp3")}),
        };
        const OnStickLookup known = [&](const std::string &, const std::string &) {
            OnStickTrack track;
            track.listedIn = AllThree;
            track.title = QStringLiteral("Kept");
            return track;
        };
        const StagedImport staged7 =
            stageTrackImport(plan7, there, tags, probe, "2026-12-27", std::nullopt, known, lists);
        if (!staged7.refusal.empty()) {
            std::cerr << "case 7: " << staged7.refusal << "\n";
        }
        assert(staged7.refusal.empty() && staged7.staged.size() == 3 && staged7.entriesLeftOut.empty());
        assert(staged7.playlistsWritten == std::vector<std::string>({"Found A", "Found B", "Found C"}));
        // Each make directly before the first import among its members
        // (A: x2, B: x3), then A's three entries, B's two, C's make (no
        // import of its own) and its one entry.
        assert(staged7.changes.size() == 3 + 3 + 3 + 2 + 1);
        const auto kindsOf = [](const std::vector<std::shared_ptr<PendingChange>> &changes) {
            std::string kinds;
            for (const auto &change : changes) {
                kinds += std::dynamic_pointer_cast<CreatePlaylistChange>(change) ? 'C'
                         : std::dynamic_pointer_cast<ImportTrackChange>(change)  ? 'I'
                         : std::dynamic_pointer_cast<AddToPlaylistChange>(change) ? 'A'
                                                                                  : '?';
            }
            return kinds;
        };
        if (kindsOf(staged7.changes) != "ICICIAAAAACA") {
            std::cerr << "case 7: the save order is " << kindsOf(staged7.changes) << "\n";
            assert(false);
        }
        // The stick's track, in A and in C: one entry each, both said.
        assert(staged7.addedToPlaylist.size() == 2);
        std::cout << "case 7 (three found playlists: each made before its first import, entries after) OK\n";

        // 7k. Taken out by hand (#461 R2): the stick's track out of A only
        //     stays in C; x3 taken out of the import leaves B, x2 still in
        //     it. Each is said with the reason the person gave.
        {
            std::vector<ImportPlaylist> takenLists = lists;
            takenLists[0].takenOut.insert(src("kept.mp3"));
            takenLists[1].takenOut.insert(src("x3.mp3"));
            const StagedImport taken =
                stageTrackImport(plan7, there, tags, probe, "2026-12-27", std::nullopt, known, takenLists);
            assert(taken.refusal.empty());
            std::map<std::string, std::vector<std::string>> entriesOf;
            for (const auto &change : taken.changes) {
                if (const auto add = std::dynamic_pointer_cast<AddToPlaylistChange>(change)) {
                    entriesOf[add->playlist()].push_back(add->filePath());
                }
            }
            assert(entriesOf["Found A"].size() == 2 && entriesOf["Found B"].size() == 1 && entriesOf["Found C"].size() == 1);
            assert(entriesOf["Found C"].front() == onFound("Contents/Found/kept0.mp3"));
            assert(taken.entriesLeftOut.size() == 2);
            for (const EntryLeftOut &out : taken.entriesLeftOut) {
                assert(out.why == "you took it out of the import");
                assert((out.playlist == "Found A" && out.sourceFile == src("kept.mp3"))
                       || (out.playlist == "Found B" && out.sourceFile == src("x3.mp3")));
            }
        }
        std::cout << "case 7k (taken out by hand: out of that playlist only, said why) OK\n";

        // 7b. A cancel keeps whole units: whatever has landed, every
        //     playlist an entry that lands goes into lands too, every
        //     playlist that lands gets an entry, and an entry's import
        //     lands with it.
        const auto wholeAfterCancel = [&](const std::vector<std::shared_ptr<PendingChange>> &changes, const char *name) {
            for (size_t landed = 0; landed + 1 < changes.size(); ++landed) {
                QStringList keys;
                for (size_t i = 0; i <= landed; ++i) {
                    keys << changes[i]->unitKeys();
                }
                const std::vector<bool> lands = changesACancelLetsLand(keys, changes, landed + 1);
                const auto in = [&](size_t i) { return i <= landed || lands[i]; };
                std::set<std::string> made;
                std::set<std::string> filled;
                std::set<QString> importsIn;
                for (size_t i = 0; i < changes.size(); ++i) {
                    if (const auto create = std::dynamic_pointer_cast<CreatePlaylistChange>(changes[i]); create && in(i)) {
                        made.insert(create->playlistEdited().toStdString());
                    }
                    if (const auto import = std::dynamic_pointer_cast<ImportTrackChange>(changes[i]); import && in(i)) {
                        importsIn.insert(import->unitKeys().last());
                    }
                }
                for (size_t i = 0; i < changes.size(); ++i) {
                    const auto add = std::dynamic_pointer_cast<AddToPlaylistChange>(changes[i]);
                    if (!add || !in(i)) {
                        continue;
                    }
                    filled.insert(add->playlist());
                    if (made.count(add->playlist()) == 0) {
                        std::cerr << name << ": after change " << landed << " an entry of " << add->playlist()
                                  << " lands without its playlist\n";
                        assert(false);
                    }
                    const QStringList addKeys = add->unitKeys();
                    for (const auto &change : changes) {
                        const auto import = std::dynamic_pointer_cast<ImportTrackChange>(change);
                        if (import && addKeys.contains(import->unitKeys().last())
                            && importsIn.count(import->unitKeys().last()) == 0) {
                            std::cerr << name << ": after change " << landed << " an entry lands without its import\n";
                            assert(false);
                        }
                    }
                }
                for (const std::string &playlist : made) {
                    if (filled.count(playlist) == 0) {
                        std::cerr << name << ": after change " << landed << " " << playlist << " lands empty\n";
                        assert(false);
                    }
                }
            }
        };
        wholeAfterCancel(staged7.changes, "case 7b");
        std::cout << "case 7b (a cancel anywhere keeps whole units: no entry without its playlist or import, none left empty) OK\n";

        const SaveLoopResult saved7 = testing::saveChanges(staged7.changes, found.pioneerPath(), found.enginePath());
        if (!saved7.error.isEmpty()) {
            std::cerr << "case 7 save: " << saved7.error.toStdString() << "\n";
        }
        assert(saved7.error.isEmpty());
        const std::string x1 = onFound("Contents/Found/x1.mp3");
        const std::string x2 = onFound("Contents/Found/x2.mp3");
        const std::string x3 = onFound("Contents/Found/x3.mp3");
        const std::string kept = onFound("Contents/Found/kept0.mp3");
        const std::map<std::string, std::vector<std::string>> wanted = {
            {"Found A", {x2, x1, kept}}, {"Found B", {x3, x2}}, {"Found C", {kept}}};
        for (const auto &[name, order] : wanted) {
            if (playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(found.pioneer)), name) != order
                || playlistOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(found.pioneer)), name) != order
                || playlistOf(infrastructure::engine::LibdjinteropEngineReader(found.engineUtf8()), name) != order) {
                std::cerr << "case 7: " << name << " is not in order in every library\n";
                assert(false);
            }
        }
        // Copied once each, the stick's own track not at all.
        assert(!fs::exists(found.root / "Contents" / "Found" / "kept.mp3"));
        std::cout << "case 7c (one save: each found playlist in order in all three libraries, nothing copied twice) OK\n";

        // 7d. Undo Last Save takes it all back: the playlists, the rows,
        //     the copied files.
        assert(testing::undoSave(saved7, found.pioneerPath(), found.enginePath()).error.isEmpty());
        for (const auto &[name, order] : wanted) {
            const PlaylistWhereabouts gone = playlistWhereabouts(found.pioneerPath(), found.enginePath(), name);
            assert(gone.having.isEmpty());
        }
        assert(!fs::exists(pathFromUtf8(x1)) && !fs::exists(pathFromUtf8(x3)) && fs::exists(pathFromUtf8(kept)));
        std::cout << "case 7d (Undo Last Save: the found playlists and the copies gone) OK\n";

        // 7e. A playlist of a found playlist's name made on the stick
        //     after the look: the staging refuses it, and a save staged
        //     before it checks again under its own lock and writes nothing.
        const StagedImport before = stageTrackImport(plan7, there, tags, probe, "2026-12-27", std::nullopt, known,
                                                     {newList("Made Since", {src("x1.mp3")})});
        assert(before.refusal.empty() && !before.changes.empty());
        auto since = std::make_shared<CreatePlaylistChange>(found.pioneerPath(), found.enginePath(), "Made Since",
                                                            QStringList{QStringLiteral("engine")});
        assert(testing::saveChanges({since}, found.pioneerPath(), found.enginePath()).error.isEmpty());
        const StagedImport after = stageTrackImport(plan7, there, tags, probe, "2026-12-27", std::nullopt, known,
                                                    {newList("Made Since", {src("x1.mp3")})});
        assert(after.changes.empty() && after.refusal.find("on the stick now") != std::string::npos);
        const SaveLoopResult late = testing::saveChanges(before.changes, found.pioneerPath(), found.enginePath());
        // Refused before the undo copy, the batch still waiting: the text
        // names the playlist and says what to do.
        if (late.error.indexOf(QStringLiteral("\"Made Since\" is on the stick now")) < 0
            || late.error.indexOf(QStringLiteral("Press Discard import, then drop the folder again")) < 0) {
            std::cerr << "case 7e: the save did not check the name again: \"" << late.error.toStdString() << "\"\n";
            assert(false);
        }
        // Nothing of that save on the stick, its import included.
        assert(!fs::exists(pathFromUtf8(x1)) && late.backups.empty() && late.appliedIds.isEmpty());
        for (const auto &row : infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(found.pioneer)).readAll()) {
            assert(row.filePath != x1);
        }
        for (const auto &row : infrastructure::engine::LibdjinteropEngineReader(found.engineUtf8()).readAll()) {
            assert(row.filePath != x1);
        }
        const PlaylistWhereabouts madeSince = playlistWhereabouts(found.pioneerPath(), found.enginePath(), "Made Since");
        assert(madeSince.having == QStringList{QStringLiteral("engine")} && "the save made it nowhere else");
        std::cout << "case 7e (a clash made since the look: refused when staged, and by the save under its lock) OK\n";

        // 7f. Added to the stick's own playlist (the clash answered "Add
        //     the missing tracks"), which one library lacks: made there,
        //     and the tracks it holds already not added twice.
        auto engineHas = std::make_shared<CreatePlaylistChange>(found.pioneerPath(), found.enginePath(), "Theirs",
                                                                QStringList{QStringLiteral("engine")});
        assert(testing::saveChanges({engineHas}, found.pioneerPath(), found.enginePath()).error.isEmpty());
        ImportPlaylist theirs;
        theirs.path = "Theirs";
        theirs.titles = {"Theirs"};
        theirs.createWhereMissing = true;
        theirs.sources = std::vector<std::string>{src("x1.mp3"), src("x2.mp3")};
        const StagedImport added = stageTrackImport(plan7, there, tags, probe, "2026-12-27", std::nullopt, known, {theirs});
        assert(added.refusal.empty() && added.playlistsWritten == std::vector<std::string>{"Theirs"});
        const SaveLoopResult savedAdded = testing::saveChanges(added.changes, found.pioneerPath(), found.enginePath());
        assert(savedAdded.error.isEmpty());
        const std::vector<std::string> both = {x1, x2};
        assert(playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(found.pioneer)), "Theirs") == both);
        assert(playlistOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(found.pioneer)), "Theirs") == both);
        assert(playlistOf(infrastructure::engine::LibdjinteropEngineReader(found.engineUtf8()), "Theirs") == both);
        std::cout << "case 7f (the missing tracks added to the stick's playlist, made where a library lacked it) OK\n";

        // 7l. Names that look the same (#512). The stick's "Café Since",
        //     made after the look with its accent stored decomposed, is
        //     the found playlist's "Café Since": refused when staged, and
        //     by a save staged before it. "theirs" beside the stick's
        //     "Theirs" is made, and the staging says so.
        {
            const std::string composed = "Caf\u00e9 Since";
            const StagedImport early = stageTrackImport(plan7, there, tags, probe, "2026-12-27", std::nullopt, known,
                                                        {newList(composed, {src("kept.mp3")})});
            if (!early.refusal.empty() || early.changes.empty()) {
                std::cerr << "case 7l: staged before the stick's one was made: " << early.refusal << "\n";
                assert(false);
            }
            auto decomposed = std::make_shared<CreatePlaylistChange>(found.pioneerPath(), found.enginePath(),
                                                                     "Cafe\u0301 Since", QStringList{QStringLiteral("engine")});
            const SaveLoopResult madeDecomposed = testing::saveChanges({decomposed}, found.pioneerPath(), found.enginePath());
            assert(madeDecomposed.error.isEmpty());
            const StagedImport accent = stageTrackImport(plan7, there, tags, probe, "2026-12-27", std::nullopt, known,
                                                         {newList(composed, {src("kept.mp3")})});
            std::cerr << "  7l accent: " << accent.refusal << "\n";
            assert(accent.changes.empty() && accent.refusal.find("accents stored another way") != std::string::npos
                   && "the same name, its accent stored another way, is the stick's");
            const SaveLoopResult lateAccent = testing::saveChanges(early.changes, found.pioneerPath(), found.enginePath());
            std::cerr << "  7l accent at Save: " << lateAccent.error.toStdString() << "\n";
            assert(lateAccent.error.indexOf(QStringLiteral("is on the stick now")) >= 0 && lateAccent.appliedIds.isEmpty()
                   && "the save checks the name again, accents stored either way");
            assert(testing::undoSave(madeDecomposed, found.pioneerPath(), found.enginePath()).error.isEmpty());

            const StagedImport capitals = stageTrackImport(plan7, there, tags, probe, "2026-12-27", std::nullopt, known,
                                                           {newList("theirs", {src("kept.mp3")})});
            std::cerr << "  7l capitals: " << capitals.refusal << " | " << capitals.note << "\n";
            assert(capitals.refusal.empty() && capitals.playlistsWritten == std::vector<std::string>{"theirs"});
            assert(capitals.note.find("\"Theirs\"") != std::string::npos
                   && capitals.note.find("only the capitals differ") != std::string::npos
                   && "a found playlist differing only in capitals is made, and said");
        }
        std::cout << "case 7l (names that look the same: an accent stored another way is the stick's name, capitals said) OK\n";

        // 7m. One playlist the stick spells two ways (#512 M1): "Café M"
        //     stored composed in rekordbox and OneLibrary, decomposed in
        //     Engine. Its missing tracks go into each library's own, under
        //     that library's spelling, and no second one is made anywhere.
        //     With both spellings in one library, which one is meant is not
        //     known: refused, and said.
        {
            const std::string nfc = "Caf\u00e9 M";
            const std::string nfd = "Cafe\u0301 M";
            const SaveLoopResult madeTwoWays = testing::saveChanges(
                {std::make_shared<CreatePlaylistChange>(found.pioneerPath(), found.enginePath(), nfc,
                                                        QStringList{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")}),
                 std::make_shared<CreatePlaylistChange>(found.pioneerPath(), found.enginePath(), nfd,
                                                        QStringList{QStringLiteral("engine")})},
                found.pioneerPath(), found.enginePath());
            assert(madeTwoWays.error.isEmpty());
            ImportPlaylist into;
            into.path = nfc;
            into.titles = {nfc};
            into.createWhereMissing = true;
            into.sources = std::vector<std::string>{src("kept.mp3")};
            const StagedImport added = stageTrackImport(plan7, there, tags, probe, "2026-12-27", std::nullopt, known, {into});
            std::cerr << "  7m one playlist: " << added.refusal << "\n";
            assert(added.refusal.empty() && !added.changes.empty());
            // One entry for the track, every library in it (#512 S3).
            const auto entries = std::count_if(added.changes.begin(), added.changes.end(), [](const auto &change) {
                return std::dynamic_pointer_cast<AddToPlaylistChange>(change) != nullptr;
            });
            std::cerr << "  7m entries for the one track: " << entries << "\n";
            const bool oneEntry = entries == 1;  // said with the single drop's below, then asserted
            const SaveLoopResult savedM = testing::saveChanges(added.changes, found.pioneerPath(), found.enginePath());
            assert(savedM.error.isEmpty());
            const PlaylistWhereabouts composedOn = playlistWhereaboutsByTitles(found.pioneerPath(), found.enginePath(), {nfc});
            const PlaylistWhereabouts decomposedOn = playlistWhereaboutsByTitles(found.pioneerPath(), found.enginePath(), {nfd});
            std::cerr << "  7m composed in " << composedOn.having.join(QStringLiteral(", ")).toStdString()
                      << "; decomposed in " << decomposedOn.having.join(QStringLiteral(", ")).toStdString() << "\n";
            assert(composedOn.having == (QStringList{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")})
                   && decomposedOn.having == QStringList{QStringLiteral("engine")}
                   && "one playlist in each library, under its own spelling: no second one made");
            const std::vector<std::string> keptOnly = {onFound("Contents/Found/kept0.mp3")};
            assert(playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(found.pioneer)), nfc) == keptOnly);
            assert(playlistOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(found.pioneer)), nfc) == keptOnly);
            assert(playlistOf(infrastructure::engine::LibdjinteropEngineReader(found.engineUtf8()), nfd) == keptOnly);
            assert(testing::undoSave(savedM, found.pioneerPath(), found.enginePath()).error.isEmpty());

            // A single drop has no way to say which library's spelling is
            // meant: refused, said as it is (N6).
            ImportPlaylist dropped = into;
            dropped.titles = {};
            const StagedImport single = stageTrackImport(plan7, there, tags, probe, "2026-12-27", dropped, known, {});
            std::cerr << "  7m single drop: " << single.refusal << "\n";
            const bool saidAsItIs = single.changes.empty()
                                    && single.refusal.find("stored another way in Engine DJ than here") != std::string::npos;
            if (!oneEntry || !saidAsItIs) {
                std::cerr << "case 7m FAILED:" << (oneEntry ? "" : " one entry a track, whatever each library spells;")
                          << (saidAsItIs ? "" : " the single drop's refusal said as it is") << "\n";
            }
            assert(oneEntry && saidAsItIs);

            const SaveLoopResult secondSpelling = testing::saveChanges(
                {std::make_shared<CreatePlaylistChange>(found.pioneerPath(), found.enginePath(), nfd,
                                                        QStringList{QStringLiteral("rekordbox")})},
                found.pioneerPath(), found.enginePath());
            assert(secondSpelling.error.isEmpty());
            const StagedImport twoWays = stageTrackImport(plan7, there, tags, probe, "2026-12-27", std::nullopt, known, {into});
            std::cerr << "  7m two in rekordbox: " << twoWays.refusal << "\n";
            assert(twoWays.changes.empty() && twoWays.refusal.find("more than one way") != std::string::npos
                   && "both spellings in one library: refused");
            assert(testing::undoSave(secondSpelling, found.pioneerPath(), found.enginePath()).error.isEmpty());
            assert(testing::undoSave(madeTwoWays, found.pioneerPath(), found.enginePath()).error.isEmpty());
        }
        std::cout << "case 7m (one playlist spelled two ways over the libraries: each its own; two in one library refused) OK\n";

        // 7g. A track the folder holds twice (OfferedTwice): the playlist
        //     naming the second copy gets the first copy's import, and one
        //     naming a second copy of a track the stick has gets that file.
        {
            domain::ImportPlan twice;
            twice.entries.push_back(offer(computer, "t1.mp3", "T1", "Contents/Found/t1.mp3"));
            twice.entries.push_back(offer(computer / "again", "t1.mp3", "T1", "Contents/Found/t1 (2).mp3"));
            twice.entries.back().verdict = domain::ImportVerdict::OfferedTwice;
            twice.entries.back().existingPath = src("t1.mp3");
            twice.entries.push_back(offer(computer, "kept.mp3", "Kept", "Contents/Found/kept.mp3"));
            twice.entries.back().verdict = domain::ImportVerdict::AlreadyOnStick;
            twice.entries.back().existingPath = kept;
            twice.entries.push_back(offer(computer / "again", "kept.mp3", "Kept", "Contents/Found/kept (2).mp3"));
            twice.entries.back().verdict = domain::ImportVerdict::OfferedTwice;
            twice.entries.back().existingPath = src("kept.mp3");
            const std::string againT1 = pathToUtf8(computer / "again" / "t1.mp3");
            const std::string againKept = pathToUtf8(computer / "again" / "kept.mp3");
            const StagedImport staged = stageTrackImport(twice, there, tags, probe, "2026-12-27", std::nullopt, known,
                                                         {newList("Second Copies", {againT1, againKept})});
            if (!staged.refusal.empty() || !staged.entriesLeftOut.empty()) {
                std::cerr << "case 7g: " << staged.refusal
                          << (staged.entriesLeftOut.empty() ? "" : staged.entriesLeftOut.front().why) << "\n";
                assert(false);
            }
            const SaveLoopResult saved = testing::saveChanges(staged.changes, found.pioneerPath(), found.enginePath());
            assert(saved.error.isEmpty());
            const std::vector<std::string> order = {onFound("Contents/Found/t1.mp3"), kept};
            assert(playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(found.pioneer)), "Second Copies") == order);
            assert(playlistOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(found.pioneer)), "Second Copies") == order);
            assert(playlistOf(infrastructure::engine::LibdjinteropEngineReader(found.engineUtf8()), "Second Copies") == order);
        }
        std::cout << "case 7g (a track offered twice: the playlist naming its second copy gets the first one's) OK\n";

        // 7h. "Add the missing tracks" to a playlist that holds a track of
        //     the stick's in one library only: it goes in where the
        //     playlist lacks it, so every library ends alike. A playlist
        //     none of whose entries can go in is not made, said with why.
        {
            auto engineOnly = std::make_shared<CreatePlaylistChange>(found.pioneerPath(), found.enginePath(), "Partly",
                                                                     QStringList{QStringLiteral("engine")});
            auto keptInEngine = std::make_shared<AddToPlaylistChange>(found.pioneerPath(), found.enginePath(), "Partly",
                                                                      kept, QStringLiteral("Kept"),
                                                                      QStringList{QStringLiteral("engine")});
            assert(testing::saveChanges({engineOnly, keptInEngine}, found.pioneerPath(), found.enginePath()).error.isEmpty());
            domain::ImportPlan partly;
            partly.entries.push_back(offer(computer, "kept.mp3", "Kept", "Contents/Found/kept.mp3"));
            partly.entries.back().verdict = domain::ImportVerdict::AlreadyOnStick;
            partly.entries.back().existingPath = kept;
            partly.entries.push_back(offer(computer, "maybe.mp3", "Maybe", "Contents/Found/maybe.mp3"));
            partly.entries.back().verdict = domain::ImportVerdict::PossibleDuplicate;
            partly.entries.back().existingPath = kept;
            const OnStickLookup inEngine = [&](const std::string &, const std::string &playlist) {
                OnStickTrack track;
                track.listedIn = AllThree;
                track.title = QStringLiteral("Kept");
                if (playlist == "Partly") {
                    track.inPlaylist = QStringList{QStringLiteral("engine")};
                }
                return track;
            };
            ImportPlaylist addMissing;
            addMissing.path = "Partly";
            addMissing.titles = {"Partly"};
            addMissing.createWhereMissing = true;
            addMissing.sources = std::vector<std::string>{src("kept.mp3")};
            const StagedImport staged = stageTrackImport(partly, there, tags, probe, "2026-12-27", std::nullopt, inEngine,
                                                         {addMissing, newList("Only Maybe", {src("maybe.mp3")})});
            assert(staged.refusal.empty());
            assert(staged.entriesLeftOut.size() == 1 && staged.entriesLeftOut.front().playlist == "Only Maybe"
                   && staged.entriesLeftOut.front().why.find("possible duplicates") != std::string::npos);
            assert(staged.playlistsNotMade.size() == 1 && staged.playlistsNotMade.front().playlist == "Only Maybe"
                   && !staged.playlistsNotMade.front().why.empty());
            assert(staged.addedToPlaylist == std::vector<std::string>{src("kept.mp3")});
            assert(testing::saveChanges(staged.changes, found.pioneerPath(), found.enginePath()).error.isEmpty());
            const std::vector<std::string> keptOnly = {kept};
            assert(playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(found.pioneer)), "Partly") == keptOnly);
            assert(playlistOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(found.pioneer)), "Partly") == keptOnly);
            assert(playlistOf(infrastructure::engine::LibdjinteropEngineReader(found.engineUtf8()), "Partly") == keptOnly);
            assert(playlistWhereabouts(found.pioneerPath(), found.enginePath(), "Only Maybe").having.isEmpty());

            // 7i. Imported all the same later (the possible duplicate made an
            //     Import), it goes in at its place in the file's order.
            domain::ImportPlan anyway;
            anyway.entries.push_back(offer(computer, "z1.mp3", "Z1", "Contents/Found/z1.mp3"));
            anyway.entries.push_back(offer(computer, "maybe.mp3", "Maybe", "Contents/Found/maybe.mp3"));
            anyway.entries.push_back(offer(computer, "z2.mp3", "Z2", "Contents/Found/z2.mp3"));
            const StagedImport taken = stageTrackImport(anyway, there, tags, probe, "2026-12-27", std::nullopt, known,
                                                        {newList("Maybe Too", {src("z1.mp3"), src("maybe.mp3"), src("z2.mp3")})});
            assert(taken.refusal.empty() && taken.entriesLeftOut.empty());
            assert(testing::saveChanges(taken.changes, found.pioneerPath(), found.enginePath()).error.isEmpty());
            const std::vector<std::string> inOrder = {onFound("Contents/Found/z1.mp3"), onFound("Contents/Found/maybe.mp3"),
                                                      onFound("Contents/Found/z2.mp3")};
            assert(playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(found.pioneer)), "Maybe Too") == inOrder);
            assert(playlistOf(infrastructure::engine::LibdjinteropEngineReader(found.engineUtf8()), "Maybe Too") == inOrder);
        }
        std::cout << "case 7h (the missing entry added where a library lacks it; a playlist with nothing to take not made) OK\n";
        std::cout << "case 7i (a possible duplicate imported all the same goes in at its place) OK\n";
        fs::remove_all(found.root);
    }

    // 7j. Cancel pressed during a real save, after its first import: the
    //     playlist that import is in lands whole with its other track, the
    //     next playlist not at all, in every library.
    {
        const testing::EngineChangeStick cut = testing::makeEngineChangeStick(fixture, "track_import_staging_cancel");
        testing::levelImportCounter(cut);
        ImportTarget there{pathToQString(cut.root), cut.pioneerPath(), cut.enginePath(), AllThree};
        const auto onCut = [&](const std::string &destination) {
            return pathToUtf8((cut.root / pathFromUtf8(destination)).make_preferred());
        };
        domain::ImportPlan plan;
        for (const char *name : {"c1", "c2", "c3"}) {
            plan.entries.push_back(offer(computer, std::string(name) + ".mp3", name, std::string("Contents/Cut/") + name + ".mp3"));
        }
        const auto src = [&](const char *name) { return pathToUtf8(computer / name); };
        const auto newList = [](const std::string &name, std::vector<std::string> sources) {
            ImportPlaylist list;
            list.path = name;
            list.titles = {name};
            list.create = true;
            list.mustBeNew = true;
            list.sources = std::move(sources);
            return list;
        };
        const StagedImport staged = stageTrackImport(plan, there, tags, probe, "2026-12-27", std::nullopt, {},
                                                     {newList("Cut P", {src("c1.mp3"), src("c2.mp3")}),
                                                      newList("Cut Q", {src("c3.mp3")})});
        assert(staged.refusal.empty());
        // Cancel pressed as the first import has landed.
        application::CancellationToken token;
        class PressCancel : public PendingChange
        {
        public:
            explicit PressCancel(application::CancellationToken token) : m_token(std::move(token)) {}
            QString id() const override { return QStringLiteral("test:press-cancel"); }
            QString description() const override { return QStringLiteral("Cancel pressed"); }
            QString unit() const override { return QStringLiteral("presses"); }
            QStringList formatsTouched() const override { return {}; }
            ChangeOutcome apply(SaveContext &) override
            {
                m_token.cancel();
                return ChangeOutcome::success();
            }

        private:
            application::CancellationToken m_token;
        };
        std::vector<std::shared_ptr<PendingChange>> changes = staged.changes;
        const auto firstImport = std::find_if(changes.begin(), changes.end(), [](const auto &change) {
            return std::dynamic_pointer_cast<ImportTrackChange>(change) != nullptr;
        });
        assert(firstImport != changes.end());
        changes.insert(firstImport + 1, std::make_shared<PressCancel>(token));
        // The context has the stick's log open, and Windows deletes no open file.
        const SaveLoopResult saved = [&] {
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, cut.pioneerPath(), cut.enginePath());
            return runSaveLoop(changes, ctx);
        }();
        if (!saved.error.isEmpty() || !saved.cancelled) {
            std::cerr << "case 7j: cancelled " << saved.cancelled << ", error " << saved.error.toStdString() << "\n";
            assert(false);
        }
        const std::vector<std::string> whole = {onCut("Contents/Cut/c1.mp3"), onCut("Contents/Cut/c2.mp3")};
        assert(playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(cut.pioneer)), "Cut P") == whole);
        assert(playlistOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(cut.pioneer)), "Cut P") == whole);
        assert(playlistOf(infrastructure::engine::LibdjinteropEngineReader(cut.engineUtf8()), "Cut P") == whole);
        assert(playlistWhereabouts(cut.pioneerPath(), cut.enginePath(), "Cut Q").having.isEmpty());
        assert(!fs::exists(pathFromUtf8(onCut("Contents/Cut/c3.mp3"))));
        for (const auto &row : infrastructure::engine::LibdjinteropEngineReader(cut.engineUtf8()).readAll()) {
            assert(row.filePath != onCut("Contents/Cut/c3.mp3"));
        }
        for (const auto &row : infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(cut.pioneer)).readAll()) {
            assert(row.filePath != onCut("Contents/Cut/c3.mp3"));
        }
        fs::remove_all(cut.root);
        std::cout << "case 7j (Cancel in a real save after the first import: its playlist whole, the next not at all) OK\n";
    }

    // 8. A very long title, artist or album among ordinary tracks (#507):
    //    the save of the others goes through; a long one is left out
    //    with its reason, or goes in with its text in every library.
    {
        const testing::EngineChangeStick longStick = testing::makeEngineChangeStick(fixture, "track_import_staging_long");
        testing::levelImportCounter(longStick);
        ImportTarget there{pathToQString(longStick.root), longStick.pioneerPath(), longStick.enginePath(), AllThree};
        domain::ImportPlan longPlan;
        longPlan.entries.push_back(offer(computer, "plain1.mp3", "Plain One", "Contents/Long/plain1.mp3"));
        longPlan.entries.push_back(offer(computer, "longtitle.mp3", "", "Contents/Long/longtitle.mp3"));
        files[longPlan.entries.back().offered.file.filePath].tags.title = std::string(6000, 't');
        longPlan.entries.push_back(offer(computer, "longartist.mp3", "Long Artist", "Contents/Long/longartist.mp3"));
        files[longPlan.entries.back().offered.file.filePath].tags.artist = std::string(6000, 'a');
        longPlan.entries.push_back(offer(computer, "longalbum.mp3", "Long Album", "Contents/Long/longalbum.mp3"));
        files[longPlan.entries.back().offered.file.filePath].tags.album = std::string(6000, 'b');
        longPlan.entries.push_back(offer(computer, "plain2.mp3", "Plain Two", "Contents/Long/plain2.mp3"));
        const StagedImport longStaged = stageTrackImport(longPlan, there, tags, probe, "2026-12-27", std::nullopt);
        assert(longStaged.refusal.empty());
        for (const LeftOut &left : longStaged.leftOut) {
            assert(!left.why.empty());
            std::cout << "case 8: left out " << left.sourceFile << ": " << left.why << "\n";
        }
        const SaveLoopResult savedLong =
            testing::saveChanges(longStaged.changes, longStick.pioneerPath(), longStick.enginePath());
        if (!savedLong.error.isEmpty()) {
            std::cerr << "case 8: the save of the batch failed: " << savedLong.error.toStdString() << "\n";
            assert(false);
        }
        for (const char *plain : {"plain1.mp3", "plain2.mp3"}) {
            assert(fs::exists(longStick.root / "Contents" / "Long" / plain));
        }
        const auto rows = infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(longStick.pioneer)).readAll();
        for (const std::string &source : longStaged.staged) {
            const std::string name = pathToUtf8(pathFromUtf8(source).filename());
            const std::string onLong = pathToUtf8((longStick.root / "Contents" / "Long" / name).make_preferred());
            const bool listed = std::any_of(rows.begin(), rows.end(), [&](const auto &row) { return row.filePath == onLong; });
            if (!listed) {
                std::cerr << "case 8: " << name << " was staged but has no rekordbox row\n";
                assert(false);
            }
        }
        fs::remove_all(longStick.root);
        std::cout << "case 8 (a very long title, artist or album: the batch is saved, " << longStaged.staged.size()
                  << " staged, " << longStaged.leftOut.size() << " left out with a reason) OK\n";
    }

    // 9. The save of found playlists going wrong (#461 S5), on a stick of
    //    its own: two playlists, Nine A (n1, n2) and Nine B (n3).
    {
        const testing::EngineChangeStick nine = testing::makeEngineChangeStick(fixture, "track_import_staging_nine");
        testing::levelImportCounter(nine);
        ImportTarget there{pathToQString(nine.root), nine.pioneerPath(), nine.enginePath(), AllThree};
        const auto onNine = [&](const std::string &destination) {
            return pathToUtf8((nine.root / pathFromUtf8(destination)).make_preferred());
        };
        const auto src = [&](const char *name) { return pathToUtf8(computer / name); };
        domain::ImportPlan plan9;
        for (const char *name : {"n1", "n2", "n3"}) {
            plan9.entries.push_back(
                offer(computer, std::string(name) + ".mp3", name, std::string("Contents/Nine/") + name + ".mp3"));
        }
        // n1 again under another name: the same file (OfferedTwice).
        plan9.entries.push_back(offer(computer, "n1 again.mp3", "n1", "Contents/Nine/n1 again.mp3"));
        plan9.entries.back().verdict = domain::ImportVerdict::OfferedTwice;
        plan9.entries.back().existingPath = src("n1.mp3");
        const auto newList = [](const std::string &name, std::vector<std::string> sources) {
            ImportPlaylist list;
            list.path = name;
            list.titles = {name};
            list.create = true;
            list.mustBeNew = true;
            list.sources = std::move(sources);
            return list;
        };
        const std::vector<ImportPlaylist> lists = {newList("Nine A", {src("n1.mp3"), src("n2.mp3"), src("n1 again.mp3")}),
                                                   newList("Nine B", {src("n3.mp3")})};
        const auto stage = [&] {
            const StagedImport staged =
                stageTrackImport(plan9, there, tags, probe, "2026-12-27", std::nullopt, nullptr, lists);
            assert(staged.refusal.empty() && staged.staged.size() == 3);
            return staged;
        };
        const auto stickUntouched = [&](const char *name) {
            for (const char *file : {"Contents/Nine/n1.mp3", "Contents/Nine/n2.mp3", "Contents/Nine/n3.mp3"}) {
                if (fs::exists(pathFromUtf8(onNine(file)))) {
                    std::cerr << name << ": " << file << " is on the stick\n";
                    assert(false);
                }
            }
            for (const char *list : {"Nine A", "Nine B"}) {
                if (!playlistWhereabouts(nine.pioneerPath(), nine.enginePath(), list).having.isEmpty()) {
                    std::cerr << name << ": " << list << " is on the stick\n";
                    assert(false);
                }
            }
        };

        // 9a. Two entries that are one file: the copy's entry is said, the
        //     track goes in once.
        const StagedImport staged9 = stage();
        assert(staged9.entriesLeftOut.size() == 1);
        assert(staged9.entriesLeftOut.front().playlist == "Nine A"
               && staged9.entriesLeftOut.front().sourceFile == src("n1 again.mp3")
               && staged9.entriesLeftOut.front().why == "the playlist names this track twice; it goes in once");
        std::cout << "case 9a (two entries that are one file: in once, the second said) OK\n";

        // 9b. A clash in the second of the two playlists, made since the
        //     look: the save writes nothing, not even the first playlist.
        {
            auto since = std::make_shared<CreatePlaylistChange>(nine.pioneerPath(), nine.enginePath(), "Nine B",
                                                                QStringList{QStringLiteral("engine")});
            assert(testing::saveChanges({since}, nine.pioneerPath(), nine.enginePath()).error.isEmpty());
            const SaveLoopResult late = testing::saveChanges(staged9.changes, nine.pioneerPath(), nine.enginePath());
            assert(late.error.indexOf(QStringLiteral("\"Nine B\" is on the stick now")) >= 0);
            assert(late.appliedIds.isEmpty() && late.backups.empty());
            assert(!fs::exists(pathFromUtf8(onNine("Contents/Nine/n1.mp3"))));
            assert(playlistWhereabouts(nine.pioneerPath(), nine.enginePath(), "Nine A").having.isEmpty());
            auto away = std::make_shared<DeletePlaylistChange>(nine.pioneerPath(), nine.enginePath(), "Nine B",
                                                               QStringList{QStringLiteral("engine")});
            assert(testing::saveChanges({away}, nine.pioneerPath(), nine.enginePath()).error.isEmpty());
            stickUntouched("case 9b");
        }
        std::cout << "case 9b (a clash in the second playlist: nothing written, the first not either) OK\n";

        // 9c. A library that cannot be read at Save: nothing written, the
        //     person told to check the stick and press Save again, and the
        //     same changes saved once it reads again.
        {
            const fs::path pdb = nine.pioneer / "rekordbox" / "export.pdb";
            const fs::path aside = nine.root / "export.pdb.aside";
            fs::rename(pdb, aside);
            fs::create_directories(pdb);  // a folder in its place: not read
            const SaveLoopResult unread = testing::saveChanges(staged9.changes, nine.pioneerPath(), nine.enginePath());
            fs::remove(pdb);
            fs::rename(aside, pdb);
            if (unread.error.indexOf(QStringLiteral("Check that the stick is connected, then press Save again. Your "
                                                    "import still waits.")) < 0
                || unread.error.indexOf(QStringLiteral("drop the folder")) >= 0) {
                std::cerr << "case 9c: \"" << unread.error.toStdString() << "\"\n";
                assert(false);
            }
            assert(unread.appliedIds.isEmpty() && unread.backups.empty());
            stickUntouched("case 9c");
        }
        std::cout << "case 9c (a library unread at Save: nothing written, Save again said) OK\n";

        // 9d. A save that fails halfway, after Nine A's import, goes back
        //     whole; saved again it lands, and Undo Last Save takes all of
        //     it off.
        {
            class FailHere : public PendingChange
            {
            public:
                QString id() const override { return QStringLiteral("test:fail-here"); }
                QString description() const override { return QStringLiteral("Fails"); }
                QString unit() const override { return QStringLiteral("failures"); }
                QStringList formatsTouched() const override { return {}; }
                ChangeOutcome apply(SaveContext &) override
                {
                    return ChangeOutcome::failure(QStringLiteral("The stick went away."));
                }
            };
            std::vector<std::shared_ptr<PendingChange>> changes = staged9.changes;
            const auto firstImport = std::find_if(changes.begin(), changes.end(), [](const auto &change) {
                return std::dynamic_pointer_cast<ImportTrackChange>(change) != nullptr;
            });
            changes.insert(firstImport + 1, std::make_shared<FailHere>());
            const SaveLoopResult failed = testing::saveChanges(changes, nine.pioneerPath(), nine.enginePath());
            if (!failed.rolledBack || failed.error.isEmpty()) {
                std::cerr << "case 9d: rolled back " << failed.rolledBack << ", error \"" << failed.error.toStdString()
                          << "\"\n";
                assert(false);
            }
            stickUntouched("case 9d, failed");
            const SaveLoopResult saved = testing::saveChanges(staged9.changes, nine.pioneerPath(), nine.enginePath());
            assert(saved.error.isEmpty() && !saved.cancelled);
            const std::vector<std::string> a = {onNine("Contents/Nine/n1.mp3"), onNine("Contents/Nine/n2.mp3")};
            assert(playlistOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(nine.pioneer)), "Nine A") == a);
            assert(playlistOf(infrastructure::engine::LibdjinteropEngineReader(nine.engineUtf8()), "Nine A") == a);
            const SaveLoopResult undone = testing::undoSave(saved, nine.pioneerPath(), nine.enginePath());
            if (!undone.error.isEmpty()) {
                std::cerr << "case 9d: undo: " << undone.error.toStdString() << "\n";
                assert(false);
            }
            for (const auto &row : infrastructure::engine::LibdjinteropEngineReader(nine.engineUtf8()).readAll()) {
                assert(row.filePath != a[0] && row.filePath != a[1]);
            }
            for (const char *list : {"Nine A", "Nine B"}) {
                assert(playlistWhereabouts(nine.pioneerPath(), nine.enginePath(), list).having.isEmpty());
            }
        }
        std::cout << "case 9d (a save failing halfway goes back whole; saved again, Undo takes it off) OK\n";

        // 9e. The playlist deleted on the stick between the staging and the
        //     save: the add says so in the save's summary, not only the log.
        {
            const StagedImport again = stage();
            std::vector<std::shared_ptr<PendingChange>> withoutMake;
            for (const auto &change : again.changes) {
                const auto make = std::dynamic_pointer_cast<CreatePlaylistChange>(change);
                if (!(make && make->playlistEdited() == QLatin1String("Nine B"))) {
                    withoutMake.push_back(change);
                }
            }
            const SaveLoopResult saved = testing::saveChanges(withoutMake, nine.pioneerPath(), nine.enginePath());
            assert(saved.error.isEmpty());
            const QString notes = saved.notes.join(QLatin1Char('\n'));
            if (notes.indexOf(QStringLiteral("\"n3, Stager\" was not added to \"Nine B\" in")) < 0
                || notes.indexOf(QStringLiteral("that playlist is no longer on the stick")) < 0) {
                std::cerr << "case 9e: notes \"" << notes.toStdString() << "\"\n";
                assert(false);
            }
        }
        std::cout << "case 9e (the playlist gone by the save: said in its summary) OK\n";

        // 9f. A playlist export.pdb cannot take refuses the import with the
        //     next step: untick it, or rename its file.
        {
            // A name longer than an export.pdb row can hold.
            const std::string tooLong(5000, 'L');
            ImportPlaylist twice;
            twice.path = tooLong;
            twice.titles = {tooLong};
            twice.create = true;
            twice.sources = std::vector<std::string>{src("n1.mp3")};
            const StagedImport refused =
                stageTrackImport(plan9, there, tags, probe, "2026-12-27", std::nullopt, nullptr, {twice});
            if (refused.refusal.find("Untick it, or rename its playlist file, then import the folder again.")
                == std::string::npos) {
                std::cerr << "case 9f: \"" << refused.refusal << "\"\n";
                assert(false);
            }
        }
        std::cout << "case 9f (a playlist export.pdb cannot take: the refusal says what to do) OK\n";
        fs::remove_all(nine.root);
    }

    std::cout << "track_import_staging_test: all cases passed\n";
    return 0;
}
