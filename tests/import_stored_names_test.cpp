// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #494: macOS lists an accented name on FAT32 and exFAT decomposed, and the
// stick stores it composed (#489). What Track Import writes into the libraries
// is the name the stick stores: of a file taken where it is, and of the folder
// a copy goes into.
//
// Alone, the names are decomposed on the disk, and sameEntryForTesting answers
// for macOS. Given a real FAT32 or exFAT volume on a Mac as its argument
// (tests/macos_on_volume.sh), they are written composed there and macOS lists
// them its way.

#include <QCoreApplication>
#include <QString>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/track_import_prepare.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/local/empty_libraries.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/stored_name.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"

#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

#include "both_accent_forms.hpp"
#include "engine_change_fixture.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << std::endl;
    failures += ok ? 0 : 1;
}

const std::string FolderComposed = "Bj\xc3\xb6rk";
const std::string FolderDecomposed = "Bjo\xcc\x88rk";
const std::string NameComposed = "J\xc3\xb3ga.wav";
const std::string NameDecomposed = "Jo\xcc\x81ga.wav";

// As the libraries' readers give a file: with the system's own separators.
std::string asRead(fs::path file)
{
    return pathToUtf8(file.make_preferred());
}

void writeWav(const fs::path &file, std::uint32_t frames, std::int16_t mark)
{
    fs::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary);
    const auto u32 = [&](std::uint32_t v) { out.write(reinterpret_cast<const char *>(&v), 4); };
    const auto u16 = [&](std::uint16_t v) { out.write(reinterpret_cast<const char *>(&v), 2); };
    out << "RIFF";
    u32(36 + frames * 2);
    out << "WAVEfmt ";
    u32(16);
    u16(1);
    u16(1);
    u32(44100);
    u32(88200);
    u16(2);
    u16(16);
    out << "data";
    u32(frames * 2);
    std::vector<std::int16_t> samples(frames, 0);
    samples[0] = mark;
    out.write(reinterpret_cast<const char *>(samples.data()), static_cast<std::streamsize>(frames * 2));
}

PreparedImport offer(const fs::path &root, const fs::path &offered)
{
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(root));
    ImportRequest request;
    request.offered = {pathToUtf8(offered)};
    request.rekordboxPath = pathToQString(root / "PIONEER");
    request.enginePath = pathToQString(root / "Engine Library");
    request.date = "2026-12-26";
    return prepareTrackImport(request, application::CancellationToken{});
}

std::vector<std::shared_ptr<ImportTrackChange>> importsOf(const PreparedImport &prepared)
{
    std::vector<std::shared_ptr<ImportTrackChange>> out;
    for (const auto &change : prepared.staged.changes) {
        if (auto import = std::dynamic_pointer_cast<ImportTrackChange>(change)) {
            out.push_back(std::move(import));
        }
    }
    return out;
}

// `onVolume`: the names are the real volume's and macOS answers for them.
void run(const fs::path &root, bool onVolume)
{
    // What the names are written as. macOS stores either composed.
    const std::string folder = onVolume ? FolderComposed : FolderDecomposed;
    const std::string name = onVolume ? NameComposed : NameDecomposed;
    const fs::path file = root / "Music" / pathFromUtf8(folder) / pathFromUtf8(name);
    writeWav(file, 44100, 1);
    fs::create_directories(root / "PIONEER");  // which makes it a stick
    const auto created = infrastructure::local::createEmptyLibraries(
        pathToUtf8(root), {}, "2026-12-26", application::NullProgressReporter::instance(), application::CancellationToken::none());
    check(created.errorMessage.empty(), "the stick has empty libraries " + created.errorMessage);

    // On a Mac's own disk the stored name opens the file as it is, and there
    // is no second name to make, or to take away: that would be the file.
    const bool secondName = !onVolume && testing::holdsBothAccentForms(root);
    // Off a Mac the stored name is made to open the file once the walk has
    // listed the folder and asks for it: a second name of the same file.
    const fs::path stored = root / "Music" / pathFromUtf8(FolderComposed);
    if (!onVolume) {
        infrastructure::sameEntryForTesting = [file, stored, secondName](const fs::path &, const fs::path &) {
            if (secondName) {
                std::error_code there;
                fs::create_directories(stored, there);
                fs::create_hard_link(file, stored / pathFromUtf8(NameComposed), there);
                if (there) {  // FAT32 and exFAT have no links: a copy does
                    fs::copy_file(file, stored / pathFromUtf8(NameComposed), there);
                }
            }
            return true;
        };
    }
    if (!onVolume) {
        // A Mac that lists two names it opens as one: what it read may be the
        // other file, so this one gets no row.
        infrastructure::doubtAboutNameForTesting = [](const fs::path &path) {
            return path.filename() == pathFromUtf8(NameComposed) ? infrastructure::nameTroubleCode(infrastructure::NameTrouble::Twins)
                                                                 : std::error_code();
        };
        const PreparedImport doubted = offer(root, file);
        check(importsOf(doubted).empty() && doubted.notImported.size() == 1
                  && doubted.notImported[0].why.find("cannot tell them apart") != std::string::npos,
              "one of two names a Mac takes for one is left out, and why: "
                  + (doubted.notImported.empty() ? std::string("taken") : doubted.notImported[0].why));
        infrastructure::doubtAboutNameForTesting = nullptr;
        if (secondName) {
            fs::remove_all(stored);
        }
    }

    // Taken where it is. On the volume offered as its folder too, so by what
    // the walk of it says; elsewhere only the listed name opens the file.
    PreparedImport prepared = offer(root, onVolume ? root / "Music" : file);
    auto imports = importsOf(prepared);
    check(prepared.refusal.empty() && imports.size() == 1 && imports[0]->inPlace(), "taken where it is " + prepared.refusal
              + (prepared.notImported.empty() ? std::string() : prepared.notImported[0].why));
    const std::string wanted = "/Music/" + FolderComposed + "/" + NameComposed;
    if (imports.size() == 1) {
        check(imports[0]->track().stickPath == wanted, "staged under the stored name: " + imports[0]->track().stickPath);
        const SaveLoopResult saved =
            testing::saveChanges({imports[0]}, pathToQString(root / "PIONEER"), pathToQString(root / "Engine Library"));
        check(saved.error.isEmpty(), "saved " + saved.error.toStdString());
        const std::string whole = asRead(root / pathFromUtf8(wanted.substr(1)));
        const std::string pioneer = pathToUtf8(root / "PIONEER");
        const auto lists = [&](const std::vector<domain::Track> &tracks, const std::string &library, const std::string &path) {
            check(tracks.size() == 1 && tracks[0].filePath == path,
                  library + " has the stored name: " + (tracks.empty() ? std::string("no row") : tracks[0].filePath));
        };
        lists(infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readAll(), "export.pdb", whole);
        lists(infrastructure::onelibrary::OneLibraryReader(pioneer).readAll(), "OneLibrary", whole);
        // An Engine row has a folder that is there as the disk spells it
        // (engineRelativePath()). A Mac's own disk has it decomposed, and
        // only sameEntryForTesting says that it stores another name;
        // asListed() below is what such a disk really does.
        lists(infrastructure::engine::LibdjinteropEngineReader(pathToUtf8(root / "Engine Library")).readAll(), "Engine",
              onVolume || secondName ? whole : asRead(file));
        check(fs::exists(file), "the file is there");
    }
    if (!onVolume) {
        if (secondName) {
            fs::remove_all(stored);
        }
        infrastructure::sameEntryForTesting = [](const fs::path &, const fs::path &) { return true; };
    }

    // A copy goes into the folder that is there, by its stored name.
    writeWav(root / "Contents" / "UnknownArtist" / pathFromUtf8(folder) / "there.wav", 50000, 2);
    const fs::path computer = testing::scratchRoot() / "import_stored_names_computer" / pathFromUtf8(FolderComposed);
    writeWav(computer / "new.wav", 60000, 3);
    prepared = offer(root, computer / "new.wav");
    imports = importsOf(prepared);
    check(imports.size() == 1 && !imports[0]->inPlace(), "copied from the computer " + prepared.refusal);
    if (imports.size() == 1) {
        check(imports[0]->track().stickPath == "/Contents/UnknownArtist/" + FolderComposed + "/new.wav",
              "the copy's folder by its stored name: " + imports[0]->track().stickPath);
    }

    // The computer has the name decomposed: read by that, copied and listed
    // composed.
    const fs::path decomposed = testing::scratchRoot() / "import_stored_names_computer" / "plain" / pathFromUtf8(NameDecomposed);
    writeWav(decomposed, 70000, 4);
    prepared = offer(root, decomposed);
    imports = importsOf(prepared);
    check(imports.size() == 1 && imports[0]->sourceFile() == pathToUtf8(decomposed), "read by its own name " + prepared.refusal);
    if (imports.size() == 1) {
        const SaveLoopResult saved =
            testing::saveChanges({imports[0]}, pathToQString(root / "PIONEER"), pathToQString(root / "Engine Library"));
        const std::string whole = asRead(root / "Contents" / "UnknownArtist" / "plain" / pathFromUtf8(NameComposed));
        check(saved.error.isEmpty() && testing::fileBytes(pathFromUtf8(whole)) == testing::fileBytes(decomposed),
              "copied under the composed name " + saved.error.toStdString());
        int listed = 0;
        for (const auto &tracks :
             {infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(root / "PIONEER")).readAll(),
              infrastructure::onelibrary::OneLibraryReader(pathToUtf8(root / "PIONEER")).readAll(),
              infrastructure::engine::LibdjinteropEngineReader(pathToUtf8(root / "Engine Library")).readAll()}) {
            for (const auto &track : tracks) {
                listed += track.filePath == whole ? 1 : 0;
            }
        }
        check(listed == 3, "and listed under it in every library");
    }
}

// Nothing made up: a disk that lists a name as it stores it, as a Mac's own
// and every disk off a Mac. The three libraries have that name, all the same.
void asListed(const fs::path &root)
{
    check(!infrastructure::listsNamesDecomposed(root), "this disk lists names as it stores them");
    const fs::path file = root / "Music" / pathFromUtf8(FolderDecomposed) / pathFromUtf8(NameDecomposed);
    writeWav(file, 44100, 5);
    fs::create_directories(root / "PIONEER");
    const auto created = infrastructure::local::createEmptyLibraries(
        pathToUtf8(root), {}, "2026-12-26", application::NullProgressReporter::instance(), application::CancellationToken::none());
    check(created.errorMessage.empty(), "as listed: the stick has empty libraries " + created.errorMessage);
    const PreparedImport prepared = offer(root, root / "Music");
    const auto imports = importsOf(prepared);
    check(imports.size() == 1 && imports[0]->inPlace(), "as listed: taken where it is " + prepared.refusal);
    if (imports.size() != 1) {
        return;
    }
    const SaveLoopResult saved =
        testing::saveChanges({imports[0]}, pathToQString(root / "PIONEER"), pathToQString(root / "Engine Library"));
    check(saved.error.isEmpty(), "as listed: saved " + saved.error.toStdString());
    const std::string pioneer = pathToUtf8(root / "PIONEER");
    for (const auto &tracks : {infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readAll(),
                               infrastructure::onelibrary::OneLibraryReader(pioneer).readAll(),
                               infrastructure::engine::LibdjinteropEngineReader(pathToUtf8(root / "Engine Library")).readAll()}) {
        check(tracks.size() == 1 && tracks[0].filePath == asRead(file),
              "as listed: in the library under the disk's name: " + (tracks.empty() ? std::string("no row") : tracks[0].filePath));
    }
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    testing::sandboxSeabassHome(testing::scratchRoot() / "import_stored_names_home");
    testing::sandboxSettings(testing::scratchRoot() / "import_stored_names_config");
    QCoreApplication app(argc, argv);
    if (argc > 1) {
        const fs::path volume = argv[1];
        check(infrastructure::listsNamesDecomposed(volume), "the volume is FAT32 or exFAT on a Mac");
        fs::create_directories(volume / "stick");
        run(volume / "stick", true);
        return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    const fs::path scratch = testing::scratchRoot() / "import_stored_names";
    fs::remove_all(scratch);
    fs::create_directories(scratch / "stick");
    // As on a Mac: the composed name opens the entry listed decomposed.
    run(scratch / "stick", false);
    infrastructure::sameEntryForTesting = {};
    fs::create_directories(scratch / "stick as listed");
    asListed(scratch / "stick as listed");
    fs::remove_all(scratch);
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
