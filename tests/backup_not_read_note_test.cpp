// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A backup that could not read the whole stick notes what it did not get
// (#484), in SEABASS-SALVAGE.txt, where Seabass 1.0 does not look. A
// restore then knows a log the backup missed from one that came later. A
// note that does not parse, or is not of the backup's last run, is no note.

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>

#include "application/use_cases/backup_stick.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/stick_backup/not_read_note.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "scratch_path.hpp"

using namespace seabass::application;
using namespace seabass::infrastructure::stick_backup;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void expect(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << std::endl;
    failures += ok ? 0 : 1;
}

void writeFile(const fs::path &path, const std::string &content)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << content;
}

// Paths with the three characters the manifest escapes come back as they were,
// and anything else in the note's place is no note.
void noteText()
{
    NotReadNote note;
    note.createdAtUnix = 1'767'000'000;
    note.files = {"PIONEER/rekordbox/exportLibrary.db-wal", "Contents/tab\there", "Contents/line\nend",
                  "Contents/back\\slash", "Contents/seabass-not-read\t1\t5"};
    note.places = {"Contents/a folder", ""};
    const std::string text = "Some words for people first.\nPARTIAL  x\n\n" + serializeNotReadNote(note);
    const std::optional<NotReadNote> back = parseNotReadNote(text);
    expect(back && back->files == note.files && back->places == note.places && back->createdAtUnix == note.createdAtUnix,
           "a note reads back as it was written, tabs, line ends and backslashes in paths too");
    expect(text.find("tab\there") == std::string::npos && text.find("line\nend") == std::string::npos,
           "a tab or a line end in a path is escaped");

    NotReadNote some;
    some.files = {"Engine Library/Database2/m.db"};
    some.places = {"PIONEER/USBANLZ"};
    expect(some.names("Engine Library/Database2/m.db") && !some.names("Engine Library/Database2/m.db-wal"),
           "a note names a file it lists, and no other");
    expect(some.names("PIONEER/USBANLZ/P001/a.DAT") && some.names("PIONEER/USBANLZ") && !some.names("PIONEER/USBANLZ2/x"),
           "a note names what is in a place it lists, and nothing beside it");
    expect(note.names("anything at all"), "a place with no name is the whole stick");

    const std::string good = serializeNotReadNote(some);
    const auto broken = [&good](const std::string &from, const std::string &to) {
        std::string text = good;
        const std::size_t at = text.find(from);
        assert(at != std::string::npos);
        return text.replace(at, from.size(), to);
    };
    const std::pair<std::string, std::string> cases[] = {
        {"no end line", broken("end\n", "")},
        {"cut short in a line", good.substr(0, good.size() - 6)},
        {"an escape the manifest does not have", broken("m.db", "m\\x.db")},
        {"a backslash at the end of a path", broken("m.db", "m.db\\")},
        {"a raw tab in a path", broken("m.db", "m\t.db")},
        {"a line of another kind", broken("place\t", "folder\t")},
        {"a line with no tab", broken("place\t", "place ")},
        {"a file with no name", broken("Engine Library/Database2/m.db", "")},
        {"a time that is no number", broken("\t1\t0", "\t1\tnow")},
        {"another version", broken("\t1\t0", "\t2\t0")},
        {"two notes", good + good},
        {"no note at all", "PARTIAL  x\n"},
    };
    for (const auto &[what, text] : cases) {
        expect(!parseNotReadNote(text), "no note: " + what);
    }
}

struct Fixture
{
    fs::path root = seabass::testing::scratchRoot() / "backup-not-read-note";
    fs::path stick = root / "stick";
    fs::path archive = root / "backups" / "STICK.zip";
    BackupStickOptions options;

    Fixture()
    {
        fs::remove_all(root);
        writeFile(stick / "Contents" / "a.mp3", std::string(9'000, 'a'));
        writeFile(stick / "Contents" / "b.mp3", std::string(8'000, 'b'));
        writeFile(stick / "PIONEER" / "rekordbox" / "exportLibrary.db", std::string(4'000, 'o'));
        options.stickRoot = stick;
        options.archivePath = archive;
        options.stickIdentifier = "uuid-STICK";
        options.stickLabel = "STICK";
        options.chunkSize = 2'000;
    }
    ~Fixture()
    {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    std::optional<NotReadNote> note() const
    {
        PosixArchiveFile file(archive, PosixArchiveFile::OpenMode::ReadOnly);
        const auto reader = Zip64Reader::tryOpen(file);
        assert(reader);
        const auto manifest = BackupManifest::parse(reader->readEntryToString(*reader->findEntry(ManifestEntryName)));
        assert(manifest);
        return notReadNoteOf(*reader, *manifest);
    }
};

// What a backup notes, on a first run and on an update.
void backupNotes()
{
    {
        Fixture f;
        assert(BackupStick::execute(f.options).status == BackupOutcomeStatus::Complete);
        expect(!f.note(), "a complete backup has no note");
    }
    {
        Fixture f;
        f.options.readLimitForTesting = [](const std::string &path) {
            return path == "Contents/b.mp3" ? std::optional<std::uint64_t>(10) : std::nullopt;
        };
        BackupStick::execute(f.options);
        const std::optional<NotReadNote> note = f.note();
        expect(note && note->files == std::vector<std::string>{"Contents/b.mp3"} && note->places.empty(),
               "a first backup that could not read a track notes that track, and nothing else");
        expect(note && !note->names("PIONEER/rekordbox/exportLibrary.db-wal"), "a log that was not there is not named");
    }
    {
        Fixture f;
        writeFile(f.stick / "PIONEER" / "rekordbox" / "exportLibrary.db-wal", std::string(400, 'l'));
        f.options.readLimitForTesting = [](const std::string &path) {
            return path.ends_with("-wal") ? std::optional<std::uint64_t>(10) : std::nullopt;
        };
        BackupStick::execute(f.options);
        const std::optional<NotReadNote> note = f.note();
        expect(note && note->names("PIONEER/rekordbox/exportLibrary.db") && note->names("PIONEER/rekordbox/exportLibrary.db-wal"),
               "a first backup that could not read a database's log notes both, the database left out with it");
    }
    {
        Fixture f;
        assert(BackupStick::execute(f.options).status == BackupOutcomeStatus::Complete);
        writeFile(f.stick / "PIONEER" / "rekordbox" / "exportLibrary.db", std::string(5'000, 'O'));
        writeFile(f.stick / "Contents" / "c.mp3", std::string(7'000, 'c'));
        f.options.readLimitForTesting = [](const std::string &path) {
            return path.ends_with("exportLibrary.db") ? std::optional<std::uint64_t>(10) : std::nullopt;
        };
        BackupStick::execute(f.options);
        const std::optional<NotReadNote> note = f.note();
        expect(note && note->files == std::vector<std::string>{"PIONEER/rekordbox/exportLibrary.db"},
               "an update that kept a database's old copy notes the database, not what it read or carried");
        f.options.readLimitForTesting = {};
        assert(BackupStick::execute(f.options).status == BackupOutcomeStatus::Complete);
        expect(!f.note(), "the next complete run leaves no note");
    }
}

}  // namespace

int main()
{
    stickWaitForTesting = [] {};
    noteText();
    backupNotes();
    if (failures > 0) {
        return 1;
    }
    std::cout << "backup_not_read_note_test: ok\n";
    return 0;
}
