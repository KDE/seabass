// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The look before an import (#461): the playlist files of the offered
// folders found, read and resolved, the import plan asked about their
// tracks, the stick's playlists of the same names read; and the model the
// dialog shows it in. On a copy of the anonymized fixture stick; the
// audio is made here.

#include <QCoreApplication>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "application/ports/cancellation_token.hpp"
#include "engine_change_fixture.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "gui/edit/playlist_import_look.hpp"
#include "gui/playlist_import_model.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;

namespace
{

void write(const fs::path &file, const std::string &text)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << text;
}

// Silence of `seconds` with one differing sample, so that no two are the
// same bytes.
void wav(const fs::path &file, std::uint32_t seconds, std::int16_t mark)
{
    fs::create_directories(file.parent_path());
    testing::writeSilentWav(file, 44100, seconds);
    std::fstream out(file, std::ios::binary | std::ios::in | std::ios::out);
    out.seekp(44);
    out.write(reinterpret_cast<const char *>(&mark), sizeof mark);
}

ImportRequest requestFor(const testing::EngineChangeStick &stick, std::vector<std::string> offered)
{
    ImportRequest request;
    request.offered = std::move(offered);
    request.rekordboxPath = stick.pioneerPath();
    request.enginePath = stick.enginePath();
    return request;
}

const PlaylistImportRow &rowNamed(const PlaylistImportSection &section, const std::string &name)
{
    for (const PlaylistImportRow &row : section.rows()) {
        if (row.wantedName == name) {
            return row;
        }
    }
    std::cerr << "no row " << name << "\n";
    assert(false);
    std::abort();
}

const PlaylistImportMember &memberEnding(const PlaylistImportRow &row, const std::string &end)
{
    for (const PlaylistImportMember &member : row.members) {
        if (member.path.ends_with(end)) {
            return member;
        }
    }
    std::cerr << "no member " << end << " in " << row.wantedName << "\n";
    assert(false);
    std::abort();
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: playlist_import_look_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    QCoreApplication app(argc, argv);
    testing::sandboxSeabassHome(testing::scratchRoot() / "playlist_import_look_home");
    const testing::EngineChangeStick stick = testing::makeEngineChangeStick(pathFromUtf8(argv[1]), "playlist_import_look_stick");
    const fs::path computer = testing::scratchRoot() / "playlist_import_look_computer";
    fs::remove_all(computer);
    const application::CancellationToken never;

    // The folder: three playlist files of three formats, one in a
    // subfolder; a track outside it; a track whose bytes the stick has.
    const fs::path crate = computer / "Crate";
    wav(crate / "a.wav", 1, 1);
    wav(crate / "b.wav", 1, 2);
    wav(crate / "Sub" / "c.wav", 1, 3);
    wav(computer / "Outside" / "o.wav", 2, 4);
    wav(crate / "same.wav", 1, 5);
    wav(stick.root / "Contents" / "Kept" / "same on stick.wav", 1, 5);
    write(crate / "One.m3u", "a.wav\nb.wav\n../Outside/o.wav\n");
    write(crate / "Sub" / "Two.m3u8", "#EXTM3U\nc.wav\n" + pathToUtf8(crate / "a.wav") + "\nmissing.wav\n");
    write(crate / "Three.pls", "[playlist]\nFile1=b.wav\nFile2=same.wav\nNumberOfEntries=2\nVersion=2\n");

    // 1. Found, read, resolved and planned.
    {
        PlaylistImportLook look = lookForPlaylists(requestFor(stick, {pathToUtf8(crate)}), never);
        assert(look.refusal.empty() && look.playlistFiles.size() == 3 && look.section);
        const PlaylistImportSection &section = *look.section;
        assert(section.rows().size() == 3);
        // Top level first, a subfolder's after.
        assert(section.rows()[2].wantedName == "Two");
        const PlaylistImportRow &one = rowNamed(section, "One");
        const PlaylistImportRow &two = rowNamed(section, "Two");
        const PlaylistImportRow &three = rowNamed(section, "Three");
        assert(one.ticked && two.ticked && three.ticked);
        assert(one.members.size() == 3 && two.members.size() == 2 && three.members.size() == 2);
        assert(two.problems.size() == 1);
        // Every member answered by the plan; the outside one too, unticked.
        const PlaylistImportMember &outside = memberEnding(one, "o.wav");
        assert(outside.outsideFolder && !outside.ticked && outside.plan);
        assert(outside.plan->verdict == domain::ImportVerdict::Import && !outside.plan->inPlace);
        assert(memberEnding(one, "a.wav").plan->verdict == domain::ImportVerdict::Import);
        // The bytes the stick has: on the stick already.
        const PlaylistImportMember &same = memberEnding(three, "same.wav");
        assert(same.plan && same.plan->verdict == domain::ImportVerdict::AlreadyOnStick);
        assert(same.plan->existingPath.ends_with("same on stick.wav"));
        assert(section.counts().outsideFolder == 1 && section.counts().outsideTicked == 0);
        // Nothing clashes with the fixture's playlists: ready as it is.
        assert(section.ready());
        std::cout << "case 1 (m3u, m3u8 and pls found, resolved and planned; outside unticked) OK\n";

        // 2. The model: ticks and the outside box.
        PlaylistImportModel model;
        model.setLook(std::move(look.section));
        assert(model.count() == 3 && model.ready() && model.outsideCount() == 1 && !model.outsideTicked());
        assert(model.outsideBytes() == static_cast<qint64>(fs::file_size(computer / "Outside" / "o.wav")));
        const QModelIndex first = model.index(0);
        assert(model.data(first, PlaylistImportModel::WantedNameRole).toString() == QLatin1String("One"));
        assert(model.data(first, PlaylistImportModel::OutsideRole).toInt() == 1);
        model.setOutsideTicked(true);
        assert(model.outsideTicked() && model.section()->counts().outsideTicked == 1);
        assert(model.setTicked(0, false) && !model.data(first, PlaylistImportModel::TickedRole).toBool());
        // One unticked: its outside track is not asked about.
        assert(model.outsideCount() == 0 && model.outsideBytes() == 0);
        assert(model.setTicked(0, true) && model.outsideCount() == 1);
        assert(!model.setAnswer(0, 1) && !model.setTicked(7, true));
        std::cout << "case 2 (the model: ticks, the outside box and its bytes) OK\n";
    }

    // 3. A folder on the stick: its tracks are used where they are.
    {
        const fs::path onStick = stick.root / "Contents" / "Crate2";
        wav(onStick / "x.wav", 1, 6);
        write(onStick / "Here.m3u", "x.wav\n");
        const PlaylistImportLook look = lookForPlaylists(requestFor(stick, {pathToUtf8(onStick)}), never);
        assert(look.refusal.empty() && look.section && look.section->rows().size() == 1);
        const PlaylistImportMember &x = memberEnding(look.section->rows()[0], "x.wav");
        assert(x.plan && x.plan->verdict == domain::ImportVerdict::Import && x.plan->inPlace);
        assert(look.section->rows()[0].ticked && !look.section->rows()[0].nothingToAdd);
        std::cout << "case 3 (a folder on the stick: in place) OK\n";
    }

    // 4. A playlist named as one the stick has asks; the model answers.
    {
        std::string taken;
        for (const auto &node : playlistPathsIn("rekordbox", stick.pioneerPath().toStdString()).nodes) {
            if (node.titles.size() == 1 && !node.folder && node.titles[0].find_first_of("/\\:*?\"<>|") == std::string::npos) {
                taken = node.titles[0];
                break;
            }
        }
        assert(!taken.empty() && "the fixture has a top-level playlist");
        const fs::path crate3 = computer / "Crate3";
        wav(crate3 / "d.wav", 1, 7);
        write(crate3 / (taken + ".m3u"), "d.wav\n");
        PlaylistImportLook look = lookForPlaylists(requestFor(stick, {pathToUtf8(crate3)}), never);
        assert(look.section && look.section->rows().size() == 1);
        assert(look.section->rows()[0].stickName == taken && !look.section->ready());
        PlaylistImportModel model;
        model.setLook(std::move(look.section));
        assert(model.data(model.index(0), PlaylistImportModel::ClashRole).toBool() && !model.ready());
        assert(model.setAnswer(0, 2) && model.ready());
        assert(model.data(model.index(0), PlaylistImportModel::NameRole).toString() == QString::fromStdString(taken + " (2)"));
        std::cout << "case 4 (a stick playlist of that name asks; answered, ready) OK\n";
    }

    // 5. No playlist file: no section, and the plan is not asked.
    {
        const PlaylistImportLook look = lookForPlaylists(requestFor(stick, {pathToUtf8(computer / "Outside")}), never);
        assert(look.refusal.empty() && look.playlistFiles.empty() && !look.section);
        std::cout << "case 5 (no playlist file: nothing to show) OK\n";
    }

    // 6. Cancelled while the look reads the stick: it stops.
    {
        application::CancellationToken cancel;
        bool stopped = false;
        try {
            (void)lookForPlaylists(requestFor(stick, {pathToUtf8(crate)}), cancel,
                                   [&](const ImportProgress &) { cancel.cancel(); });
        } catch (const application::OperationCancelled &) {
            stopped = true;
        }
        assert(stopped);
        std::cout << "case 6 (cancelled during the look: stops) OK\n";
    }

    // 7. Another Seabass task writing the stick (its lock held): the look
    //    does not read it half written, and says so.
    {
        auto held = infrastructure::backup::acquireStickLocks(
            {infrastructure::backup::backupDirForCatalogPath(pathToUtf8(stick.pioneer))});
        const PlaylistImportLook look = lookForPlaylists(requestFor(stick, {pathToUtf8(crate)}), never);
        assert(!look.refusal.empty() && !look.section && look.playlistFiles.size() == 3);
        std::cout << "case 7 (the stick locked by a writer: refused, not read) OK\n";
    }

    // 8. A playlist of that name in one library only, OneLibrary or
    //    Engine: it clashes all the same.
    for (const char *library : {"onelibrary", "engine"}) {
        const std::string name = std::string("Only in ") + library;
        const gui::SaveLoopResult saved = testing::saveChanges(
            {std::make_shared<CreatePlaylistChange>(stick.pioneerPath(), stick.enginePath(), name,
                                                    QStringList{QString::fromLatin1(library)})},
            stick.pioneerPath(), stick.enginePath());
        assert(saved.error.isEmpty());
        const fs::path folder = computer / ("Crate " + std::string(library));
        wav(folder / "e.wav", 1, library[0] == 'o' ? 8 : 9);
        write(folder / (name + ".m3u"), "e.wav\n");
        PlaylistImportLook look = lookForPlaylists(requestFor(stick, {pathToUtf8(folder)}), never);
        assert(look.refusal.empty() && look.section && look.section->rows().size() == 1);
        const PlaylistImportRow &row = look.section->rows()[0];
        if (row.stickName != name || look.section->ready()) {
            std::cerr << "case 8: no clash with the " << library << "-only playlist\n";
            assert(false);
        }
        std::cout << "case 8 (a playlist only in " << library << ": asks) OK\n";
    }

    // 9. A playlist that names itself and one through a link onto the
    //    stick: the first is a problem, not a loop; the second is answered
    //    by the plan, which knows the file by its place on the stick.
    {
        const fs::path folder = computer / "Crate5";
        wav(folder / "f.wav", 1, 10);
        write(folder / "Self.m3u", "f.wav\nSelf.m3u\n");
#ifndef _WIN32
        fs::create_directory_symlink(stick.root / "Contents" / "Crate2", computer / "to the stick");
        write(folder / "Linked.m3u", "../to the stick/x.wav\n");
#endif
        const PlaylistImportLook look = lookForPlaylists(requestFor(stick, {pathToUtf8(folder)}), never);
        assert(look.refusal.empty() && look.section);
        const PlaylistImportRow &self = rowNamed(*look.section, "Self");
        assert(self.members.size() == 1 && self.problems.size() == 1);
        assert(self.problems[0].match == domain::EntryMatch::NestedPlaylist);
#ifndef _WIN32
        const PlaylistImportRow &linked = rowNamed(*look.section, "Linked");
        assert(linked.members.size() == 1);
        // The plan has the file by its place on the stick, the playlist by
        // the link: matched all the same, and it is the stick's own file.
        const PlaylistImportMember &throughLink = linked.members[0];
        if (!throughLink.outsideFolder || !throughLink.plan
            || !(throughLink.plan->verdict == domain::ImportVerdict::AlreadyOnStick
                 || (throughLink.plan->verdict == domain::ImportVerdict::Import && throughLink.plan->inPlace))) {
            std::cerr << "case 9: the member through a link onto the stick has no answer, or not the stick's file\n";
            assert(false);
        }
        fs::remove(computer / "to the stick");
#endif
        std::cout << "case 9 (a playlist naming itself; one through a link onto the stick) OK\n";
    }

    // 10. A library on the stick that cannot be read: refused, never "no
    //     clash".
    {
        const testing::EngineChangeStick broken =
            testing::makeEngineChangeStick(pathFromUtf8(argv[1]), "playlist_import_look_broken");
        write(broken.engine / "Database2" / "m.db", "not a database");
        const PlaylistImportLook look = lookForPlaylists(requestFor(broken, {pathToUtf8(crate)}), never);
        assert(!look.refusal.empty() && !look.section);
        fs::remove_all(broken.root);
        std::cout << "case 10 (a library that cannot be read: refused) OK\n";
    }

    // 11. A stick Seabass never wrote (no Seabass/backups): looked at
    //     without the lock, and nothing made on it (a read-only or a full
    //     stick can be looked at).
    {
        const testing::EngineChangeStick fresh =
            testing::makeEngineChangeStick(pathFromUtf8(argv[1]), "playlist_import_look_fresh");
        const fs::path backups = pathFromUtf8(infrastructure::backup::backupDirForCatalogPath(pathToUtf8(fresh.pioneer)));
        fs::remove_all(backups);
        const PlaylistImportLook look = lookForPlaylists(requestFor(fresh, {pathToUtf8(crate)}), never);
        assert(look.refusal.empty() && look.section && look.section->rows().size() == 3);
        if (fs::exists(backups)) {
            std::cerr << "case 11: the look made " << pathToUtf8(backups) << "\n";
            assert(false);
        }
        fs::remove_all(fresh.root);
        std::cout << "case 11 (a stick without Seabass's folder: looked at, nothing made) OK\n";
    }

    // 12. The backups folder there, the lock file not to be opened (a
    //     folder in its way): refused in words, not the lock's own message.
    {
        const testing::EngineChangeStick blocked =
            testing::makeEngineChangeStick(pathFromUtf8(argv[1]), "playlist_import_look_blocked");
        const std::string backups = infrastructure::backup::backupDirForCatalogPath(pathToUtf8(blocked.pioneer));
        fs::remove_all(pathFromUtf8(backups));
        fs::create_directories(pathFromUtf8(infrastructure::backup::writeLockPathForBackupDir(backups)));
        const PlaylistImportLook look = lookForPlaylists(requestFor(blocked, {pathToUtf8(crate)}), never);
        assert(!look.section);
        if (look.refusal
            != "Seabass could not open its lock file on the stick, so the stick's playlists were not read: the stick "
               "may be read only or full. Check that the stick is connected and can be written to, then drop the "
               "folder again.") {
            std::cerr << "case 12: refusal \"" << look.refusal << "\"\n";
            assert(false);
        }
        fs::remove_all(blocked.root);
        std::cout << "case 12 (the lock file cannot be opened: refused in words) OK\n";
    }

    // 13. A member the plan has no answer for: not a track of the row,
    //     shown as not found beside the entries whose file is missing.
    {
        const fs::path folder = computer / "Crate6";
        wav(folder / "g.wav", 1, 11);
        wav(folder / "h.wav", 1, 12);
        write(folder / "Half.m3u", "g.wav\nh.wav\nnot there.wav\n");
        PlaylistImportLook look = lookForPlaylists(requestFor(stick, {pathToUtf8(folder)}), never);
        assert(look.refusal.empty() && look.section && look.section->rows().size() == 1);
        assert(look.section->rows()[0].members.size() == 2 && look.section->rows()[0].members[1].plan);
        const std::optional<domain::ImportPlanEntry> gPlan = look.section->rows()[0].members[0].plan;
        look.section->takePlanAnswers([&](const std::string &path) -> std::optional<domain::ImportPlanEntry> {
            return path.ends_with("h.wav") ? std::nullopt : gPlan;
        });
        PlaylistImportModel model;
        model.setLook(std::move(look.section), {});
        const QModelIndex row = model.index(0);
        if (model.data(row, PlaylistImportModel::TracksRole).toInt() != 1
            || model.data(row, PlaylistImportModel::NotFoundRole).toInt() != 2) {
            std::cerr << "case 13: tracks " << model.data(row, PlaylistImportModel::TracksRole).toInt() << ", not found "
                      << model.data(row, PlaylistImportModel::NotFoundRole).toInt() << "\n";
            assert(false);
        }
        std::cout << "case 13 (a member without an answer: shown as not found) OK\n";
    }

    fs::remove_all(computer);
    fs::remove_all(stick.root);
    std::cout << "playlist_import_look_test OK\n";
    return 0;
}
