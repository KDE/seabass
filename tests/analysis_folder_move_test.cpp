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

#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "application/path_key.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/analysis_folder_move.hpp"
#include "gui/edit/changes/fix_analysis_folder_change.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_builder.hpp"
#include "infrastructure/rekordbox/anlz_byte_source.hpp"
#include "infrastructure/rekordbox/anlz_path_index.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "scratch_path.hpp"

// After the OneLibrary headers: it brings sqlite3.h.
#include "engine_change_fixture.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using seabass::pathFromUtf8;
using seabass::pathToUtf8;

namespace
{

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
    const std::string relative = fs::weakly_canonical(pathFromUtf8(file)).lexically_relative(fs::weakly_canonical(root)).generic_string();
    assert(!relative.empty() && !relative.starts_with("..") && "the reader's path is on the stick");
    return "/" + relative;
}

// A track with a row in both libraries, its analysis files there and in a
// folder other than the one its path gives.
struct Track
{
    std::string path;  // "/Contents/..."
    std::string dat;  // as the rows name it
    std::uint32_t pdbId = 0;
    std::vector<domain::CuePoint> cues;
};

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
            || !datsSeen.insert(row.analysisFile).second) {
            continue;
        }
        found.push_back({path, row.analysisFile, static_cast<std::uint32_t>(std::stoul(row.sourceId)), row.cues});
        if (found.size() == wanted) {
            break;
        }
    }
    assert(found.size() == wanted && "the fixture has tracks whose analysis is in another path's folder");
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

    // 1. The two setters: a row of each library pointed at another
    //    analysis path, read back by the readers that know nothing of the
    //    writers; export.pdb refuses a path of another length.
    if (runs(1)) {
        const auto stick = testing::makeEngineChangeStick(fixture, "analysis_folder_1");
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
        const auto stick = testing::makeEngineChangeStick(fixture, "analysis_folder_2");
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

    std::cout << "analysis_folder_move_test OK\n";
    return 0;
}
