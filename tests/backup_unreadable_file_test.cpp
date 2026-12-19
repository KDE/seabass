// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A file the backup cannot examine is not a file that was absent (#238).
//
// A save notes a file it is about to create as "absent", so Undo removes
// it again. The same note for a file that IS there but cannot be looked
// at would have Undo delete the DJ's file. libstdc++ on Windows (MinGW)
// answers "no such file" for a file whose folder and itself are denied,
// with no error, so fs::exists() cannot tell the two apart; the store asks
// existsAsWindowsSaysIt() (#217) and refuses.
//
// The unreadable case is built as in pending_deletion_unreadable_test:
// a deny ACE on the folder and the file on Windows, no search permission
// on the folder elsewhere. Where the environment still resolves the file
// (running as root), the test says so and exits 77 rather than passing
// having tested nothing.

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/paths/absence_check.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

using namespace seabass::infrastructure::backup;
using seabass::pathToUtf8;
namespace fs = std::filesystem;

namespace
{

#ifdef _WIN32
void icacls(const fs::path &p, const std::wstring &args)
{
    _wsystem((L"icacls \"" + p.wstring() + L"\" " + args + L" >nul").c_str());
}
#endif

void lockOut(const fs::path &dir, const fs::path &file)
{
#ifdef _WIN32
    icacls(dir, L"/deny *S-1-1-0:(RX)");
    icacls(file, L"/deny *S-1-1-0:(R)");
#else
    std::error_code ec;
    fs::permissions(dir, fs::perms::none, fs::perm_options::replace, ec);
#endif
}

void letIn(const fs::path &dir, const fs::path &file)
{
#ifdef _WIN32
    icacls(dir, L"/remove:d *S-1-1-0");
    icacls(file, L"/remove:d *S-1-1-0");
#else
    std::error_code ec;
    fs::permissions(dir, fs::perms::owner_all, fs::perm_options::replace, ec);
#endif
}

template<typename F>
bool throws(F &&call)
{
    try {
        call();
    } catch (const std::exception &e) {
        std::cout << "  refused: " << e.what() << "\n";
        return true;
    }
    return false;
}

}  // namespace

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "seabass_backup_unreadable_file_test";
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path locked = root / "stick" / "PIONEER" / "locked";
    const fs::path hidden = locked / "ANLZ0000.DAT";
    const fs::path plain = root / "stick" / "PIONEER" / "plain.pdb";
    fs::create_directories(locked);
    std::ofstream(hidden) << "dj analysis";
    std::ofstream(plain) << "catalog";

    FilesystemBackupStore store(pathToUtf8(root / "backups"));
    const auto record = store.backup({pathToUtf8(plain)}, "first");

    lockOut(locked, hidden);
    std::error_code probe;
    const bool seen = seabass::infrastructure::existsAsWindowsSaysIt(hidden, probe);
    if (!probe) {
        letIn(locked, hidden);
        std::cerr << "this environment still resolves a file it was denied access to (exists=" << seen
                  << "), so the unreadable case cannot be built here. Not reporting a pass.\n";
        fs::remove_all(root, ec);
        return 77;
    }

    // Each of these would, on MinGW before the fix, record the file as
    // absent (or skip it) and say nothing.
    const bool noteRefused = throws([&] { store.recordAbsent(record.id, {pathToUtf8(hidden)}); });
    const bool backupAbsentRefused =
        throws([&] { store.backup({pathToUtf8(plain)}, "second", {pathToUtf8(hidden)}); });
    const bool addRefused = throws([&] { store.addToArchive(record.id, {pathToUtf8(plain)}, {pathToUtf8(hidden)}); });
    const bool backupRefused = throws([&] { store.backup({pathToUtf8(hidden)}, "third"); });
    // A moved note whose `to` cannot be looked at: undo must say so, not take
    // it for gone (and not report the rollback complete).
    store.recordMoved(record.id, pathToUtf8(root / "stick" / "PIONEER" / "moved-away.mp3"), pathToUtf8(hidden), 11);
    const bool movedRestoreRefused = !store.restore(record.id);
    const std::string movedError = store.lastRestoreError();
    letIn(locked, hidden);

    assert(fs::exists(hidden) && "the file is still on the stick");
    assert(noteRefused && "recordAbsent must not note a file it could not examine as absent");
    assert(backupAbsentRefused && "backup() must refuse an unexaminable file listed as absent");
    assert(addRefused && "addToArchive() must refuse an unexaminable file listed as absent");
    assert(backupRefused && "backup() must not skip an unexaminable file as if absent");

    assert(movedRestoreRefused && "restore must not go on past a moved note it could not examine");
    assert(movedError.find("could not tell whether") != std::string::npos && movedError.find("restore again") != std::string::npos
           && "the restore error says it could not be told, not that the file is gone");

    fs::remove_all(root, ec);
    std::cout << "backup_unreadable_file_test passed\n";
    return 0;
}
