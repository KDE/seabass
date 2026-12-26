// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A stick backup and restore on a Mac of names it cannot read right (#486,
// #487), run by tests/macos_on_volume.sh --foreign-names on an exFAT or FAT32
// image of its own. A is stored composed, B decomposed. B alone is listed and
// cannot be opened; beside A both spellings open A. Neither may be taken for
// gone: the backup leaves them out and says it is incomplete, an update keeps
// its copies, and a restore never writes one over the other.

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/stick_backup/zip64_writer.hpp"

#include "scratch_path.hpp"

using namespace seabass;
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

const std::string Composed = "Caf\xc3\xa9.mp3";
const std::string Decomposed = "Cafe\xcc\x81.mp3";
// What the two are created as, and are again under --verify.
const std::string PlaceholderA = "Cafx.mp3";
const std::string PlaceholderB = "Cafex.mp3";

using Files = std::map<std::string, std::string>;

struct Case
{
    const char *stick;
    // What is on the image, under the placeholder names.
    Files onImage;
    // The same as a Linux or Windows computer lists it, and so backs it up.
    Files elsewhere;
    // What a Mac backed up before the second name was there: it lists every
    // accented name decomposed.
    Files earlierOnMac;
};

const Case Cases[] = {
    {"lone",
     {{"Contents/" + PlaceholderB, "B's bytes"}},
     {{"Contents/" + Decomposed, "B's bytes"}},
     {}},
    {"twins",
     {{"Contents/" + PlaceholderA, "A's bytes"}, {"Contents/" + PlaceholderB, "B's bytes"}},
     {{"Contents/" + Composed, "A's bytes"}, {"Contents/" + Decomposed, "B's bytes"}},
     {{"Contents/" + Decomposed, "A's bytes"}}},
    {"folders",
     {{"Contents/" + PlaceholderA + "/a.mp3", "A's bytes"}, {"Contents/" + PlaceholderB + "/b.mp3", "B's bytes"}},
     {{"Contents/" + Composed + "/a.mp3", "A's bytes"}, {"Contents/" + Decomposed + "/b.mp3", "B's bytes"}},
     {{"Contents/" + Decomposed + "/a.mp3", "A's bytes"}}},
    {"lonefolder",
     {{"Contents/" + PlaceholderB + "/b.mp3", "B's bytes"}},
     {{"Contents/" + Decomposed + "/b.mp3", "B's bytes"}},
     {}},
};

void write(const fs::path &file, const std::string &bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
}

std::string read(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return "gone";
    }
    return {std::istreambuf_iterator<char>(in), {}};
}

fs::path archiveFor(const std::string &name)
{
    return testing::scratchRoot() / "Seabass Backups" / name / "STICK.zip";
}

application::BackupStickOptions optionsFor(const fs::path &stick, const fs::path &archive)
{
    application::BackupStickOptions options;
    options.stickRoot = stick;
    options.archivePath = archive;
    options.stickIdentifier = "uuid";
    options.stickLabel = "STICK";
    return options;
}

// A complete backup as a Linux computer makes it of these files.
void backupFromElsewhere(const fs::path &archive, const Files &files)
{
    fs::create_directories(archive.parent_path());
    PosixArchiveFile file(archive, PosixArchiveFile::OpenMode::ReadWrite);
    Zip64Writer writer(file, {});
    BackupManifest manifest;
    manifest.stickIdentifier = "uuid";
    manifest.stickLabel = "STICK";
    manifest.createdAtUnix = 1'757'000'000;
    std::set<std::string> folders;
    for (const auto &[name, content] : files) {
        for (std::size_t at = name.find('/'); at != std::string::npos; at = name.find('/', at + 1)) {
            if (const std::string folder = name.substr(0, at); folders.insert(folder).second) {
                writer.addDirectory(folder, 1'700'000'000);
                manifest.rows.push_back({ManifestRow::Kind::Directory, folder, 0, 1'700'000'000, {}, "", 0});
            }
        }
        infrastructure::hashing::Sha256Digest sha;
        const CentralEntry entry = writer.addFileFromMemory(
            name, 1'700'000'000, std::as_bytes(std::span<const char>(content.data(), content.size())), &sha);
        manifest.rows.push_back({ManifestRow::Kind::File, name, entry.size, entry.mtimeUnix, sha, "", entry.crc32});
    }
    writer.finish(manifest.serialize(), std::string(ManifestEntryName), manifest.createdAtUnix);
    file.barrier();
}

struct Held
{
    Files files;  // below Contents/
    BackupStatus status = BackupStatus::Complete;
};

Held holds(const fs::path &archive)
{
    Held held;
    if (!fs::exists(archive)) {
        return held;
    }
    PosixArchiveFile file(archive, PosixArchiveFile::OpenMode::ReadOnly);
    Zip64Reader reader = Zip64Reader::open(file);
    for (std::size_t i = 0; i < reader.entries().size(); ++i) {
        const CentralEntry &entry = reader.entries()[i];
        if (entry.name.starts_with("Contents/") && !entry.isDirectory) {
            held.files[entry.name] = reader.readEntryToString(i);
        }
        if (entry.name == ManifestEntryName) {
            if (const auto manifest = BackupManifest::parse(reader.readEntryToString(i))) {
                held.status = manifest->status;
            }
        }
    }
    return held;
}

std::string listed(const Files &files)
{
    std::string said;
    for (const auto &[name, content] : files) {
        said += (said.empty() ? "" : ", ") + name + " = " + content;
    }
    return "[" + said + "]";
}

void report(const std::string &what, const application::BackupStickOutcome &outcome, const Held &held)
{
    std::cout << what << ": status " << static_cast<int>(outcome.status) << ", part not read "
              << outcome.partOfStickNotRead << ", archive " << toString(held.status) << " holds " << listed(held.files)
              << "; " << outcome.message << std::endl;
    for (const std::string &warning : outcome.warnings) {
        std::cout << "  warning: " << warning << std::endl;
    }
}

bool saysWhatToDo(const application::BackupStickOutcome &outcome)
{
    for (const std::string &warning : outcome.warnings) {
        if (warning.find("Caf") != std::string::npos && warning.find("Windows or Linux") != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::size_t entriesBelow(const fs::path &folder)
{
    std::size_t count = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        ++count;
    }
    return count;
}

void prepare(const fs::path &volume)
{
    for (const Case &c : Cases) {
        const fs::path stick = volume / c.stick;
        write(stick / "Contents" / "plain.mp3", "plain");
        write(stick / "PIONEER" / "rekordbox" / "export.pdb", "pdb");
        for (const auto &[name, content] : c.onImage) {
            write(stick / name, content);
        }
    }
}

void run(const fs::path &volume)
{
    for (const Case &c : Cases) {
        const fs::path stick = volume / c.stick;
        const std::string what = c.stick;

        // A first backup: without them, and incomplete.
        const fs::path first = archiveFor(what + "-first");
        const auto made = application::BackupStick::execute(optionsFor(stick, first));
        const Held a = holds(first);
        report(what + " first", made, a);
        expect(a.files == Files{{"Contents/plain.mp3", "plain"}}, what + " first: only what could be read: " + listed(a.files));
        expect(made.partOfStickNotRead && a.status == BackupStatus::PartialSkipped, what + " first: incomplete");
        expect(saysWhatToDo(made), what + " first: it is named, with what to do");

        // An update over a Linux computer's backup keeps its copies.
        const fs::path update = archiveFor(what + "-update");
        Files linux = c.elsewhere;
        linux["Contents/plain.mp3"] = "plain";
        backupFromElsewhere(update, linux);
        const auto updated = application::BackupStick::execute(optionsFor(stick, update));
        const Held b = holds(update);
        report(what + " update", updated, b);
        expect(b.files == linux, what + " update: the earlier copies are kept: " + listed(b.files));
        expect(updated.partOfStickNotRead && b.status == BackupStatus::PartialSkipped, what + " update: incomplete");

        // An update over what this Mac backed up earlier keeps that too.
        if (!c.earlierOnMac.empty()) {
            const fs::path mac = archiveFor(what + "-mac");
            Files earlier = c.earlierOnMac;
            earlier["Contents/plain.mp3"] = "plain";
            backupFromElsewhere(mac, earlier);
            const auto again = application::BackupStick::execute(optionsFor(stick, mac));
            const Held m = holds(mac);
            report(what + " update over the Mac's", again, m);
            expect(m.files == earlier && m.status == BackupStatus::PartialSkipped,
                   what + " update over the Mac's: the earlier copy is kept, incomplete: " + listed(m.files));
        }

        // The updated backup restored onto its own stick makes no new file.
        const std::size_t before = entriesBelow(stick / "Contents");
        application::RestoreOptions own;
        own.archivePath = update;
        own.targetRoot = stick;
        const auto onto = application::RestoreStickBackup::execute(own);
        std::cout << what << " restore onto its own stick: " << onto.rejected.size() << " refused, "
                  << onto.writeErrors.size() << " errors; " << onto.message << std::endl;
        for (const std::string &error : onto.writeErrors) {
            std::cout << "  error: " << error << std::endl;
        }
        const std::size_t after = entriesBelow(stick / "Contents");
        expect(after == before && !(onto.rejected.empty() && onto.writeErrors.empty()),
               what + " restore onto its own stick: said, and no file added: " + std::to_string(before) + " -> "
                   + std::to_string(after));

        // An exact restore of the incomplete one deletes nothing.
        write(stick / "Contents" / "extra.mp3", "extra");
        application::RestoreOptions back;
        back.archivePath = first;
        back.targetRoot = stick;
        back.exact = true;
        const auto summary = application::RestoreStickBackup::execute(back);
        std::cout << what << " exact restore: " << summary.extrasRemoved << " removed; " << summary.message << std::endl;
        expect(summary.extrasRemoved == 0 && read(stick / "Contents" / "extra.mp3") == "extra",
               what + " exact restore of the incomplete backup removes nothing");

        // The Linux computer's backup restored on this Mac: never one over the other.
        const fs::path out = volume / "out" / c.stick;
        fs::create_directories(out);
        const fs::path whole = archiveFor(what + "-whole");
        backupFromElsewhere(whole, linux);
        application::RestoreOptions elsewhere;
        elsewhere.archivePath = whole;
        elsewhere.targetRoot = out;
        const auto restored = application::RestoreStickBackup::execute(elsewhere);
        std::cout << what << " restore of the whole one: " << restored.rejected.size() << " refused; "
                  << restored.message << std::endl;
        for (const auto &[name, reason] : restored.rejected) {
            std::cout << "  refused: " << name << ": " << reason << std::endl;
        }
        for (const std::string &error : restored.writeErrors) {
            std::cout << "  error: " << error << std::endl;
        }
        std::size_t landed = 0;
        for (const auto &[name, content] : c.elsewhere) {
            landed += read(out / pathFromUtf8(name)) == content ? 1 : 0;
        }
        expect(read(out / "Contents" / "plain.mp3") == "plain", what + " restore: the plain file is written");
        if (c.elsewhere.size() > 1) {
            expect(!restored.rejected.empty() && landed == 0,
                   what + " restore: the two that would share a path are refused, " + std::to_string(landed) + " landed");
        } else {
            expect(restored.rejected.empty() && restored.writeErrors.empty() && landed == 1, what + " restore: one file alone is written");
        }
    }
}

void verify(const fs::path &volume)
{
    for (const Case &c : Cases) {
        for (const auto &[name, content] : c.onImage) {
            const std::string now = read(volume / c.stick / name);
            expect(now == content, std::string(c.stick) + ": on the stick as it was: " + name + " = " + now);
        }
    }
}

}  // namespace

int main(int argc, char **argv)
{
    testing::freshSeabassHome();
    const std::string mode = argc == 3 ? argv[1] : "";
    const fs::path volume = argv[argc - 1];
    if (mode == "--prepare") {
        prepare(volume);
    } else if (mode == "--verify") {
        verify(volume);
    } else {
        run(volume);
    }
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
