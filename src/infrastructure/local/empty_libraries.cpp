// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/empty_libraries.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <vector>

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/engine/engine_library_layout.hpp"
#include "infrastructure/onelibrary/empty_export_library.hpp"
#include "infrastructure/own_folder.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/empty_export_pdb.hpp"
#include "infrastructure/scratch_dir_guard.hpp"

namespace seabass::infrastructure::local
{

namespace
{

namespace fs = std::filesystem;

constexpr const char *BesideSuffix = ".seabass-new";
constexpr const char *NotThere = "The stick is not there any more. Plug it in again, then try again.";

// One side of the stick: the folder it gets, and what to call it.
struct Side
{
    fs::path folder;        // where it goes on the stick
    std::string shown;      // the folder as the user finds it, from the root
    fs::path scratch;       // where it was built
    fs::path beside() const { return folder.parent_path() / pathFromUtf8(pathToUtf8(folder.filename()) + BesideSuffix); }
};

Side rekordboxSide(const fs::path &root)
{
    return {root / "PIONEER" / "rekordbox", "PIONEER/rekordbox", {}};
}

Side engineSide(const fs::path &root)
{
    return {engine::engineLibraryPath(root), "Engine Library", {}};
}

std::string cannotLook(const std::string &shown, const std::error_code &error)
{
    return "Seabass could not look at \"" + shown + "\" on this stick (" + error.message()
           + "), so it creates nothing there. Plug the stick in again, then try again.";
}

// Files in `folder`, at any depth, and whether each may be one that a
// creation of ours put there: databases only, under their names or the
// one a file has while it is written.
struct FolderLook
{
    std::vector<fs::path> files;
    bool onlyDatabases = true;
    std::error_code error;
};

FolderLook lookThrough(const fs::path &folder)
{
    FolderLook look;
    for (fs::recursive_directory_iterator it(folder, look.error), end; !look.error && it != end;
         it.increment(look.error)) {
        const fs::file_status status = it->symlink_status(look.error);
        if (look.error) {
            break;
        }
        if (status.type() == fs::file_type::directory) {
            continue;
        }
        look.files.push_back(it->path());
        const std::string name = pathToUtf8(it->path().filename());
        if (status.type() != fs::file_type::regular
            || (name.find(".db") == std::string::npos && name.find("export.pdb") == std::string::npos)) {
            look.onlyDatabases = false;
        }
    }
    return look;
}

std::string whyNot(const Side &side, const std::vector<std::pair<fs::path, const char *>> &databases)
{
    for (const auto &[file, what] : databases) {
        const Looked looked = lookAt(file);
        if (looked.cannotTell()) {
            return cannotLook(side.shown, looked.error);
        }
        if (!looked.notThere()) {
            return std::string("This stick already has ") + what
                   + ". Seabass creates new libraries only on a stick that has none.";
        }
    }
    const Looked folder = lookAt(side.folder);
    if (folder.cannotTell()) {
        return cannotLook(side.shown, folder.error);
    }
    if (!folder.notThere()) {
        const FolderLook look = folder.isFolder() ? lookThrough(side.folder) : FolderLook{};
        if (look.error) {
            return cannotLook(side.shown, look.error);
        }
        if (!folder.isFolder() || !look.files.empty()) {
            return "This stick has \"" + side.shown
                   + "\", but no library Seabass can open in it. If you do not need what is in there, delete it, then "
                     "create the libraries.";
        }
    }
    const Looked beside = lookAt(side.beside());
    const std::string besideShown = side.shown + BesideSuffix;
    if (beside.cannotTell()) {
        return cannotLook(besideShown, beside.error);
    }
    if (!beside.notThere()) {
        const FolderLook look = beside.isFolder() ? lookThrough(side.beside()) : FolderLook{};
        if (look.error) {
            return cannotLook(besideShown, look.error);
        }
        if (!beside.isFolder() || !look.onlyDatabases) {
            return "This stick has \"" + besideShown
                   + "\" with files in it that Seabass did not put there. Move them somewhere else, then create the "
                     "libraries.";
        }
    }
    return {};
}

[[noreturn]] void throwNotWritten(const std::string &shown, const std::error_code &error, const std::string &said)
{
    if (meansNoRoom(error)) {
        throw std::runtime_error("The stick is full, so the libraries could not be created. Free some space on it, "
                                 "then try again.");
    }
    throw std::runtime_error("\"" + shown + "\" could not be written on the stick"
                             + (said.empty() ? std::string() : " (" + said + ")")
                             + ". It may be write protected or unplugged. Check it, then try again.");
}

// A folder's rename. On Windows a scanner that reads a file just written
// keeps its folder from being renamed for a moment.
std::error_code renameFolder(const fs::path &from, const fs::path &to)
{
    std::error_code ec;
    fs::rename(from, to, ec);
#ifdef _WIN32
    const auto until = std::chrono::steady_clock::now() + ReplaceRetryFor;
    for (std::error_code gone; ec && fs::exists(from, gone) && std::chrono::steady_clock::now() < until;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        fs::rename(from, to, ec);
    }
#endif
    return ec;
}

void flushFolderOf(const fs::path &entry, const std::string &shown)
{
    std::error_code error;
    if (!fsyncDirectoryContaining(pathToUtf8(entry), &error)) {
        throwNotWritten(shown, error, error.message());
    }
}

// The stick being written to, as it was looked at first: no folder is made
// at its place once it was pulled (#308).
struct Stick
{
    fs::path root;
    paths::FolderIdentity folder = paths::folderIdentityOf(root);
};

void makeOnStick(const fs::path &folder, const Stick &stick, const std::string &shown)
{
    std::error_code ec;
    if (!paths::makeFolderOnStick(folder, stick.root, ec, &stick.folder)) {
        throwNotWritten(shown, ec, ec.message());
    }
}

// The built folder, onto the stick beside its place.
void copyBeside(const Side &side, const Stick &stick)
{
    const fs::path to = side.beside();
    makeOnStick(to, stick, side.shown);
    for (const fs::directory_entry &entry : fs::recursive_directory_iterator(side.scratch)) {
        const fs::path target = to / fs::relative(entry.path(), side.scratch);
        if (entry.is_directory()) {
            makeOnStick(target, stick, side.shown);
            continue;
        }
        forgetWhyNotWritten();
        if (!copyFileDurablyAtomic(pathToUtf8(entry.path()), pathToUtf8(target))) {
            throwNotWritten(side.shown, lastDurableWriteFailure(), whyNotWritten());
        }
    }
    flushFolderOf(to, side.shown);
}

void noteStep(const std::string &step)
{
    if (const auto &told = emptyLibrariesStepForTesting()) {
        told(step);
    }
}

void buildRekordbox(const fs::path &folder, const EmptyLibrariesChoice &choice, const std::string &day)
{
    fs::create_directories(folder);
    const std::string pdb = rekordbox::emptyExportPdb(day);
    std::ofstream out(folder / "export.pdb", std::ios::binary);
    out.write(pdb.data(), static_cast<std::streamsize>(pdb.size()));
    out.close();
    if (!out) {
        throw std::runtime_error("The new library could not be built on this computer. Its disk may be full.");
    }
    if (choice.oneLibrary) {
        onelibrary::createEmptyExportLibrary(pathToUtf8(folder / "exportLibrary.db"), day);
    }
}

}  // namespace

std::function<void(const std::string &step)> &emptyLibrariesStepForTesting()
{
    static std::function<void(const std::string &)> step;
    return step;
}

std::string whyNoEmptyLibraries(const std::string &stickRoot)
{
    const fs::path root = pathFromUtf8(stickRoot);
    const Looked stick = lookAt(root);
    if (!stick.isFolder()) {
        return NotThere;
    }
    const Side rekordbox = rekordboxSide(root);
    if (std::string why = whyNot(rekordbox, {{rekordbox.folder / "export.pdb", "a rekordbox library"},
                                             {rekordbox.folder / "exportLibrary.db", "a rekordbox library"}});
        !why.empty()) {
        return why;
    }
    const Side engine = engineSide(root);
    return whyNot(engine, {{engine::engineMainDatabasePath(root), "an Engine library"},
                           {engine.folder / engine::MainDbName, "an Engine library"}});
}

EmptyLibrariesResult createEmptyLibraries(const std::string &stickRoot, const EmptyLibrariesChoice &choice,
                                          const std::string &day, application::ProgressReporter &reporter,
                                          const application::CancellationToken &cancel)
{
    EmptyLibrariesResult result;
    if (!choice.deviceLibrary && !choice.engine) {
        result.errorMessage = "Nothing was picked to create.";
        return result;
    }
    if (choice.oneLibrary && !choice.deviceLibrary) {
        result.errorMessage = "OneLibrary is only created together with DeviceLibrary.";
        return result;
    }
    // Which folder this is comes first: one that is no stick, or takes the
    // stick's place from here on, gets nothing.
    const fs::path root = pathFromUtf8(stickRoot);
    const Stick stick{root};
    if (std::error_code ec; !stick.folder.known || !paths::isStickRoot(root, ec)) {
        result.errorMessage = NotThere;
        return result;
    }
    if ((result.errorMessage = whyNoEmptyLibraries(stickRoot)); !result.errorMessage.empty()) {
        return result;
    }
    noteStep("looked");

    std::vector<Side> sides;
    std::vector<fs::path> named;  // renamed into place by this run
    bool madePioneer = false;
    // The stick as it was: what got its name goes back beside it first, so
    // that a removal cut short leaves no half library under a real name.
    // Says what is still there, empty when nothing is.
    const auto takeBack = [&]() -> std::string {
        std::string left;
        if (!(paths::folderIdentityOf(root) == stick.folder)) {
            // The stick went, and what is at its place now may be another
            // one, with a library of its own: nothing is removed there.
            for (const Side &side : sides) {
                const bool wasNamed = std::find(named.begin(), named.end(), side.folder) != named.end();
                left += (left.empty() ? "\"" : ", \"") + side.shown + (wasNamed ? "\"" : std::string(BesideSuffix) + "\"");
            }
            return result.stickWritten && !left.empty()
                       ? "The stick is not there any more, so nothing was removed from it. It may still have " + left + "."
                       : std::string();
        }
        for (const Side &side : sides) {
            std::error_code ec;
            const bool wasNamed = std::find(named.begin(), named.end(), side.folder) != named.end();
            if (wasNamed && renameFolder(side.folder, side.beside())) {
                left += (left.empty() ? "\"" : ", \"") + side.shown + "\"";
                continue;
            }
            fs::remove_all(side.beside(), ec);
            if (ec) {
                left += (left.empty() ? "\"" : ", \"") + side.shown + BesideSuffix + "\"";
            }
        }
        if (madePioneer) {
            std::error_code ec;
            fs::remove(root / "PIONEER", ec);  // only while it is empty
        }
        return left.empty() ? left : left + " could not be removed from the stick again.";
    };

    reporter.start("Creating the libraries", 3);
    try {
        const ScratchDirGuard scratch{makeOwnFolder(fs::temp_directory_path(), "seabass-empty-libraries-")};
        std::optional<std::uint64_t> sequence;
        if (choice.deviceLibrary) {
            Side side = rekordboxSide(root);
            side.scratch = scratch.path / "PIONEER" / "rekordbox";
            buildRekordbox(side.scratch, choice, day);
            // Told to the Engine library, or a player offers to import this
            // empty library over it (#42).
            const auto state = engine::readRekordboxImportState({}, pathToUtf8(scratch.path / "PIONEER"));
            if (!state.hasRekordboxLibrary || !state.error.empty()) {
                throw std::runtime_error("The new rekordbox library could not be read back. " + state.error);
            }
            sequence = state.librarySequence;
            sides.push_back(std::move(side));
        }
        if (choice.engine) {
            Side side = engineSide(root);
            side.scratch = scratch.path / "Engine Library";
            const auto made = engine::EngineLibraryCreator::create(
                pathToUtf8(side.scratch), {}, choice.engineSchema, {}, application::NullProgressReporter::instance(),
                cancel, sequence);
            if (made.cancelled) {
                throw application::OperationCancelled();
            }
            if (!made.errorMessage.empty()) {
                throw std::runtime_error(made.errorMessage);
            }
            result.importNotRecorded = sequence.has_value() && !made.rekordboxImportRecorded;
            sides.push_back(std::move(side));
        }
        reporter.tick(1);
        if (cancel.cancelled()) {
            throw application::OperationCancelled();
        }

        result.stickWritten = true;
        noteStep("built");
        for (const Side &side : sides) {
            std::error_code ec;
            if (side.folder.parent_path() != root && lookAt(side.folder.parent_path()).notThere()) {
                makeOnStick(side.folder.parent_path(), stick, side.shown);
                madePioneer = true;
                flushFolderOf(side.folder.parent_path(), side.shown);
            }
            fs::remove_all(side.beside(), ec);  // an earlier run's
            if (ec) {
                throwNotWritten(side.shown + BesideSuffix, ec, ec.message());
            }
            copyBeside(side, stick);
        }
        noteStep("copied");
        reporter.tick(2);
        // The last moment a Cancel still stops it.
        if (cancel.cancelled()) {
            throw application::OperationCancelled();
        }

        if (const std::string why = whyNoEmptyLibraries(stickRoot); !why.empty()) {
            throw std::runtime_error(why);
        }
        for (const Side &side : sides) {
            std::error_code ec;
            // Empty folders in the way go. A file that came there since the
            // last look stays, and its folder with it.
            if (lookAt(side.folder).isFolder()) {
                std::vector<fs::path> folders{side.folder};
                for (const auto &entry : fs::recursive_directory_iterator(side.folder)) {
                    if (entry.symlink_status().type() == fs::file_type::directory) {
                        folders.push_back(entry.path());
                    }
                }
                for (auto it = folders.rbegin(); it != folders.rend(); ++it) {
                    fs::remove(*it, ec);
                    if (ec) {
                        throwNotWritten(side.shown, ec, ec.message());
                    }
                }
            }
            if ((ec = renameFolder(side.beside(), side.folder))) {
                throwNotWritten(side.shown, ec, ec.message());
            }
            named.push_back(side.folder);
            flushFolderOf(side.folder, side.shown);
            noteStep("renamed " + side.shown);
        }
        // A read copy or a remembered scan of what was here before is stale.
        for (const Side &side : sides) {
            for (const fs::path &file : lookThrough(side.folder).files) {
                const std::string path = pathToUtf8(file);
                if (isExportPdbPath(path) || isEngineDbPath(path)) {
                    noteAnalysisFileWritten(path);
                }
            }
        }
        reporter.tick(3);
        reporter.finish();
    } catch (const application::OperationCancelled &) {
        const std::string left = takeBack();
        result.cancelled = left.empty();
        if (!left.empty()) {
            result.errorMessage = "Stopped at your request. " + left + " Delete it before you try again.";
        }
    } catch (const std::exception &e) {
        const std::string left = takeBack();
        result.errorMessage = e.what();
        if (!left.empty()) {
            result.errorMessage += " " + left;
        }
    }
    return result;
}

}  // namespace seabass::infrastructure::local
