// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Usage:
//   analysis_folder_move_test <tests/fixtures/anonymized_library>
//
// #551: a track's analysis files moved to the folder its path gives, where
// a player looks for them. The fixture's paths were changed after
// rekordbox analysed its tracks, so its rows name files in folders other
// paths give: what a relinked track, or a track an older Seabass wrote,
// has on a stick.
//
// ANALYSIS_FOLDER_CASE=<n> runs that case alone.

#include <QString>
#include <QStringList>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "application/path_key.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/analysis_folder_move.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/fix_analysis_folder_change.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/changes/remove_junk_cue_change.hpp"
#include "gui/edit/changes/repair_issue_change.hpp"
#include "domain/library_consistency.hpp"
#include "gui/qt_path.hpp"
#include "gui/undo_tracking.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_builder.hpp"
#include "infrastructure/rekordbox/anlz_byte_source.hpp"
#include "infrastructure/rekordbox/anlz_cue_codec.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/anlz_legacy_cue_codec.hpp"
#include "infrastructure/rekordbox/big_endian.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "infrastructure/rekordbox/anlz_path_index.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/unreadable_for_testing.hpp"
#include "scratch_path.hpp"

// After the OneLibrary headers: it brings sqlite3.h.
#include "engine_change_fixture.hpp"
#include "few_songs_fixture.hpp"
#include "onelibrary_sql_apart.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using seabass::pathFromUtf8;
using seabass::pathToUtf8;

namespace
{

// A change that runs `run`, for what a save does around it.
class ScriptedChange : public gui::PendingChange
{
public:
    ScriptedChange(QString id, std::string file, std::function<gui::ChangeOutcome(gui::SaveContext &)> run)
        : m_id(std::move(id)), m_file(std::move(file)), m_run(std::move(run))
    {
    }
    QString id() const override { return m_id; }
    QString description() const override { return "apply " + m_id; }
    QString unit() const override { return "tracks"; }
    QStringList formatsTouched() const override { return {QStringLiteral("rekordbox")}; }
    std::vector<gui::BackupTarget> filesToBackup(gui::SaveContext &) const override { return {{m_file, "analysis-folder-test", true}}; }
    gui::ChangeOutcome apply(gui::SaveContext &ctx) override { return m_run(ctx); }

private:
    QString m_id;
    std::string m_file;
    std::function<gui::ChangeOutcome(gui::SaveContext &)> m_run;
};

bool runs(int n)
{
    const char *only = std::getenv("ANALYSIS_FOLDER_CASE");
    return only == nullptr || std::atoi(only) == n;
}

std::string sibling(const std::string &dat, const std::string &extension)
{
    return dat.substr(0, dat.size() - 3) + extension;
}

fs::path onStick(const fs::path &root, const std::string &stickPath)
{
    return root / pathFromUtf8(stickPath.substr(1));
}

std::string stickPathOf(const std::string &file, const fs::path &root)
{
    std::string relative = pathToUtf8(fs::weakly_canonical(pathFromUtf8(file)).lexically_relative(fs::weakly_canonical(root)));
    std::replace(relative.begin(), relative.end(), '\\', '/');
    assert(!relative.empty() && !relative.starts_with("..") && "the reader's path is on the stick");
    return "/" + relative;
}

// A track with a row in both libraries and hot cues, its analysis files
// there and in a folder other than the one its path gives.
struct Track
{
    std::string path;  // "/Contents/..."
    std::string dat;  // as the rows name it
    std::uint32_t pdbId = 0;
    std::vector<domain::CuePoint> cues;
};

// `wanted` 0: all of them.
std::vector<Track> misplaced(const testing::EngineChangeStick &stick, std::size_t wanted)
{
    std::map<std::string, std::string> inOneLibrary;  // path key -> analysis file
    for (const auto &row : infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)).readAll()) {
        inOneLibrary[application::normalizedPathKey(stickPathOf(row.filePath, stick.root))] = row.analysisFile;
    }
    std::vector<Track> found;
    std::set<std::string> datsSeen;
    for (const auto &row : infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll()) {
        const std::string path = stickPathOf(row.filePath, stick.root);
        const auto other = inOneLibrary.find(application::normalizedPathKey(path));
        if (row.analysisFile.empty() || other == inOneLibrary.end() || other->second != row.analysisFile
            || gui::analysisInItsFolder(row.analysisFile, path) || !fs::exists(onStick(stick.root, row.analysisFile))
            || std::none_of(row.cues.begin(), row.cues.end(), [](const auto &cue) { return cue.kind == domain::CuePoint::Kind::Hot; })
            || !datsSeen.insert(row.analysisFile).second) {
            continue;
        }
        found.push_back({path, row.analysisFile, static_cast<std::uint32_t>(std::stoul(row.sourceId)), row.cues});
        if (found.size() == wanted) {
            break;
        }
    }
    assert((wanted == 0 ? found.size() > 1 : found.size() == wanted) && "the fixture has tracks whose analysis is in another path's folder");
    return found;
}

std::string pdbNames(const testing::EngineChangeStick &stick, std::uint32_t id)
{
    for (const auto &row : infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll()) {
        if (row.sourceId == std::to_string(id)) {
            return row.analysisFile;
        }
    }
    return {};
}

std::set<std::string> oneLibraryNames(const testing::EngineChangeStick &stick)
{
    std::set<std::string> names;
    for (const auto &[id, path] : infrastructure::onelibrary::oneLibraryAnalysisPaths(pathToUtf8(stick.pioneer))) {
        names.insert(path);
    }
    return names;
}

std::vector<domain::CuePoint> cuesAt(const testing::EngineChangeStick &stick, const std::string &dat)
{
    infrastructure::rekordbox::FilesystemAnlzSource source(pathToUtf8(stick.pioneer));
    return infrastructure::rekordbox::readAnalysisFileCues(source, dat).value_or(std::vector<domain::CuePoint>{});
}

std::map<std::string, std::string> setBytes(const testing::EngineChangeStick &stick, const std::string &dat)
{
    std::map<std::string, std::string> bytes;
    for (const char *extension : {"DAT", "EXT", "2EX"}) {
        const fs::path file = onStick(stick.root, sibling(dat, extension));
        if (fs::exists(file)) {
            bytes[extension] = testing::fileBytes(file);
        }
    }
    return bytes;
}

gui::AnalysisFolderFix fixOf(const Track &track)
{
    gui::AnalysisFolderFix fix;
    fix.trackPath = track.path;
    fix.oldDat = track.dat;
    fix.rekordbox = true;
    fix.oneLibrary = true;
    fix.name = QString::fromStdString(track.path);
    return fix;
}

// What a save of `fixes` on the stick finds and leaves, with its change.
struct Saved
{
    std::shared_ptr<gui::FixAnalysisFolderChange> change;
    gui::SaveLoopResult result;
};

Saved moveThroughSave(const testing::EngineChangeStick &stick, std::vector<gui::AnalysisFolderFix> fixes)
{
    Saved saved;
    saved.change = std::make_shared<gui::FixAnalysisFolderChange>(gui::pathToQString(stick.pioneer), std::move(fixes));
    saved.result = testing::saveChanges({std::shared_ptr<gui::PendingChange>(saved.change)}, stick.pioneerPath(), {});
    return saved;
}

// Where the move would put the track's set now, nothing planted yet.
std::string freePlaceOf(const testing::EngineChangeStick &stick, const Track &track)
{
    const auto place = gui::placeForAnalysis(pathToUtf8(stick.root), track.path, track.dat,
                                             gui::libraryRowsNaming(pathToUtf8(stick.pioneer)));
    assert(place.kind == gui::AnalysisFolderPlace::Kind::Free);
    return place.targetDat;
}

// A copy of the track's set at `at`, naming the track, with `extra` added
// to its cue points (none: the same cues).
void plantCopy(const testing::EngineChangeStick &stick, const Track &track, const std::string &at, const domain::CuePoint *extra)
{
    for (const auto &[extension, bytes] : setBytes(stick, track.dat)) {
        const fs::path file = onStick(stick.root, sibling(at, extension));
        fs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << *gui::withAnlzPlace(bytes, track.path);
    }
    if (extra) {
        std::vector<domain::CuePoint> cues = cuesAt(stick, at);
        cues.push_back(*extra);
        infrastructure::rekordbox::RekordboxCueWriter writer(pathToUtf8(stick.pioneer));
        writer.setWritesCueNames(true);
        assert(writer.writeCuesToAnalysisFile(at, cues));
    }
}

domain::CuePoint hotCue(int pad, double ms)
{
    domain::CuePoint cue;
    cue.kind = domain::CuePoint::Kind::Hot;
    cue.hotCueNumber = pad;
    cue.positionMs = ms;
    return cue;
}

// A pad the track has not, and a place none of its cues is near.
domain::CuePoint freeHotCue(const Track &track)
{
    std::set<int> pads;
    double last = 0;
    for (const auto &cue : track.cues) {
        if (cue.kind == domain::CuePoint::Kind::Hot) {
            pads.insert(cue.hotCueNumber);
        }
        last = std::max(last, std::max(cue.positionMs, cue.loopEndMs));
    }
    int pad = 1;
    while (pads.contains(pad)) {
        ++pad;
    }
    assert(pad <= 8 && "the track has a free pad");
    return hotCue(pad, last + 5000.0);
}

using Files = std::map<std::string, std::string>;

// Every file under PIONEER, by its path there, but the SQLite sidecar SQLite
// rebuilds on any open.
Files snapshot(const fs::path &pioneer)
{
    Files files;
    for (const auto &entry : fs::recursive_directory_iterator(pioneer)) {
        std::string name = pathToUtf8(fs::relative(entry.path(), pioneer));
        std::replace(name.begin(), name.end(), '\\', '/');
        if (entry.is_regular_file() && !name.ends_with("-shm")) {
            files[name] = testing::fileBytes(entry.path());
        }
    }
    return files;
}

bool underPrefix(std::string path, std::string prefix)
{
    std::replace(path.begin(), path.end(), '\\', '/');
    std::replace(prefix.begin(), prefix.end(), '\\', '/');
    return path.rfind(prefix, 0) == 0;
}

// What each row of the tracks names now, from both libraries: every one
// of those files has to be on the stick. Empty when that holds, else what
// does not.
std::string rowsNameMissingFiles(const testing::EngineChangeStick &stick, const std::vector<Track> &tracks)
{
    std::string missing;
    try {
        for (const Track &track : tracks) {
            const std::string named = pdbNames(stick, track.pdbId);
            if (!fs::exists(onStick(stick.root, named))) {
                missing += " export.pdb names " + named;
            }
        }
        for (const std::string &named : oneLibraryNames(stick)) {
            for (const Track &track : tracks) {
                const bool ours = named == track.dat || gui::analysisInItsFolder(named, track.path);
                if (ours && !fs::exists(onStick(stick.root, named))) {
                    missing += " exportLibrary.db names " + named;
                }
            }
        }
    } catch (const std::exception &e) {
        missing += std::string(" a library does not read: ") + e.what();
    }
    return missing;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: analysis_folder_move_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = pathFromUtf8(argv[1]);
    testing::sandboxSeabassHome(testing::scratchRoot() / "analysis_folder_home");
    // For the cases about one or two songs. A stick's room, the pages of
    // export.pdb, a check of the whole library and two songs in one folder
    // (6, 7, 9 and 11) have the whole of it.
    const fs::path few = testing::fewSongsFixture(fixture);

    // 1. The two setters: a row of each library pointed at another
    //    analysis path, read back by the readers that know nothing of the
    //    writers; export.pdb refuses a path of another length.
    if (runs(1)) {
        const auto stick = testing::makeEngineChangeStick(few, "analysis_folder_1");
        const Track track = misplaced(stick, 1).front();
        const std::string moved = infrastructure::rekordbox::anlzFolderFor(track.path) + "/ANLZ0000.DAT";
        assert(moved.size() == track.dat.size());
        {
            infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
            assert(pdb.readsBackAsItCame());
            std::string refusal;
            assert(!pdb.setTrackAnalyzePath(track.pdbId, moved + "X", &refusal) && !refusal.empty());
            assert(pdb.setTrackAnalyzePath(track.pdbId, moved, &refusal));
            assert(pdb.commit());
        }
        assert(pdbNames(stick, track.pdbId) == moved);
        assert(infrastructure::rekordbox::AnlzPathIndex(pathToUtf8(stick.pioneer)).names(moved));
        {
            infrastructure::onelibrary::OneLibraryCueWriter writer(pathToUtf8(stick.pioneer));
            assert(writer.setAnalysisPathOfTrack(pathToUtf8(onStick(stick.root, track.path)), track.dat, moved) >= 1);
        }
        const auto names = oneLibraryNames(stick);
        assert(names.contains(moved) && !names.contains(track.dat));
        std::cout << "case 1 (both setters, read back) OK\n";
    }

    // 2. Two tracks moved in one save: their files written in the folders
    //    their paths give, naming them, the same cues read there; both
    //    libraries name the new files; the old files gone. Undo puts all
    //    of it back byte for byte, the new files taken away.
    if (runs(2)) {
        const auto stick = testing::makeEngineChangeStick(few, "analysis_folder_2");
        const std::vector<Track> tracks = misplaced(stick, 2);
        std::map<std::string, std::map<std::string, std::string>> before;
        for (const Track &track : tracks) {
            before[track.dat] = setBytes(stick, track.dat);
        }
        const std::string pdbBefore = testing::fileBytes(stick.pioneer / "rekordbox" / "export.pdb");
        auto change = std::make_shared<gui::FixAnalysisFolderChange>(gui::pathToQString(stick.pioneer),
                                                                     std::vector{fixOf(tracks[0]), fixOf(tracks[1])});
        const auto saved = testing::saveChanges({std::shared_ptr<gui::PendingChange>(change)}, stick.pioneerPath(), {});
        if (!saved.error.isEmpty()) {
            std::cerr << saved.error.toStdString() << "\n";
        }
        assert(saved.error.isEmpty() && saved.appliedIds == QStringList{change->id()});
        assert(change->unitsWritten() == 2 && change->unitsSkipped() == 0);
        const auto names = oneLibraryNames(stick);
        std::vector<std::string> newDats;
        for (const Track &track : tracks) {
            const std::string now = pdbNames(stick, track.pdbId);
            assert(gui::analysisInItsFolder(now, track.path) && "export.pdb names the files in their folder");
            assert(names.contains(now) && !names.contains(track.dat) && "so does exportLibrary.db");
            assert(fs::exists(onStick(stick.root, now)));
            assert(!fs::exists(onStick(stick.root, track.dat)) && "the old files are gone");
            const std::string dat = testing::fileBytes(onStick(stick.root, now));
            assert(gui::anlzNamesPlace(dat, track.path) && "the new file names the track's path");
            const auto cues = cuesAt(stick, now);
            assert(cues.size() == track.cues.size() && "the same cue points read there");
            newDats.push_back(now);
        }

        const auto undone = testing::undoSave(saved, stick.pioneerPath(), {});
        assert(undone.error.isEmpty());
        assert(testing::fileBytes(stick.pioneer / "rekordbox" / "export.pdb") == pdbBefore);
        for (const Track &track : tracks) {
            assert(setBytes(stick, track.dat) == before[track.dat] && "Undo puts the old files back");
            assert(pdbNames(stick, track.pdbId) == track.dat);
        }
        for (const std::string &now : newDats) {
            for (const char *extension : {"DAT", "EXT", "2EX"}) {
                assert(!fs::exists(onStick(stick.root, sibling(now, extension))) && "Undo takes the new files away");
            }
        }
        const auto namesAfter = oneLibraryNames(stick);
        for (const Track &track : tracks) {
            assert(namesAfter.contains(track.dat));
        }
        std::cout << "case 2 (two tracks moved in one save, and undone) OK\n";
    }

    // 3. An old file another row still names stays: a second track's row
    //    names the first one's files (an old import gave both the same).
    //    The first track moves, its rows name the new files, the second
    //    row and the old files are as they were.
    if (runs(3)) {
        const auto stick = testing::makeEngineChangeStick(few, "analysis_folder_3");
        const std::vector<Track> tracks = misplaced(stick, 2);
        {
            infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
            std::string refusal;
            assert(pdb.setTrackAnalyzePath(tracks[1].pdbId, tracks[0].dat, &refusal) && pdb.commit());
        }
        const auto old = setBytes(stick, tracks[0].dat);
        const Saved saved = moveThroughSave(stick, {fixOf(tracks[0])});
        assert(saved.result.error.isEmpty() && saved.change->unitsWritten() == 1);
        assert(gui::analysisInItsFolder(pdbNames(stick, tracks[0].pdbId), tracks[0].path));
        assert(pdbNames(stick, tracks[1].pdbId) == tracks[0].dat && "the other row is left alone");
        assert(setBytes(stick, tracks[0].dat) == old && "the files it names stay, untouched");
        std::cout << "case 3 (an old file another row names stays) OK\n";
    }

    // 4. Another copy of the set at the new place, naming the track:
    //    a. with other cues, left: nothing moves, the row says why;
    //    b. the same, the library's chosen: it replaces the copy, which is
    //       named in the summary and comes back with Undo;
    //    c. with the same cues: replaced without asking.
    if (runs(4)) {
        for (const char variant : {'a', 'b', 'c'}) {
            const auto stick = testing::makeEngineChangeStick(few, std::string("analysis_folder_4") + variant);
            const Track track = misplaced(stick, 1).front();
            const std::string at = freePlaceOf(stick, track);
            const domain::CuePoint extra = freeHotCue(track);
            plantCopy(stick, track, at, variant == 'c' ? nullptr : &extra);
            const auto copy = setBytes(stick, at);
            const auto old = setBytes(stick, track.dat);
            const auto place = gui::placeForAnalysis(pathToUtf8(stick.root), track.path, track.dat,
                                                     gui::libraryRowsNaming(pathToUtf8(stick.pioneer)));
            assert(place.targetDat == at);
            assert(place.kind == (variant == 'c' ? gui::AnalysisFolderPlace::Kind::SameCopy : gui::AnalysisFolderPlace::Kind::Conflict));
            assert(place.ourCues && place.theirCues && place.theirCues->size() == place.ourCues->size() + (variant == 'c' ? 0 : 1));
            gui::AnalysisFolderFix fix = fixOf(track);
            if (variant == 'b') {
                fix.choice = gui::AnalysisMoveChoice::UseNamed;
            }
            const Saved saved = moveThroughSave(stick, {fix});
            assert(saved.result.error.isEmpty());
            if (variant == 'a') {
                assert(saved.change->unitsWritten() == 0 && saved.change->unitsSkipped() == 1);
                assert(pdbNames(stick, track.pdbId) == track.dat && setBytes(stick, track.dat) == old && setBytes(stick, at) == copy);
                continue;
            }
            assert(saved.change->unitsWritten() == 1 && pdbNames(stick, track.pdbId) == at);
            assert(cuesAt(stick, at).size() == track.cues.size() && "the set the library names is the one kept");
            assert(!fs::exists(onStick(stick.root, track.dat)));
            if (variant == 'b') {
                bool named = false;
                for (const QString &note : saved.result.notes) {
                    named = named || note.contains(QString::fromStdString(at));
                }
                assert(named && "the summary names the copy that was replaced");
                assert(testing::undoSave(saved.result, stick.pioneerPath(), {}).error.isEmpty());
                assert(setBytes(stick, at) == copy && setBytes(stick, track.dat) == old && "Undo brings both back");
            }
        }
        std::cout << "case 4 (another copy: left, chosen and undone, the same) OK\n";
    }

    // 5. A player's file for the track at the new place: its cue point
    //    goes into the moved set beside the track's own. One whose cue
    //    takes a pad of the track's: left, nothing moves.
    if (runs(5)) {
        for (const bool clash : {false, true}) {
            const auto stick = testing::makeEngineChangeStick(few, clash ? "analysis_folder_5b" : "analysis_folder_5a");
            const Track track = misplaced(stick, 1).front();
            const std::string at = freePlaceOf(stick, track);
            domain::CuePoint theirs = freeHotCue(track);
            if (clash) {
                for (const auto &cue : track.cues) {
                    if (cue.kind == domain::CuePoint::Kind::Hot) {
                        theirs = hotCue(cue.hotCueNumber, cue.positionMs + 20000.0);
                        break;
                    }
                }
                assert(theirs.positionMs > 0 && "the track has a hot cue");
            }
            auto stub = infrastructure::rekordbox::AnlzFile::readRaw(
                pathToUtf8(fixture.parent_path() / "player_anlz_stubs" / "P076" / "0001FF6E" / "ANLZ0000.DAT"));
            for (auto &section : stub.sections) {
                if (section.fourcc == 0x50505448) {
                    section.rawBytes = infrastructure::rekordbox::anlzPathSection(track.path);
                } else if (section.fourcc == 0x50434F42
                           && infrastructure::rekordbox::readU32BE(section.rawBytes, 12) == infrastructure::rekordbox::CueListTypeHot) {
                    infrastructure::rekordbox::LegacyCueEntry entry;
                    entry.hotCueNumber = static_cast<std::uint32_t>(theirs.hotCueNumber);
                    entry.timeMs = static_cast<std::uint32_t>(theirs.positionMs);
                    section.rawBytes = infrastructure::rekordbox::AnlzLegacyCueCodec::encodeCues({entry}, infrastructure::rekordbox::CueListTypeHot);
                }
            }
            fs::create_directories(onStick(stick.root, at).parent_path());
            std::ofstream(onStick(stick.root, at), std::ios::binary) << stub.toBytes();
            const std::string stubBytes = testing::fileBytes(onStick(stick.root, at));
            const Saved saved = moveThroughSave(stick, {fixOf(track)});
            assert(saved.result.error.isEmpty());
            if (clash) {
                assert(saved.change->unitsWritten() == 0 && pdbNames(stick, track.pdbId) == track.dat);
                assert(testing::fileBytes(onStick(stick.root, at)) == stubBytes && "the player's file is left as it was");
                continue;
            }
            assert(saved.change->unitsWritten() == 1 && pdbNames(stick, track.pdbId) == at);
            const auto cues = cuesAt(stick, at);
            assert(cues.size() == track.cues.size() + 1 && "the player's cue point is in the set");
            bool found = false;
            for (const auto &cue : cues) {
                found = found || (cue.kind == domain::CuePoint::Kind::Hot && cue.hotCueNumber == theirs.hotCueNumber
                                  && std::abs(cue.positionMs - theirs.positionMs) < 2.0);
            }
            assert(found);
            assert(testing::undoSave(saved.result, stick.pioneerPath(), {}).error.isEmpty());
            assert(testing::fileBytes(onStick(stick.root, at)) == stubBytes && "Undo puts the player's file back");
        }
        std::cout << "case 5 (a player's file: its cues carried; one that clashes left) OK\n";
    }

    // 6. A stick without room for the new files beside the old ones and
    //    the backups: refused before anything is written, with how much is
    //    missing; the new files count in what the save asks for.
    if (runs(6)) {
        const auto stick = testing::makeEngineChangeStick(fixture, "analysis_folder_6");
        const Track track = misplaced(stick, 1).front();
        const auto old = setBytes(stick, track.dat);
        std::uint64_t setSize = 0;
        for (const auto &[extension, bytes] : old) {
            setSize += bytes.size();
        }
        const auto says = [](std::uint64_t bytes) {
            infrastructure::backup::spaceMeterForTesting() = [bytes](const fs::path &, std::error_code &) {
                infrastructure::backup::SpaceFigures figures;
                figures.filesystemBytes = bytes;
                return std::optional<infrastructure::backup::SpaceFigures>(figures);
            };
        };
        auto change = std::make_shared<gui::FixAnalysisFolderChange>(gui::pathToQString(stick.pioneer), std::vector{fixOf(track)});
        std::uint64_t needed = 0;
        {
            application::CancellationToken token;
            gui::SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, stick.pioneerPath(), {});
            auto targets = change->filesToBackup(ctx);
            says(0);
            // What putting the save back needs once its undo copy is made:
            // the room the save looks for after the copy.
            needed = ctx.shortOfRoomToPutBack(targets, false)->needed;
            std::uint64_t adds = 0;
            for (auto &target : targets) {
                adds += target.adds;
                target.adds = 0;
            }
            assert(adds == setSize && "each new file adds its size");
            assert(needed >= ctx.shortOfRoomToPutBack(targets, false)->needed + setSize);
        }
        // Room for all but half the new files: refused, nothing written.
        says(needed - setSize / 2);
        const auto result = testing::saveChanges({std::shared_ptr<gui::PendingChange>(change)}, stick.pioneerPath(), {});
        assert(result.noRoom && !result.error.isEmpty());
        std::cout << "  refused: " << result.error.toStdString() << "\n";
        assert(pdbNames(stick, track.pdbId) == track.dat && setBytes(stick, track.dat) == old);
        assert(!fs::exists(onStick(stick.root, freePlaceOf(stick, track))) && "no new file");
        // With the room: moved.
        says(needed + (std::uint64_t{16} << 20));
        const Saved saved = moveThroughSave(stick, {fixOf(track)});
        infrastructure::backup::spaceMeterForTesting() = {};
        assert(saved.result.error.isEmpty() && saved.change->unitsWritten() == 1);
        std::cout << "case 6 (no room: refused, how much said, nothing written) OK\n";
    }

    // 7. export.pdb with a page that is not its table's own (#568): it is
    //    not written, so nothing is moved and the save says why in the
    //    words PdbRowWriter::notWrittenText() has.
    if (runs(7)) {
        const auto stick = testing::makeEngineChangeStick(fixture, "analysis_folder_7");
        std::vector<Track> tracks = misplaced(stick, 0);
        const fs::path pdbFile = stick.pioneer / "rekordbox" / "export.pdb";
        std::string bytes = testing::fileBytes(pdbFile);
        const std::size_t page = 4096;
        const auto pageOf = [&](const std::string &dat) {
            const std::size_t at = bytes.find(dat);
            assert(at != std::string::npos);
            return at / page;
        };
        while (tracks.size() > 1 && pageOf(tracks.back().dat) == pageOf(tracks.front().dat)) {
            tracks.pop_back();
        }
        assert(tracks.size() > 1 && "two of them are on different pages");
        // Where it would go, asked while the library still reads whole.
        const std::string at = freePlaceOf(stick, tracks.front());
        bytes[pageOf(tracks.back().dat) * page + 8] = '\x63';
        std::ofstream(pdbFile, std::ios::binary | std::ios::trunc) << bytes;
        std::string expected;
        {
            infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(pdbFile));
            assert(!pdb.readsBackAsItCame());
            expected = pdb.notWrittenText("the analysis folders");
        }
        const auto old = setBytes(stick, tracks.front().dat);
        // A library that does not read whole: nobody can tell which files
        // of the folder are a row's (#551 review, S9).
        const auto look = gui::placeForAnalysis(pathToUtf8(stick.root), tracks.front().path, tracks.front().dat,
                                                gui::libraryRowsNaming(pathToUtf8(stick.pioneer)),
                                                gui::libraryFilesListed(pathToUtf8(stick.pioneer)));
        if (look.kind != gui::AnalysisFolderPlace::Kind::CannotTell || look.why.find("does not read whole") == std::string::npos) {
            std::cerr << "FAILED: case 7: with a damaged export.pdb the look does not say it cannot tell (" << look.why << ")\n";
            return 1;
        }
        const Saved saved = moveThroughSave(stick, {fixOf(tracks.front())});
        std::cout << "  said: " << saved.result.error.toStdString() << "\n";
        assert(saved.result.error.toStdString() == expected);
        assert(testing::fileBytes(pdbFile) == bytes && setBytes(stick, tracks.front().dat) == old);
        assert(!fs::exists(onStick(stick.root, at)) && "nothing written at the new place");
        std::cout << "case 7 (damaged export.pdb: nothing moved, said why) OK\n";
    }

    // 8. The stick pulled at every durable step of a move of two tracks,
    //    the stick refusing (EIO) or gone (its folder renamed away): at
    //    every moment each row names files that are there. Undo from each
    //    point puts every file of PIONEER back byte for byte, the new ones
    //    taken away; Carry On (what was written put back from the note's
    //    records, then the save again) ends as a save with no pull does.
    //    The three places are all among the points: the new files, the
    //    rows, and the old files' removal after the commit.
    if (runs(8)) {
        const auto clean = testing::makeEngineChangeStick(few, "analysis_folder_8clean");
        const std::vector<Track> tracks = misplaced(clean, 2);
        const Files before = snapshot(clean.pioneer);
        const std::string cleanPrefix = pathToUtf8(clean.root);
        std::size_t steps = 0;
        std::vector<char> kinds;  // per step: 'A' an analysis file, 'L' a library, 'O' anything else
        infrastructure::setDurableStepFailureForTests([&](const std::string &path, infrastructure::DurableStep) {
            if (underPrefix(path, cleanPrefix)) {
                ++steps;
                std::string generic = path;
                std::replace(generic.begin(), generic.end(), '\\', '/');
                kinds.push_back(generic.find("/USBANLZ/") != std::string::npos ? 'A'
                                    : generic.find("/PIONEER/rekordbox/") != std::string::npos ? 'L' : 'O');
            }
            return 0;
        });
        const Saved unpulled = moveThroughSave(clean, {fixOf(tracks[0]), fixOf(tracks[1])});
        infrastructure::setDurableStepFailureForTests({});
        assert(unpulled.result.error.isEmpty() && unpulled.change->unitsWritten() == 2);
        Files landed = snapshot(clean.pioneer);
        std::vector<std::string> newDats;
        for (const Track &track : tracks) {
            newDats.push_back(pdbNames(clean, track.pdbId));
        }
        std::cout << "  the move has " << steps << " durable steps under the stick\n";
        assert(steps >= 6 && "the new files and the rows are written durably");
        // The analysis files of a save with no pull, which Carry On has to
        // end with; the libraries are compared by what they name.
        const auto analysisOnly = [](const Files &files) {
            Files out;
            for (const auto &[name, bytes] : files) {
                if (name.starts_with("USBANLZ/")) {
                    out[name] = bytes;
                }
            }
            return out;
        };

        std::size_t failures = 0;
        std::size_t caught = 0;
        std::size_t places[4] = {0, 0, 0, 0};  // caught at an analysis file, at a library, elsewhere; in the removal
        // The old files are six (two sets of three, or fewer): the removal
        // pulled before each, the stick gone, as mode 2.
        for (const int mode : {0, 1, 2}) {
            const bool folderGone = mode != 0;
            for (std::size_t pullAt = 0; pullAt <= (mode == 2 ? 5 : steps + 1); ++pullAt) {
                const auto stick = testing::makeEngineChangeStick(few, "analysis_folder_8");
                const fs::path away = fs::path(stick.root) += ".gone";
                const std::string prefix = pathToUtf8(stick.root);
                std::size_t seen = 0;
                bool taken = false;
                infrastructure::setDurableStepFailureForTests([&](const std::string &path, infrastructure::DurableStep) {
                    if (!underPrefix(path, prefix) || seen++ < pullAt) {
                        return 0;
                    }
                    if (folderGone && !taken) {
                        taken = true;
                        std::error_code ec;
                        fs::remove_all(away, ec);
                        fs::rename(stick.root, away, ec);
                        assert(!ec);
                    }
                    return EIO;
                });
                std::size_t removing = 0;
                if (mode == 2) {
                    infrastructure::setDurableStepFailureForTests({});
                    gui::oldAnalysisRemovalForTesting() = [&](const std::string &) {
                        if (removing++ == pullAt && !taken) {
                            taken = true;
                            std::error_code ec;
                            fs::remove_all(away, ec);
                            fs::rename(stick.root, away, ec);
                            assert(!ec);
                        }
                    };
                }
                const Saved saved = moveThroughSave(stick, {fixOf(tracks[0]), fixOf(tracks[1])});
                infrastructure::setDurableStepFailureForTests({});
                gui::oldAnalysisRemovalForTesting() = {};
                if (mode == 2 && taken) {
                    ++places[3];
                }
                if (taken) {
                    std::error_code ec;
                    assert(!fs::exists(stick.root, ec) && "nothing is made where the stick was");
                    fs::rename(away, stick.root, ec);
                    assert(!ec);
                }
                const std::string what = std::string(mode == 2 ? "gone in the removal" : folderGone ? "gone" : "EIO") + " at step " + std::to_string(pullAt) + ": ";
                if (const std::string missing = rowsNameMissingFiles(stick, tracks); !missing.empty()) {
                    ++failures;
                    std::cerr << what << "a row names a file that is not there:" << missing << "\n";
                }
                const Files after = snapshot(stick.pioneer);
                const bool finished = saved.result.error.isEmpty() && saved.result.appliedIds.size() == 1;

                // Undo: the note's records of a save cut off, the save's own
                // of one that finished.
                std::vector<gui::UndoableBackup> backups = saved.result.backups;
                const std::string backupDir = pathToUtf8(stick.root / "Seabass" / "backups");
                if (!finished) {
                    ++caught;
                    if (pullAt < kinds.size()) {
                        places[kinds[pullAt] == 'A' ? 0 : kinds[pullAt] == 'L' ? 1 : 2] += 1;
                    }
                    backups.clear();
                    for (const std::string &id : infrastructure::backup::interruptedSaveRecords(backupDir)) {
                        backups.push_back({QString::fromStdString(backupDir), QString::fromStdString(id)});
                    }
                    if (backups.empty() && after != before) {
                        ++failures;
                        std::cerr << what << "files changed and no note names the save's records\n";
                    }
                }
                if (!backups.empty()) {
                    const auto undone = testing::saveChanges({std::make_shared<gui::RestoreBackupsChange>(backups)}, stick.pioneerPath(), {});
                    if (!undone.error.isEmpty()) {
                        ++failures;
                        std::cerr << what << "Undo says " << undone.error.toStdString() << "\n";
                    }
                }
                const Files restored = snapshot(stick.pioneer);
                for (const auto &[name, bytes] : before) {
                    if (const auto now = restored.find(name); now == restored.end() || now->second != bytes) {
                        ++failures;
                        std::cerr << what << "after Undo " << name << " is not as it was\n";
                    }
                }
                for (const auto &[name, bytes] : restored) {
                    if (!before.contains(name)) {
                        ++failures;
                        std::cerr << what << "after Undo " << name << " is left behind\n";
                    }
                }

                // Carry On: from what Undo put back, the save again.
                const Saved again = moveThroughSave(stick, {fixOf(tracks[0]), fixOf(tracks[1])});
                if (!again.result.error.isEmpty() || again.change->unitsWritten() != 2) {
                    ++failures;
                    std::cerr << what << "Carry On says " << again.result.error.toStdString() << "\n";
                }
                if (analysisOnly(snapshot(stick.pioneer)) != analysisOnly(landed)) {
                    ++failures;
                    std::cerr << what << "after Carry On the analysis files are not those of a save with no pull\n";
                }
                for (std::size_t i = 0; i < tracks.size(); ++i) {
                    if (pdbNames(stick, tracks[i].pdbId) != newDats[i] || !oneLibraryNames(stick).contains(newDats[i])) {
                        ++failures;
                        std::cerr << what << "after Carry On a row does not name " << newDats[i] << "\n";
                    }
                }
            }
        }
        std::cout << "  " << caught << " pulls caught the save: " << places[0] << " at a new analysis file, " << places[1]
                  << " at a library, " << places[2] << " elsewhere; " << places[3] << " pulls in the old files' removal\n";
        assert(places[0] > 0 && places[1] > 0 && places[3] > 0 && "the pulls fall at each of the three places");
        assert(failures == 0);
        std::cout << "case 8 (pulled at every step: rows name files that are there; Undo and Carry On from each) OK\n";
    }

    // 9. The check: the tracks whose rows name files outside their folder,
    //    from the rows alone. The fixture's are rekordbox's own (offered
    //    unticked); a row Seabass points elsewhere is listed as not; one
    //    moved is no longer listed. And what it costs on 5,000 rows.
    if (runs(9)) {
        const auto stick = testing::makeEngineChangeStick(fixture, "analysis_folder_9");
        const std::string pioneer = pathToUtf8(stick.pioneer);
        const auto rekordbox = infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readAll();
        const auto oneLibrary = infrastructure::onelibrary::OneLibraryReader(pioneer).readAll();
        const auto fromCollection = infrastructure::rekordbox::trackIdsFromRekordboxCollection(pioneer);
        auto listed = gui::findMisplacedAnalysis(pathToUtf8(stick.root), rekordbox, oneLibrary, fromCollection);
        std::size_t both = 0;
        std::size_t theirs = 0;
        for (const auto &entry : listed) {
            assert(!gui::analysisInItsFolder(entry.dat, entry.trackPath));
            both += entry.rekordbox && entry.oneLibrary ? 1 : 0;
            theirs += entry.fromRekordbox ? 1 : 0;
        }
        std::cout << "  " << rekordbox.size() << " rows: " << listed.size() << " listed, " << both << " in both libraries, " << theirs
                  << " rekordbox's own, " << fromCollection.size() << " rows from rekordbox's collection\n";
        assert(!listed.empty() && both > 0);
        // The fixture's exportLibrary.db has rows export.pdb has not: listed
        // by their own row, never as rekordbox's.
        for (const auto &entry : listed) {
            assert(entry.fromRekordbox == entry.rekordbox && "every export.pdb row of the fixture is one rekordbox exported");
        }
        assert(theirs == rekordbox.size());

        const Track track = misplaced(stick, 1).front();
        const auto isListed = [&](const std::string &path) {
            const auto now = gui::findMisplacedAnalysis(pathToUtf8(stick.root), infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readAll(),
                                                        infrastructure::onelibrary::OneLibraryReader(pioneer).readAll(),
                                                        infrastructure::rekordbox::trackIdsFromRekordboxCollection(pioneer));
            return std::any_of(now.begin(), now.end(), [&](const auto &entry) { return entry.trackPath == path; });
        };
        assert(isListed(track.path));
        assert(moveThroughSave(stick, {fixOf(track)}).result.error.isEmpty());
        assert(!isListed(track.path) && "a track moved is no longer listed");

        // 5,000 rows: the fixture's five times over, each copy under other
        // paths.
        std::vector<domain::Track> many;
        std::vector<domain::Track> manyPlus;
        for (int copy = 0; many.size() < 5000; ++copy) {
            for (domain::Track row : rekordbox) {
                row.filePath += std::to_string(copy);
                many.push_back(row);
            }
            for (domain::Track row : oneLibrary) {
                row.filePath += std::to_string(copy);
                manyPlus.push_back(row);
            }
        }
        many.resize(5000);
        const auto start = std::chrono::steady_clock::now();
        (void)infrastructure::rekordbox::trackIdsFromRekordboxCollection(pioneer);
        const auto read = std::chrono::steady_clock::now();
        listed = gui::findMisplacedAnalysis(pathToUtf8(stick.root), many, manyPlus, fromCollection);
        const auto end = std::chrono::steady_clock::now();
        const auto ms = [](auto from, auto to) { return std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count(); };
        std::cout << "  master ids of the fixture's export.pdb (" << rekordbox.size() << " rows) read in " << ms(start, read)
                  << " ms; 5,000 export.pdb rows and " << manyPlus.size() << " exportLibrary.db rows checked in " << ms(read, end) << " ms\n";
        std::cout << "case 9 (the check from the rows alone) OK\n";
    }

    // 11. Two songs whose sets share one wrong folder (ANLZ0000 and
    //     ANLZ0001 side by side). Moving one leaves the other's files and
    //     rows as they were; moving both empties the folder of every file.
    //     Undo after either puts PIONEER back byte for byte.
    if (runs(11)) {
        const auto stick = testing::makeEngineChangeStick(fixture, "analysis_folder_11");
        std::vector<Track> tracks = misplaced(stick, 2);
        Track &a = tracks[0];
        Track &b = tracks[1];
        const std::string shared = a.dat.substr(0, a.dat.find_last_of('/'));  // path-ok: stick path, slashes
        const std::string bShared = shared + "/ANLZ0001.DAT";
        assert(bShared.size() == b.dat.size());
        for (const auto &[extension, bytes] : setBytes(stick, b.dat)) {
            const fs::path to = onStick(stick.root, sibling(bShared, extension));
            assert(!fs::exists(to));
            std::ofstream(to, std::ios::binary) << bytes;
            fs::remove(onStick(stick.root, sibling(b.dat, extension)));
        }
        {
            infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
            std::string refusal;
            assert(pdb.setTrackAnalyzePath(b.pdbId, bShared, &refusal) && pdb.commit());
            infrastructure::onelibrary::OneLibraryCueWriter writer(pathToUtf8(stick.pioneer));
            assert(writer.setAnalysisPathOfTrack(pathToUtf8(onStick(stick.root, b.path)), b.dat, bShared) >= 1);
        }
        b.dat = bShared;
        const auto filesIn = [&](const std::string &folder) {
            std::set<std::string> names;
            for (const auto &entry : fs::directory_iterator(onStick(stick.root, folder))) {
                names.insert(pathToUtf8(entry.path().filename()));
            }
            return names;
        };
        const std::set<std::string> sharedBefore = filesIn(shared);
        assert(sharedBefore.contains("ANLZ0000.DAT") && sharedBefore.contains("ANLZ0001.DAT"));
        const Files before = snapshot(stick.pioneer);

        // One of the two.
        {
            const Saved saved = moveThroughSave(stick, {fixOf(a)});
            assert(saved.result.error.isEmpty() && saved.change->unitsWritten() == 1);
            assert(gui::analysisInItsFolder(pdbNames(stick, a.pdbId), a.path));
            assert(pdbNames(stick, b.pdbId) == b.dat && oneLibraryNames(stick).contains(b.dat) && "the other's rows untouched");
            std::set<std::string> left = filesIn(shared);
            assert(!left.contains("ANLZ0000.DAT") && "the moved song's files went");
            assert(left.contains("ANLZ0001.DAT") && "the other song's files stay");
            for (const auto &[extension, bytes] : setBytes(stick, b.dat)) {
                assert(before.at(sibling(b.dat, extension).substr(std::string("/PIONEER/").size())) == bytes && "byte for byte");
            }
            assert(rowsNameMissingFiles(stick, tracks).empty());
            assert(testing::undoSave(saved.result, stick.pioneerPath(), {}).error.isEmpty());
            assert(snapshot(stick.pioneer) == before && "Undo puts it back");
        }
        // Both in one save.
        {
            const Saved saved = moveThroughSave(stick, {fixOf(a), fixOf(b)});
            assert(saved.result.error.isEmpty() && saved.change->unitsWritten() == 2);
            for (const Track &track : tracks) {
                const std::string now = pdbNames(stick, track.pdbId);
                assert(gui::analysisInItsFolder(now, track.path) && oneLibraryNames(stick).contains(now));
                assert(cuesAt(stick, now).size() == track.cues.size());
            }
            std::set<std::string> left = filesIn(shared);
            std::erase_if(left, [](const std::string &name) { return !name.starts_with("ANLZ"); });
            assert(left.empty() && "neither song's files are left in the shared folder");
            assert(rowsNameMissingFiles(stick, tracks).empty());
            assert(testing::undoSave(saved.result, stick.pioneerPath(), {}).error.isEmpty());
            assert(snapshot(stick.pioneer) == before && "Undo puts both back");
        }
        std::cout << "case 11 (two songs in one wrong folder) OK\n";
    }

    // 10. A proof on a real stick's copy, only when ANALYSIS_FOLDER_REAL
    //     names one (a folder with PIONEER in it; it is copied first and
    //     never written). Every listed track whose export.pdb row Seabass
    //     made or rekordbox made is moved in one save; afterwards none of
    //     them is listed, each moved .DAT names its track, each track reads
    //     the cue points it had, and Undo puts PIONEER back byte for byte.
    //     Counts only are printed: the copy holds real titles.
    if (runs(10) && std::getenv("ANALYSIS_FOLDER_REAL") == nullptr) {
        std::cout << "case 10 not run: ANALYSIS_FOLDER_REAL names no copy of a real stick\n";
    }
    if (const char *real = std::getenv("ANALYSIS_FOLDER_REAL"); real != nullptr && runs(10)) {
        testing::EngineChangeStick stick;
        stick.root = testing::scratchRoot() / "analysis_folder_real";
        fs::remove_all(stick.root);
        fs::create_directories(stick.root);
        fs::copy(pathFromUtf8(real) / "PIONEER", stick.root / "PIONEER", fs::copy_options::recursive);
        stick.pioneer = stick.root / "PIONEER";
        const std::string pioneer = pathToUtf8(stick.pioneer);
        const bool hasPdb = fs::exists(stick.pioneer / "rekordbox" / "export.pdb");
        const bool hasPlus = fs::exists(stick.pioneer / "rekordbox" / "exportLibrary.db");
        const auto rekordbox = hasPdb ? infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readAll() : std::vector<domain::Track>{};
        const auto oneLibrary = hasPlus ? infrastructure::onelibrary::OneLibraryReader(pioneer).readAll() : std::vector<domain::Track>{};
        const auto fromCollection = hasPdb ? infrastructure::rekordbox::trackIdsFromRekordboxCollection(pioneer) : std::set<std::uint32_t>{};
        const auto start = std::chrono::steady_clock::now();
        const auto listed = gui::findMisplacedAnalysis(pathToUtf8(stick.root), rekordbox, oneLibrary, fromCollection);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        std::size_t theirs = 0;
        std::size_t onlyPlus = 0;
        std::vector<gui::AnalysisFolderFix> fixes;
        std::map<std::string, std::size_t> cuesBefore;  // track path -> cue count
        for (const auto &entry : listed) {
            theirs += entry.fromRekordbox ? 1 : 0;
            onlyPlus += entry.rekordbox ? 0 : 1;
            if (!fs::exists(onStick(stick.root, entry.dat))) {
                continue;
            }
            gui::AnalysisFolderFix fix;
            fix.trackPath = entry.trackPath;
            fix.oldDat = entry.dat;
            fix.rekordbox = entry.rekordbox;
            fix.oneLibrary = entry.oneLibrary;
            fix.name = QStringLiteral("track %1").arg(fixes.size() + 1);
            cuesBefore[entry.trackPath] = cuesAt(stick, entry.dat).size();
            // A player's file carries its cues in: that count grows.
            const auto place = gui::placeForAnalysis(pathToUtf8(stick.root), entry.trackPath, entry.dat,
                                                     gui::libraryRowsNaming(pioneer), gui::libraryFilesListed(pioneer));
            if (place.kind == gui::AnalysisFolderPlace::Kind::PlayerFile) {
                cuesBefore.erase(entry.trackPath);
            }
            fixes.push_back(fix);
        }
        std::cout << "  real copy: " << rekordbox.size() << " export.pdb rows, " << oneLibrary.size() << " exportLibrary.db rows; "
                  << listed.size() << " listed in " << ms << " ms (" << theirs << " rekordbox's own, " << onlyPlus
                  << " exportLibrary.db only), " << fixes.size() << " with their files there\n";
        if (fixes.empty()) {
            std::cerr << "FAILED: case 10: the copy has nothing to move, so it proves nothing\n";
            return 1;
        }
        {
            const Files before = snapshot(stick.pioneer);
            const Saved saved = moveThroughSave(stick, fixes);
            // Counts only: the save's own text names the stick's files.
            std::cout << "  moved " << saved.change->unitsWritten() << ", left " << saved.change->unitsSkipped()
                      << (saved.result.error.isEmpty() ? std::string() : ", the save failed") << "\n";
            if (!saved.result.error.isEmpty() || saved.change->unitsWritten() == 0) {
                std::cerr << "FAILED: case 10: the save failed or moved nothing\n";
                return 1;
            }
            const auto now = gui::findMisplacedAnalysis(
                pathToUtf8(stick.root), hasPdb ? infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readAll() : std::vector<domain::Track>{},
                hasPlus ? infrastructure::onelibrary::OneLibraryReader(pioneer).readAll() : std::vector<domain::Track>{}, fromCollection);
            std::size_t stillListed = 0;
            for (const auto &fix : fixes) {
                stillListed += std::count_if(now.begin(), now.end(), [&](const auto &entry) { return entry.trackPath == fix.trackPath; });
            }
            std::cout << "  listed after the save: " << now.size() << ", of the moved: " << stillListed << "\n";
            assert(stillListed == static_cast<std::size_t>(saved.change->unitsSkipped()));
            std::size_t cuesDiffer = 0;
            for (const auto &row : hasPdb ? infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readAll() : oneLibrary) {
                const std::string path = stickPathOf(row.filePath, stick.root);
                if (const auto was = cuesBefore.find(path); was != cuesBefore.end() && gui::analysisInItsFolder(row.analysisFile, path)) {
                    assert(gui::anlzNamesPlace(testing::fileBytes(onStick(stick.root, row.analysisFile)), path));
                    cuesDiffer += cuesAt(stick, row.analysisFile).size() != was->second ? 1 : 0;
                }
            }
            std::cout << "  tracks whose cue count changed: " << cuesDiffer << "\n";
            if (cuesDiffer != 0) {
                std::cerr << "FAILED: case 10: a moved track reads other cue points than it had\n";
                return 1;
            }
            const auto undone = testing::undoSave(saved.result, stick.pioneerPath(), {});
            assert(undone.error.isEmpty());
            assert(snapshot(stick.pioneer) == before && "Undo puts PIONEER back byte for byte");
            std::cout << "  Undo: PIONEER byte for byte as before\n";
        }
        fs::remove_all(stick.root);
        std::cout << "case 10 (a real copy) OK\n";
    }

    // 12. A cue edit in the same save as the move, before it or after it
    //     (#551 review, M1): a cue removed and a repair's merged cues land
    //     in the files the rows name when the save is done, and stay
    //     there after the old ones are removed. Moved first, they went
    //     into the old files, which were then removed.
    if (runs(12)) {
        const auto rowOf = [](const testing::EngineChangeStick &stick, std::uint32_t id) {
            for (auto &row : infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll()) {
                if (row.sourceId == std::to_string(id)) {
                    row.format = "rekordbox";
                    return row;
                }
            }
            assert(false && "the track's row");
            return domain::Track{};
        };
        const auto hasCueAt = [](const std::vector<domain::CuePoint> &cues, const domain::CuePoint &wanted) {
            return std::any_of(cues.begin(), cues.end(), [&](const domain::CuePoint &cue) {
                return cue.kind == wanted.kind && cue.hotCueNumber == wanted.hotCueNumber
                    && std::fabs(cue.positionMs - wanted.positionMs) < 2.0;
            });
        };
        int failed = 0;
        for (const bool moveFirst : {true, false}) {
            for (const bool repair : {false, true}) {
                const std::string label = std::string(repair ? "a repair's merged cue" : "a cue removed")
                    + (moveFirst ? ", the move staged first" : ", the move staged second");
                const auto stick = testing::makeEngineChangeStick(
                    few, "analysis_folder_12" + std::string(moveFirst ? "m" : "c") + (repair ? "r" : "j"));
                const std::vector<Track> tracks = misplaced(stick, 2);
                const Track &track = tracks[0];
                const domain::Track row = rowOf(stick, track.pdbId);
                std::shared_ptr<gui::PendingChange> edit;
                domain::CuePoint cue;
                if (repair) {
                    // Another real row stands in for the broken copy, its file gone.
                    domain::Track broken = rowOf(stick, tracks[1].pdbId);
                    fs::remove(pathFromUtf8(broken.filePath));
                    // The copy kept is there; the fixture has no audio.
                    if (!fs::exists(pathFromUtf8(row.filePath))) {
                        fs::create_directories(pathFromUtf8(row.filePath).parent_path());
                        std::ofstream(pathFromUtf8(row.filePath), std::ios::binary) << "audio bytes";
                    }
                    cue = freeHotCue(track);
                    domain::LibraryConsistencyIssue issue;
                    issue.kind = domain::LibraryConsistencyIssue::Kind::Repairable;
                    issue.survivor = row;
                    issue.brokenGroup = {broken};
                    issue.survivorCues = row.cues;
                    issue.survivorCues.push_back(cue);
                    edit = std::make_shared<gui::RepairIssueChange>(gui::pathToQString(stick.pioneer), issue, 1);
                } else {
                    const auto hot = std::find_if(row.cues.begin(), row.cues.end(),
                                                  [](const auto &c) { return c.kind == domain::CuePoint::Kind::Hot; });
                    assert(hot != row.cues.end());
                    cue = *hot;
                    edit = std::make_shared<gui::RemoveJunkCueChange>(gui::pathToQString(stick.pioneer), row,
                                                                      std::vector<domain::CuePoint>{cue});
                }
                auto move = std::make_shared<gui::FixAnalysisFolderChange>(gui::pathToQString(stick.pioneer),
                                                                           std::vector{fixOf(track)});
                std::vector<std::shared_ptr<gui::PendingChange>> changes{move, edit};
                if (!moveFirst) {
                    std::swap(changes[0], changes[1]);
                }
                const auto saved = testing::saveChanges(changes, stick.pioneerPath(), {});
                if (!saved.error.isEmpty() || saved.appliedIds.size() != 2) {
                    std::cerr << "FAILED: case 12, " << label << ": the save: " << saved.error.toStdString() << ", applied "
                              << saved.appliedIds.size() << "\n";
                    ++failed;
                    continue;
                }
                const std::string now = pdbNames(stick, track.pdbId);
                if (!gui::analysisInItsFolder(now, track.path) || fs::exists(onStick(stick.root, track.dat))) {
                    std::cerr << "FAILED: case 12, " << label << ": the analysis did not move\n";
                    ++failed;
                    continue;
                }
                const bool there = hasCueAt(cuesAt(stick, now), cue);
                if (there != repair) {
                    std::cerr << "FAILED: case 12, " << label << ": the files the rows name "
                              << (repair ? "lack the merged cue" : "still have the removed cue") << " (skipped: "
                              << saved.skippedIds.join(", ").toStdString() << "; notes: " << saved.notes.join(" | ").toStdString()
                              << ")\n";
                    ++failed;
                    continue;
                }
                bool disagrees = false;
                for (const auto &plus : infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)).readAll()) {
                    disagrees = disagrees
                        || (application::normalizedPathKey(stickPathOf(plus.filePath, stick.root)) == application::normalizedPathKey(track.path)
                            && hasCueAt(plus.cues, cue) != repair);
                }
                if (disagrees) {
                    std::cerr << "FAILED: case 12, " << label << ": exportLibrary.db's entry disagrees\n";
                    ++failed;
                    continue;
                }
                std::cout << "  " << label << ": OK\n";
            }
        }
        if (failed > 0) {
            std::cerr << "FAILED: case 12, " << failed << " of 4\n";
            return 1;
        }
        std::cout << "case 12 (a cue edit in the same save as the move) OK\n";
    }

    // 13. One song's set has a damaged .EXT (#551 review, M2): empty, as a
    //     pulled stick leaves it, or bytes with no path in them. The look
    //     says it cannot tell; in a save of two songs the other one moves,
    //     the damaged one stays where it is, named in the summary.
    // 15. A write of the save the stick did not take (#542, #551 review
    //     S5): the rows may name either set, so the old files stay.
    if (runs(15)) {
        const auto stick = testing::makeEngineChangeStick(few, "analysis_folder_15");
        const std::vector<Track> tracks = misplaced(stick, 1);
        const std::string prefix = pathToUtf8(stick.root);
        bool pdbWritten = false;
        infrastructure::setDurableStepFailureForTests([&](const std::string &path, infrastructure::DurableStep) {
            if (underPrefix(path, prefix) && path.find("export.pdb") != std::string::npos) {
                pdbWritten = true;
            }
            return 0;
        });
        std::size_t lost = 0;
        infrastructure::setFilesystemFlushForTests([&](const std::string &, std::error_code &error) {
            if (!pdbWritten) {
                return infrastructure::FilesystemFlush::Done;
            }
            ++lost;
            error = std::make_error_code(std::errc::io_error);
            return infrastructure::FilesystemFlush::Failed;
        });
        const Saved saved = moveThroughSave(stick, {fixOf(tracks[0])});
        infrastructure::setFilesystemFlushForTests({});
        infrastructure::setDurableStepFailureForTests({});
        std::cout << "  " << lost << " flush(es) lost; save " << (saved.result.error.isEmpty() ? "went through" : "failed")
                  << ", moved " << saved.change->unitsWritten() << "\n";
        if (lost == 0) {
            std::cerr << "FAILED: case 15: no flush was lost, so this proves nothing\n";
            return 1;
        }
        if (!fs::exists(onStick(stick.root, tracks[0].dat))) {
            std::cerr << "FAILED: case 15: the old analysis was removed after a lost flush (notes: "
                      << saved.result.notes.join(" | ").toStdString() << "; warning: " << saved.result.warning.toStdString()
                      << ")\n";
            return 1;
        }
        std::cout << "case 15 (a lost flush: the old analysis stays) OK\n";
    }

    // 16. Another program writes exportLibrary.db while the save waits for
    //     export.pdb (#514, #551 review M6): read after the commit, the
    //     library shows Seabass's rows through its own log, which is set
    //     aside afterwards. The other program's rows may name the old
    //     files, so they stay.
    if (runs(16)) {
        const auto stick = testing::makeEngineChangeStick(few, "analysis_folder_16");
        const std::vector<Track> tracks = misplaced(stick, 1);
        const fs::path pdb = stick.pioneer / "rekordbox" / "export.pdb";
        const fs::path library = pathFromUtf8(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(stick.pioneer)));
        // Theirs: the library as it was before the save, a playlist renamed.
        // Its rows name the old files.
        std::string theirs;
        {
            const fs::path copy = library.parent_path() / "theirs.db";
            fs::copy_file(library, copy);
            const std::string renamed = testing::oneLibrarySqlApart(
                pathToUtf8(copy), "UPDATE playlist SET name = 'theirs' WHERE playlist_id = (SELECT MIN(playlist_id) FROM playlist);", false);
            std::ifstream in(copy, std::ios::binary);
            theirs.assign(std::istreambuf_iterator<char>(in), {});
            in.close();
            fs::remove(copy);
            if (!renamed.empty() || theirs.empty()) {
                std::cerr << "FAILED: case 16: their copy of exportLibrary.db could not be made: " << renamed << "\n";
                return 1;
            }
        }
        std::atomic<bool> asked = false;
        std::atomic<bool> open = true;
        std::atomic<bool> wrote = false;
        // From a later change on, which writes export.pdb again, as in
        // #514's case 6: the move has written exportLibrary.db by then.
        std::atomic<bool> armed = false;
        const auto held = [&](const std::string &path) {
            const bool isPdb = armed && open && pathFromUtf8(path) == pdb;
            asked = asked || isPdb;
            return isPdb;
        };
        infrastructure::fileIsOpenForTesting() = held;
        infrastructure::fileIsUnreadableForTesting() = held;
        std::atomic<bool> stop = false;
        std::thread other([&] {
            while (!asked && !stop) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            if (asked) {
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                std::fstream out(library, std::ios::binary | std::ios::in | std::ios::out);
                out.write(theirs.data(), static_cast<std::streamsize>(theirs.size()));
                out.close();
                fs::resize_file(library, theirs.size());
                wrote = true;
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
            open = false;
        });
        Saved saved;
        saved.change = std::make_shared<gui::FixAnalysisFolderChange>(gui::pathToQString(stick.pioneer),
                                                                      std::vector<gui::AnalysisFolderFix>{fixOf(tracks[0])});
        const auto writesPdb = std::make_shared<ScriptedChange>("writes-pdb", pathToUtf8(pdb), [&](gui::SaveContext &) {
            armed = true;
            std::string bytes;
            {
                std::ifstream in(pdb, std::ios::binary);
                bytes.assign(std::istreambuf_iterator<char>(in), {});
            }
            return infrastructure::writeFileDurablyAtomic(pathToUtf8(pdb), bytes) ? gui::ChangeOutcome::success()
                                                                                    : gui::ChangeOutcome::failure("export.pdb not written");
        });
        saved.result = testing::saveChanges({std::shared_ptr<gui::PendingChange>(saved.change), writesPdb}, stick.pioneerPath(), {});
        stop = true;
        other.join();
        infrastructure::fileIsOpenForTesting() = nullptr;
        infrastructure::fileIsUnreadableForTesting() = nullptr;
        std::cout << "  the other program " << (wrote ? "wrote" : "did not write") << "; save "
                  << (saved.result.error.isEmpty() ? "went through" : "failed: " + saved.result.error.toStdString())
                  << ", moved " << saved.change->unitsWritten() << "\n";
        if (!wrote || !saved.result.error.isEmpty() || !saved.result.warning.contains(QStringLiteral("Another program changed"))) {
            std::cerr << "FAILED: case 16: not the save this is about (warning: " << saved.result.warning.toStdString() << ")\n";
            return 1;
        }
        if (!fs::exists(onStick(stick.root, tracks[0].dat))) {
            std::cerr << "FAILED: case 16: the old analysis was removed although another program wrote the library (notes: "
                      << saved.result.notes.join(" | ").toStdString() << ")\n";
            return 1;
        }
        if (!saved.result.notes.join(" ").contains(QStringLiteral("Another program changed the stick's library during this save"))) {
            std::cerr << "FAILED: case 16: the summary does not say why the old files stay: "
                      << saved.result.notes.join(" | ").toStdString() << "\n";
            return 1;
        }
        std::cout << "case 16 (another program wrote the library: the old analysis stays) OK\n";
    }

    // 18. Another program has an old analysis file open as the removal comes
    //     to it, and writes exportLibrary.db while Seabass waits (#551
    //     review, S15): the file waited for may go, the rest of the set stays.
    if (runs(18)) {
        const auto stick = testing::makeEngineChangeStick(few, "analysis_folder_18");
        const std::vector<Track> tracks = misplaced(stick, 1);
        const fs::path library = pathFromUtf8(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(stick.pioneer)));
        const fs::path oldDat = onStick(stick.root, tracks[0].dat);
        const fs::path oldExt = onStick(stick.root, sibling(tracks[0].dat, "EXT"));
        if (!fs::exists(oldExt)) {
            std::cerr << "FAILED: case 18: the fixture's set has no .EXT\n";
            return 1;
        }
        std::string theirs;
        {
            const fs::path copy = library.parent_path() / "theirs.db";
            fs::copy_file(library, copy);
            const std::string renamed = testing::oneLibrarySqlApart(
                pathToUtf8(copy), "UPDATE playlist SET name = 'theirs' WHERE playlist_id = (SELECT MIN(playlist_id) FROM playlist);", false);
            std::ifstream in(copy, std::ios::binary);
            theirs.assign(std::istreambuf_iterator<char>(in), {});
            in.close();
            fs::remove(copy);
            if (!renamed.empty() || theirs.empty()) {
                std::cerr << "FAILED: case 18: their copy of exportLibrary.db could not be made: " << renamed << "\n";
                return 1;
            }
        }
        std::atomic<bool> armed = false;
        std::atomic<bool> asked = false;
        std::atomic<bool> open = true;
        std::atomic<bool> wrote = false;
        gui::oldAnalysisRemovalForTesting() = [&](const std::string &file) {
            if (pathFromUtf8(file) == oldDat) {
                armed = true;
            }
        };
        const auto held = [&](const std::string &path) {
            const bool isDat = armed && open && pathFromUtf8(path) == oldDat;
            asked = asked || isDat;
            return isDat;
        };
        infrastructure::fileIsOpenForTesting() = held;
        infrastructure::fileIsUnreadableForTesting() = held;
        std::atomic<bool> stop = false;
        std::thread other([&] {
            while (!asked && !stop) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            if (asked) {
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                std::fstream out(library, std::ios::binary | std::ios::in | std::ios::out);
                out.write(theirs.data(), static_cast<std::streamsize>(theirs.size()));
                out.close();
                fs::resize_file(library, theirs.size());
                wrote = true;
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
            open = false;
        });
        const Saved saved = moveThroughSave(stick, {fixOf(tracks[0])});
        stop = true;
        other.join();
        infrastructure::fileIsOpenForTesting() = nullptr;
        infrastructure::fileIsUnreadableForTesting() = nullptr;
        gui::oldAnalysisRemovalForTesting() = nullptr;
        std::cout << "  the other program " << (wrote ? "wrote" : "did not write") << " in the wait; save "
                  << (saved.result.error.isEmpty() ? "went through" : "failed: " + saved.result.error.toStdString())
                  << ", moved " << saved.change->unitsWritten() << ", the old .DAT " << (fs::exists(oldDat) ? "stays" : "went") << "\n";
        if (!wrote || !saved.result.error.isEmpty() || saved.change->unitsWritten() != 1) {
            std::cerr << "FAILED: case 18: not the save this is about\n";
            return 1;
        }
        if (!fs::exists(oldExt)) {
            std::cerr << "FAILED: case 18: the old .EXT was removed after another program wrote the library in the wait (notes: "
                      << saved.result.notes.join(" | ").toStdString() << ")\n";
            return 1;
        }
        if (!saved.result.notes.join(" ").contains(QStringLiteral("Another program changed the stick's library during this save"))) {
            std::cerr << "FAILED: case 18: the summary does not say why the old files stay: "
                      << saved.result.notes.join(" | ").toStdString() << "\n";
            return 1;
        }
        std::cout << "case 18 (another program wrote the library while a removal waited) OK\n";
    }

    // 17. The repoints of a change that landed outlive the rollback of a
    //     later one, which closes the save's index (#551 review, S11); a
    //     change rolled back takes its own away, in both libraries.
    if (runs(17)) {
        const auto stick = testing::makeEngineChangeStick(few, "analysis_folder_17");
        const std::vector<Track> tracks = misplaced(stick, 2);
        const QString pioneer = QString::fromStdString(pathToUtf8(stick.pioneer));
        const std::string pdbFile = pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb");
        std::string contentId;
        for (const auto &row : infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)).readAll()) {
            if (application::normalizedPathKey(stickPathOf(row.filePath, stick.root)) == application::normalizedPathKey(tracks[0].path)) {
                contentId = row.sourceId;
            }
        }
        if (contentId.empty()) {
            std::cerr << "FAILED: case 17: the song has no exportLibrary.db row\n";
            return 1;
        }
        const auto key = [](const std::string &path) { return application::normalizedPathKey(path); };
        const auto names = [&](const std::vector<std::string> &files, const std::string &dat) {
            return std::any_of(files.begin(), files.end(), [&](const std::string &file) {
                return key(file).ends_with(key(dat));
            });
        };
        for (const bool landed : {true, false}) {
            const std::string label = landed ? "landed, then another rolled back" : "rolled back itself";
            const std::string elsewhere = tracks[1].dat;
            std::optional<std::string> pathAfter;
            std::vector<std::string> filesAfter;
            const auto repoint = [&](gui::SaveContext &ctx) {
                gui::sharedAnlzPathIndex(ctx, pioneer);
                gui::oneLibraryCueFiles(ctx, pathToUtf8(stick.pioneer), contentId);
                gui::analysisPathsRepointed(ctx, pioneer, {tracks[0].pdbId}, {std::stoll(contentId)}, elsewhere);
            };
            std::vector<std::shared_ptr<gui::PendingChange>> changes;
            changes.push_back(std::make_shared<ScriptedChange>("repoints", pdbFile, [&](gui::SaveContext &ctx) {
                repoint(ctx);
                if (!landed) {
                    throw infrastructure::engine::DamagedEngineRowError("a damaged row, for the test");
                }
                return gui::ChangeOutcome::success();
            }));
            if (landed) {
                changes.push_back(std::make_shared<ScriptedChange>("rolled-back", pdbFile, [&](gui::SaveContext &ctx) {
                    gui::sharedAnlzPathIndex(ctx, pioneer);
                    throw infrastructure::engine::DamagedEngineRowError("a damaged row, for the test");
                    return gui::ChangeOutcome::success();
                }));
            }
            changes.push_back(std::make_shared<ScriptedChange>("asks", pdbFile, [&](gui::SaveContext &ctx) {
                if (const auto *index = gui::sharedAnlzPathIndex(ctx, pioneer)) {
                    pathAfter = index->pathFor(tracks[0].pdbId);
                }
                filesAfter = gui::oneLibraryCueFiles(ctx, pathToUtf8(stick.pioneer), contentId);
                return gui::ChangeOutcome::success();
            }));
            const auto result = testing::saveChanges(changes, stick.pioneerPath(), {});
            if (!result.error.isEmpty()) {
                std::cerr << "FAILED: case 17, " << label << ": the save failed: " << result.error.toStdString() << "\n";
                return 1;
            }
            const std::string wanted = landed ? elsewhere : tracks[0].dat;
            if (!pathAfter || key(*pathAfter) != key(wanted)) {
                std::cerr << "FAILED: case 17, " << label << ": the index gives " << (pathAfter ? *pathAfter : std::string("nothing"))
                          << ", not " << wanted << "\n";
                return 1;
            }
            if (!names(filesAfter, wanted)) {
                std::cerr << "FAILED: case 17, " << label << ": OneLibrary's list does not give " << wanted << "\n";
                return 1;
            }
            std::cout << "  " << label << ": OK\n";
        }
        std::cout << "case 17 (repoints across a rollback) OK\n";
    }

    if (runs(13)) {
        for (const bool empty : {true, false}) {
            const std::string label = empty ? "an empty .EXT" : "an .EXT without a path";
            const auto stick = testing::makeEngineChangeStick(few, std::string("analysis_folder_13") + (empty ? "e" : "p"));
            const std::vector<Track> tracks = misplaced(stick, 2);
            const fs::path ext = onStick(stick.root, sibling(tracks[0].dat, "EXT"));
            if (!fs::exists(ext)) {
                std::cerr << "FAILED: case 13: the fixture's set has no .EXT\n";
                return 1;
            }
            testing::ownAnalysisFile(ext);  // not the fixture's, which it is a link to
            std::ofstream(ext, std::ios::binary | std::ios::trunc) << (empty ? "" : "PMAI not an analysis file at all");
            const auto look = gui::placeForAnalysis(pathToUtf8(stick.root), tracks[0].path, tracks[0].dat,
                                                    gui::libraryRowsNaming(pathToUtf8(stick.pioneer)));
            if (look.kind != gui::AnalysisFolderPlace::Kind::CannotTell) {
                std::cerr << "FAILED: case 13, " << label << ": the look does not say it cannot tell (" << look.why << ")\n";
                return 1;
            }
            const auto damagedBefore = setBytes(stick, tracks[0].dat);
            const Saved saved = moveThroughSave(stick, {fixOf(tracks[0]), fixOf(tracks[1])});
            if (!saved.result.error.isEmpty()) {
                std::cerr << "FAILED: case 13, " << label << ": the save failed: " << saved.result.error.toStdString() << "\n";
                return 1;
            }
            if (saved.change->unitsWritten() != 1 || saved.change->unitsSkipped() != 1
                || !gui::analysisInItsFolder(pdbNames(stick, tracks[1].pdbId), tracks[1].path)) {
                std::cerr << "FAILED: case 13, " << label << ": the other song did not move\n";
                return 1;
            }
            if (pdbNames(stick, tracks[0].pdbId) != tracks[0].dat || setBytes(stick, tracks[0].dat) != damagedBefore) {
                std::cerr << "FAILED: case 13, " << label << ": the damaged set did not stay as it was\n";
                return 1;
            }
            if (!saved.result.notes.join(QStringLiteral("\n")).contains(fixOf(tracks[0]).name)) {
                std::cerr << "FAILED: case 13, " << label << ": the summary does not name the song left\n";
                return 1;
            }
            std::cout << "  " << label << ": OK\n";
        }
        std::cout << "case 13 (a damaged .EXT leaves that song only) OK\n";
    }

    // 14. A copy at the new place with the same cue points is the same
    //     analysis only when all of it is (#551 review, M3): another beat
    //     grid, or a file the moving set lacks, is a conflict, which the
    //     row says, and a save without the DJ's choice leaves both.
    if (runs(14)) {
        for (const char variant : {'g', 'x', 'c', 'd'}) {
            const std::string label = variant == 'g' ? "another beat grid"
                : variant == 'x'                     ? "a .2EX only the copy has"
                : variant == 'c'                     ? "a hot cue 30 ms away (#551 review, M4)"
                                                     : "a hot cue 30 ms away in the .DAT's own list only (#551 review, S14)";
            const auto stick = testing::makeEngineChangeStick(few, std::string("analysis_folder_14") + variant);
            const Track track = misplaced(stick, 1).front();
            const std::string at = freePlaceOf(stick, track);
            const domain::CuePoint pad = freeHotCue(track);
            if (variant == 'c' || variant == 'd') {
                // The same hot cue on both, then nudged in the copy.
                std::vector<domain::CuePoint> cues = cuesAt(stick, track.dat);
                cues.push_back(pad);
                infrastructure::rekordbox::RekordboxCueWriter writer(pathToUtf8(stick.pioneer));
                writer.setWritesCueNames(true);
                assert(writer.writeCuesToAnalysisFile(track.dat, cues));
            }
            plantCopy(stick, track, at, nullptr);
            if (variant == 'c') {
                std::vector<domain::CuePoint> cues = cuesAt(stick, at);
                for (auto &cue : cues) {
                    if (cue.kind == pad.kind && cue.hotCueNumber == pad.hotCueNumber) {
                        cue.positionMs += 30.0;
                    }
                }
                infrastructure::rekordbox::RekordboxCueWriter writer(pathToUtf8(stick.pioneer));
                writer.setWritesCueNames(true);
                assert(writer.writeCuesToAnalysisFile(at, cues));
            } else if (variant == 'd') {
                // Only in the list older players read: the .EXT's stays.
                auto dat = infrastructure::rekordbox::AnlzFile::readRaw(pathToUtf8(onStick(stick.root, at)));
                bool nudged = false;
                for (auto &section : dat.sections) {
                    if (section.fourcc != 0x50434F42
                        || infrastructure::rekordbox::readU32BE(section.rawBytes, 12) != infrastructure::rekordbox::CueListTypeHot) {
                        continue;
                    }
                    auto entries = infrastructure::rekordbox::AnlzLegacyCueCodec::decodeCues(section.rawBytes);
                    for (auto &entry : entries) {
                        if (entry.hotCueNumber == static_cast<std::uint32_t>(pad.hotCueNumber)) {
                            entry = infrastructure::rekordbox::movedTo(entry, entry.timeMs + 30, entry.loopEndMs);
                            nudged = true;
                        }
                    }
                    section.rawBytes = infrastructure::rekordbox::AnlzLegacyCueCodec::encodeCues(entries, infrastructure::rekordbox::CueListTypeHot);
                }
                if (!nudged) {
                    std::cerr << "FAILED: case 14: the copy's .DAT has no hot cue list with the pad\n";
                    return 1;
                }
                std::ofstream(onStick(stick.root, at), std::ios::binary | std::ios::trunc) << dat.toBytes();
                const auto a = cuesAt(stick, at);
                const auto b = cuesAt(stick, track.dat);
                const bool same = a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](const auto &x, const auto &y) {
                    return x.kind == y.kind && x.hotCueNumber == y.hotCueNumber && std::fabs(x.positionMs - y.positionMs) < 0.5;
                });
                if (!same) {
                    std::cerr << "FAILED: case 14: the .EXT's cue points differ too, so this proves nothing\n";
                    return 1;
                }
            } else if (variant == 'g') {
                const fs::path dat = onStick(stick.root, at);
                std::string bytes = testing::fileBytes(dat);
                const auto grid = bytes.find("PQTZ");
                if (grid == std::string::npos || bytes.size() < grid + 24 + 8) {
                    std::cerr << "FAILED: case 14: the fixture's .DAT has no beat grid\n";
                    return 1;
                }
                // The first beat's time, 4 bytes after its number and tempo.
                bytes[grid + 24 + 7] = static_cast<char>(bytes[grid + 24 + 7] + 7);
                std::ofstream(dat, std::ios::binary | std::ios::trunc) << bytes;
            } else {
                const fs::path ours = onStick(stick.root, sibling(track.dat, "2EX"));
                const fs::path theirs = onStick(stick.root, sibling(at, "2EX"));
                if (!fs::exists(theirs)) {
                    std::cerr << "FAILED: case 14: the fixture's set has no .2EX\n";
                    return 1;
                }
                fs::remove(ours);
            }
            const auto look = gui::placeForAnalysis(pathToUtf8(stick.root), track.path, track.dat,
                                                    gui::libraryRowsNaming(pathToUtf8(stick.pioneer)));
            if (look.kind != gui::AnalysisFolderPlace::Kind::Conflict) {
                std::cerr << "FAILED: case 14, " << label << ": taken for the same analysis (" << look.why << ")\n";
                return 1;
            }
            const std::string says = variant == 'g' ? "beat grid"
                : variant == 'x'                    ? ".2EX"
                : variant == 'd'                    ? ".DAT's own cue points"
                                                    : std::string("hot cue ") + static_cast<char>('A' + pad.hotCueNumber - 1) + " is at";
            if (look.why.find(says) == std::string::npos) {
                std::cerr << "FAILED: case 14, " << label << ": the row does not say what differs: " << look.why << "\n";
                return 1;
            }
            const auto copyBefore = setBytes(stick, at);
            const Saved saved = moveThroughSave(stick, {fixOf(track)});
            if (!saved.result.error.isEmpty() || saved.change->unitsWritten() != 0 || setBytes(stick, at) != copyBefore
                || pdbNames(stick, track.pdbId) != track.dat) {
                std::cerr << "FAILED: case 14, " << label << ": a save without the DJ's choice replaced the copy\n";
                return 1;
            }
            std::cout << "  " << label << ": OK\n";
        }
        std::cout << "case 14 (the same analysis is all of it) OK\n";
    }

    std::cout << "analysis_folder_move_test OK\n";
    return 0;
}
