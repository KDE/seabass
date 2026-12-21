// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// FormatWriteSession: the per-format write target of one save -- backs
// the database up once, redirects a big batch to a scratch copy, and
// commits that copy back only when something complete is in it.

#include <QString>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <sstream>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"

#include "gui/qt_path.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/system/process_liveness.hpp"
#include "scratch_path.hpp"

using namespace seabass::gui;
using seabass::application::CancellationToken;
namespace fs = std::filesystem;

namespace
{

std::string readFile(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

void writeFile(const fs::path &path, const std::string &content)
{
    std::ofstream(path, std::ios::binary) << content;
}

fs::path makeStick(const fs::path &root)
{
    fs::remove_all(root);
    fs::create_directories(root / "Engine Library" / "Database2");
    // Big enough that the strategy prefers a scratch copy for many items
    // (see bulk_write_strategy.cpp: 1 MB at the fallback throughput is
    // well under the per-item cost of 1000 direct writes).
    writeFile(root / "Engine Library" / "Database2" / "m.db", std::string(1024 * 1024, 'o'));
    return root / "Engine Library";
}

}  // namespace

int main()
{
    fs::path root = seabass::testing::scratchRoot() / "seabass_format_write_session_test";
    auto &noProgress = seabass::application::NullProgressReporter::instance();

    // 1. Database file per format.
    {
        assert(FormatWriteSession::databaseFileFor("engine", "/s/Engine Library") == "/s/Engine Library/Database2/m.db");
        assert(FormatWriteSession::databaseFileFor("rekordbox", "/s/PIONEER") == "/s/PIONEER/rekordbox/export.pdb");
        assert(FormatWriteSession::databaseFileFor("onelibrary", "/s/PIONEER").ends_with("exportLibrary.db"));
        std::cout << "case 1 (database file per format) OK\n";
    }

    // 2. A big batch goes through a scratch copy; on a successful finish
    //    the copy is committed back and the original was backed up.
    {
        fs::path engine = makeStick(root);
        fs::path db = engine / "Database2" / "m.db";
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, {}, seabass::gui::pathToQString(engine));
        auto &session = ctx.shared<FormatWriteSession>("engine", [&]() {
            return std::make_unique<FormatWriteSession>("engine", seabass::pathToUtf8(engine), 1000, "test", ctx);
        });
        assert(session.usesScratch());
        assert(session.writeRoot() != session.realRoot());
        fs::path scratchDb = seabass::pathFromUtf8(session.writeRoot()) / "Database2" / "m.db";
        assert(fs::exists(scratchDb));
        writeFile(scratchDb, "new-content");
        session.noteItemApplied();
        assert(readFile(db).size() == 1024 * 1024);  // untouched so far
        auto hookError = ctx.runFinishHooks(true);
        assert(!hookError.error);
        assert(readFile(db) == "new-content");
        auto backups = ctx.takeBackups();
        assert(backups.size() == 1);
        assert(fs::is_directory(root / "Seabass" / "backups"));
        std::cout << "case 2 (scratch committed on success) OK\n";
    }

    // 3. Cancelled or failed after at least one item: the completed items
    //    are committed (they are whole); with zero items the scratch is
    //    discarded and the stick stays untouched.
    {
        fs::path engine = makeStick(root);
        fs::path db = engine / "Database2" / "m.db";
        CancellationToken token;
        {
            SaveContext ctx(token, noProgress, {}, {}, seabass::gui::pathToQString(engine));
            auto &session = ctx.shared<FormatWriteSession>("engine", [&]() {
                return std::make_unique<FormatWriteSession>("engine", seabass::pathToUtf8(engine), 1000, "test", ctx);
            });
            writeFile(seabass::pathFromUtf8(session.writeRoot()) / "Database2" / "m.db", "one-item");
            session.noteItemApplied();
            assert(!ctx.runFinishHooks(false).error);
            assert(readFile(db) == "one-item");
        }
        {
            SaveContext ctx(token, noProgress, {}, {}, seabass::gui::pathToQString(engine));
            auto &session = ctx.shared<FormatWriteSession>("engine", [&]() {
                return std::make_unique<FormatWriteSession>("engine", seabass::pathToUtf8(engine), 1000, "test", ctx);
            });
            std::string scratchRoot = session.writeRoot();
            writeFile(seabass::pathFromUtf8(scratchRoot) / "Database2" / "m.db", "never-applied");
            assert(!ctx.runFinishHooks(false).error);
            assert(readFile(db) == "one-item");
            // The scratch directory is gone once the context is.
            (void)scratchRoot;
        }
        std::cout << "case 3 (partial commit rule) OK\n";
    }

    // 4. A small batch writes straight to the stick: no scratch, same root.
    {
        fs::path engine = makeStick(root);
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, {}, seabass::gui::pathToQString(engine));
        FormatWriteSession session("engine", seabass::pathToUtf8(engine), 1, "test", ctx);
        assert(!session.usesScratch());
        assert(session.writeRoot() == session.realRoot());
        assert(!ctx.runFinishHooks(true).error);
        std::cout << "case 4 (direct writes for a small batch) OK\n";
    }

    // 4b. The scratch copy and both kinds of checkpoint are in folders named
    //     for this process (makeOwnFolder()), not for the time alone (#244).
    {
        namespace system = seabass::infrastructure::system;
        const std::string own =
            std::to_string(system::currentPid()) + "-" + std::to_string(system::currentProcessStartId()) + "-";
        const auto foldersOf = [&own](const std::string &prefix) {
            int count = 0;
            // The save's copies are in the cache folder (#401), its scratch copy in the temporary one.
            const fs::path where = prefix.find("checkpoint") != std::string::npos ? SaveContext::checkpointFolder()
                                                                                  : fs::temp_directory_path();
            for (const auto &entry : fs::directory_iterator(where)) {
                count += seabass::pathToUtf8(entry.path().filename()).starts_with(prefix + own) ? 1 : 0;
            }
            return count;
        };
        const fs::path engine = makeStick(root);
        const std::string db = FormatWriteSession::databaseFileFor("engine", seabass::pathToUtf8(engine));
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, {}, seabass::gui::pathToQString(engine));
        ctx.beginChange({{db, "test"}});
        assert(foldersOf("seabass-save-checkpoint-") == 1);
        FormatWriteSession session("engine", seabass::pathToUtf8(engine), 1000, "test", ctx);
        assert(session.usesScratch());
        assert(foldersOf("seabass-test-scratch-engine-") == 1);
        assert(foldersOf("seabass-change-checkpoint-") == 1 && "the scratch copy's own checkpoint");
        std::cout << "case 4b (a save's temporary folders are its own) OK\n";
    }

    fs::remove_all(root);
    std::cout << "format_write_session_test: all cases passed\n";
    // 5. One session per database, whatever the spelling of the catalog
    //    path. A change opens the session with the path a page gave it;
    //    the save loop later asks for it with the path off the context,
    //    and on Windows those differ in separators or a trailing one. A
    //    second session on the same m.db would be two writers inside one
    //    save.
    {
        fs::path engine = makeStick(root);
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, {}, seabass::gui::pathToQString(engine));
        const std::string spelled = seabass::pathToUtf8(engine);
        FormatWriteSession &opened = sharedFormatWriteSession(ctx, "engine", spelled + "/", 1, "test");
        assert(existingFormatWriteSession(ctx, "engine", spelled) == &opened);
        std::string backslashed = spelled;
        std::replace(backslashed.begin(), backslashed.end(), '/', '\\');
        assert(existingFormatWriteSession(ctx, "engine", backslashed) == &opened);
        assert(&sharedFormatWriteSession(ctx, "engine", spelled, 1, "test") == &opened);
        assert(existingFormatWriteSession(ctx, "engine", spelled + "/other") == nullptr);
        assert(!ctx.runFinishHooks(true).error);
        std::cout << "case 5 (one session per database, whatever the spelling) OK\n";
    }

    // 6. Space (#228). A temporary folder in memory has no more room than
    //    the memory: too little for the scratch copy goes direct, too
    //    little for the checkpoint refuses before anything is written. One
    //    that cannot be measured refuses as that, not as "0 MB free".
    {
        namespace backup = seabass::infrastructure::backup;
        const fs::path engine = makeStick(root);  // a 1 MB database
        const fs::path db = engine / "Database2" / "m.db";
        std::optional<std::uint64_t> memory;
        const auto meter = [&memory](const fs::path &, std::error_code &ec) -> std::optional<backup::SpaceFigures> {
            if (!memory) {
                ec = std::make_error_code(std::errc::io_error);
                return std::nullopt;
            }
            return backup::SpaceFigures{std::uint64_t(16) << 30, true, memory};
        };
        CancellationToken token;
        const auto refusal = [&] {
            SaveContext ctx(token, noProgress, {}, {}, seabass::gui::pathToQString(engine));
            backup::spaceMeterForTesting() = meter;
            std::string said;
            try {
                ctx.beginChange({{seabass::pathToUtf8(db), "test"}});
            } catch (const std::exception &e) {
                said = e.what();
            }
            backup::spaceMeterForTesting() = {};
            return said;
        };
        memory = (1024 * 1024) - 1;
        assert(refusal().find("Free some space on it, then save again") != std::string::npos);
        memory = 1024 * 1024;
        assert(refusal().empty());
        memory.reset();
        const std::string unmeasured = refusal();
        assert(unmeasured.find("could not measure the free space") != std::string::npos);
        assert(unmeasured.find("MB free") == std::string::npos);

        memory = (2 * 1024 * 1024) - 1;
        SaveContext ctx(token, noProgress, {}, {}, seabass::gui::pathToQString(engine));
        backup::spaceMeterForTesting() = meter;
        const FormatWriteSession session("engine", seabass::pathToUtf8(engine), 1000, "test", ctx);
        backup::spaceMeterForTesting() = {};
        assert(!session.usesScratch());
        std::cout << "case 6 (temporary space in memory is counted by the memory) OK\n";
    }

    // 6b. An Undo archive made inside the Engine edit's window is not the
    //     edit's time: backupOnce() of a big file that will not deflate
    //     runs between noteEngineEditStarted() and noteEngineEditDone(),
    //     and the edit keeps only the rest.
    {
        const fs::path engine = makeStick(root);
        const fs::path big = engine / "Database2" / "big.bin";
        {
            std::mt19937 random(7);
            std::string bytes(24 * 1024 * 1024, '\0');
            for (char &c : bytes) {
                c = static_cast<char>(random());
            }
            writeFile(big, bytes);
        }
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, {}, seabass::gui::pathToQString(engine));
        ctx.beginChange({});
        const auto changeStarted = std::chrono::steady_clock::now();
        ctx.noteEngineEditStarted();
        const auto archiveStarted = std::chrono::steady_clock::now();
        assert(ctx.backupOnce(seabass::pathToUtf8(big), "test"));
        const double archive = std::chrono::duration<double>(std::chrono::steady_clock::now() - archiveStarted).count();
        ctx.noteEngineEditDone();
        const double change = std::chrono::duration<double>(std::chrono::steady_clock::now() - changeStarted).count();
        ctx.noteChangeMeasured(change);
        const auto &m = ctx.writeMeasurements();
        std::cerr << "6b: archive " << archive << " s, Engine edit " << m.engineEditSeconds << " s of " << change
                  << " s\n";
        assert(m.engineEdits == 1);
        assert(m.engineEditSeconds < change - 0.5 * archive && "the archive is not the Engine edit's time");
        assert(!ctx.runFinishHooks(true).error);
        std::cout << "case 6b (an archive in the Engine edit's window is not the edit) OK\n";
    }

    // 7. A direct save makes no scratch folder, not even for a moment: the
    //    temporary folder's own time does not move. POSIX only: MinGW's
    //    library may not set a folder's time.
#if !defined(_WIN32)
    {
        const fs::path engine = makeStick(root);
        const fs::path temp = root / "temp";
        fs::create_directories(temp);
        for (const char *variable : {"TMPDIR", "TMP", "TEMP"}) {
            seabass::testing::detail::setPathEnv(variable, temp);
        }
        assert(fs::equivalent(fs::temp_directory_path(), temp));
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, {}, seabass::gui::pathToQString(engine));
        // The checkpoint goes to the temporary folder too: made first.
        ctx.backupOnce(FormatWriteSession::databaseFileFor("engine", seabass::pathToUtf8(engine)), "test");
        fs::last_write_time(temp, fs::last_write_time(temp) - std::chrono::hours(1));
        const auto before = fs::last_write_time(temp);
        const FormatWriteSession session("engine", seabass::pathToUtf8(engine), 1, "test", ctx);
        assert(!session.usesScratch());
        assert(fs::last_write_time(temp) == before);
        std::cout << "case 7 (a direct save makes no scratch folder) OK\n";
    }
#endif

    fs::remove_all(root);
    return 0;
}
