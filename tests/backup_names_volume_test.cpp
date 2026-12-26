// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A stick backup and restore on a Mac of names it cannot read right (#486,
// #487), run by tests/macos_on_volume.sh --foreign-names on an exFAT or FAT32
// image of its own. A is stored composed, B decomposed. B alone is listed and
// cannot be opened; beside A both spellings open A. Neither may be taken for
// gone: the backup leaves them out and says it is incomplete, an update keeps
// its copies, and a restore never writes one over the other.
//
// #489, in the folder "signs": a name this Mac writes itself, with an accent,
// is backed up as the stick stores it, composed; names stored as single
// characters that composing must not replace (Angstrom sign, Ohm sign, U+FA19)
// and a Korean name stored composed are backed up as stored, or left out and
// said, never under another name. What macOS lists and opens for each is
// printed for the record, and so is what becomes of a Hebrew letter Unicode
// never composes again (N1).
//
// #478 on a Mac: a backup holding a name in both spellings is restored with
// two files of one name and different bytes refused, the same song written
// once, and folders of two spellings made one, each file landing in it. An
// exact restore of a Mac's earlier backup onto a stick holding both
// spellings removes neither and writes over neither.
//
// #489 and #487 on a stick made on Linux, in folders of their own: "casepair"
// holds CAFE.mp3 with a composed capital E acute beside cafe.mp3 with a
// decomposed small one, which this Mac's case-blind drivers cannot keep apart;
// "dotbelow" holds U+00EA U+0323, which this Mac lists with its marks in
// another order and opens: it is backed up whole, under the name as stored.
// U+FB2C, which this Mac lists and cannot open, is in "shin" alone, in
// "shinfolder" in a folder Björk stored composed (listed decomposed, and
// opened), and in "shindecomposed" in a folder stored decomposed (listed, and
// not opened). No song is lost or taken for another: the backup leaves out
// what it cannot read and says so, an update keeps the earlier copies, and a
// restore refuses the two that would land on one file.

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "application/path_key.hpp"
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

// #489: placeholder on the image, the name macos_foreign_names.py gives it.
const std::pair<const char *, const char *> Signs[] = {
    {"Angx.mp3", "\xe2\x84\xab.mp3"},              // U+212B
    {"Ohmx.mp3", "\xe2\x84\xa6.mp3"},              // U+2126
    {"Fa19x.mp3", "\xef\xa8\x99.mp3"},             // U+FA19
    {"Hanx.mp3", "\xed\x95\x9c.mp3"},              // U+D55C, composed
};
const std::pair<const char *, const char *> NeverComposed = {"Shinx.mp3", "\xef\xac\xac.mp3"};  // U+FB2C
// Stored composed in capitals, and decomposed in small letters.
const std::string CaseUpper = "CAF\xc3\x89.mp3";
const std::string CaseLower = "cafe\xcc\x81.mp3";
const std::string CaseUpperPlaceholder = "Cazx.mp3";
const std::string CaseLowerPlaceholder = "Cazex.mp3";
// U+00EA U+0323: composed, with a mark the composed letter does not hold.
const std::string DotBelow = "\xc3\xaa\xcc\xa3.mp3";
const std::string DotBelowPlaceholder = "Edotx.mp3";
// U+FB2C, under the placeholder the signs use; and a folder stored decomposed.
const std::string Shin = "\xef\xac\xac.mp3";
const std::string ShinListed = "\xd7\xa9\xd6\xbc\xd7\x81";  // its first letter and marks, as macOS lists it
const std::string FolderComposed = "Bj\xc3\xb6rk";
const std::string FolderDecomposed = "Bjo\xcc\x88rk";
const std::string FolderDecomposedPlaceholder = "Bjorky";
const std::string WrittenHere = "Contents/Beyonc\xc3\xa9/Caf\xc3\xa9.mp3";
// A sign our table composes, as "=" and U+0338, which a Mac is thought not to
// list decomposed: written here, it is backed up as the stick stores it.
const std::string NotEqual = "Contents/\xe2\x89\xa0.mp3";  // U+2260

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

std::size_t foldersBelow(const fs::path &folder)
{
    std::size_t count = 0;
    std::error_code ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        count += it->is_directory(ec) ? 1 : 0;
    }
    return count;
}

// Entries below a folder, without the files macOS adds itself (names that
// start with a dot).
std::size_t musicBelow(const fs::path &folder)
{
    std::size_t count = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        count += pathToUtf8(it->path().filename()).starts_with('.') ? 0 : 1;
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
    const fs::path signs = volume / "signs";
    write(signs / "Contents" / "plain.mp3", "plain");
    write(signs / pathFromUtf8(WrittenHere), "written here");
    write(signs / pathFromUtf8(NotEqual), "not equal");
    for (const auto &[placeholder, name] : Signs) {
        write(signs / "Contents" / placeholder, placeholder);
    }
    write(signs / "Contents" / NeverComposed.first, NeverComposed.first);
    for (const char *name : {"casepair", "dotbelow"}) {
        write(volume / name / "Contents" / "plain.mp3", "plain");
        write(volume / name / "PIONEER" / "rekordbox" / "export.pdb", "pdb");
    }
    write(volume / "casepair" / "Contents" / CaseUpperPlaceholder, "upper's bytes");
    write(volume / "casepair" / "Contents" / CaseLowerPlaceholder, "lower's bytes");
    write(volume / "dotbelow" / "Contents" / DotBelowPlaceholder, "dot below");
    for (const char *name : {"shin", "shinfolder", "shindecomposed"}) {
        write(volume / name / "Contents" / "plain.mp3", "plain");
        write(volume / name / "PIONEER" / "rekordbox" / "export.pdb", "pdb");
    }
    write(volume / "shin" / "Contents" / NeverComposed.first, "shin");
    write(volume / "shinfolder" / "Contents" / pathFromUtf8(FolderComposed) / NeverComposed.first, "shin in a folder");
    write(volume / "shinfolder" / "Contents" / pathFromUtf8(FolderComposed) / "a.mp3", "a");
    write(volume / "shindecomposed" / "Contents" / FolderDecomposedPlaceholder / NeverComposed.first, "shin in a folder");
    write(volume / "shindecomposed" / "Contents" / FolderDecomposedPlaceholder / "a.mp3", "a");
}

std::string hex(const std::string &text)
{
    static const char digits[] = "0123456789abcdef";
    std::string out;
    for (const char c : text) {
        out += digits[static_cast<unsigned char>(c) >> 4];
        out += digits[static_cast<unsigned char>(c) & 15];
        out += ' ';
    }
    return out;
}

// #489 on this Mac's own FAT32 or exFAT.
void runSigns(const fs::path &volume)
{
    const fs::path stick = volume / "signs";
    std::error_code ec;
    for (const fs::directory_entry &entry : fs::directory_iterator(stick / "Contents", ec)) {
        const std::string name = pathToUtf8(entry.path().filename());
        std::cout << "signs: macOS lists " << hex(name) << "(" << name << "), opens it: " << (read(entry.path()) != "gone" ? "yes" : "no")
                  << std::endl;
    }
    for (const auto &[placeholder, name] : Signs) {
        std::cout << "signs: opened by the stored name " << hex(name) << ": " << read(stick / "Contents" / pathFromUtf8(name)) << std::endl;
    }
    const fs::path archive = archiveFor("signs");
    const auto made = application::BackupStick::execute(optionsFor(stick, archive));
    const Held held = holds(archive);
    report("signs backup", made, held);
    expect(held.files.count(WrittenHere) == 1 && held.files.at(WrittenHere) == "written here",
           "signs: a name written here with an accent is backed up composed, as the stick stores it");
    expect(held.files.count(NotEqual) == 1 && held.files.at(NotEqual) == "not equal",
           "signs: " + hex(NotEqual) + "written here is backed up as the stick stores it");
    std::set<std::string> stored{"Contents/plain.mp3", WrittenHere, NotEqual};
    for (const auto &[placeholder, name] : Signs) {
        const std::string path = std::string("Contents/") + name;
        stored.insert(path);
        const bool kept = held.files.count(path) == 1 && held.files.at(path) == placeholder;
        expect(kept || made.partOfStickNotRead, "signs: " + hex(name) + "is backed up as stored, or left out and said");
    }
    const std::string never = std::string("Contents/") + NeverComposed.second;
    for (const auto &[path, content] : held.files) {
        if (content == NeverComposed.first) {
            std::cout << "signs, N1: U+FB2C is backed up as " << hex(path) << (path == never ? "(as stored)" : "(not as stored)") << std::endl;
            continue;
        }
        expect(stored.count(path) == 1, "signs: the backup holds a name the stick does not: " + hex(path));
    }
}

// What macOS lists in a stick's Contents, and whether it opens each, for the
// record.
void listForTheRecord(const std::string &what, const fs::path &contents)
{
    std::error_code ec;
    for (const fs::directory_entry &entry : fs::directory_iterator(contents, ec)) {
        const std::string name = pathToUtf8(entry.path().filename());
        std::cout << what << ": macOS lists " << hex(name) << "(" << name << "), opens it: " << read(entry.path()) << std::endl;
    }
}

// The warnings about a path, matched without case or the way its accent is
// stored, that say to make the backup elsewhere.
std::size_t warningsNaming(const application::BackupStickOutcome &outcome, const std::string &path)
{
    std::size_t count = 0;
    for (const std::string &warning : outcome.warnings) {
        const std::size_t colon = warning.find(": ");
        count += colon != std::string::npos && application::foldedText(warning.substr(0, colon)) == application::foldedText(path)
                && warning.find("Windows or Linux") != std::string::npos
            ? 1
            : 0;
    }
    return count;
}

// (a) CAFE.mp3 and cafe.mp3, the accent composed in one and decomposed in the
// other. macOS lists both decomposed and opens a name by its composed
// spelling, ignoring case, so both names may open the composed one.
void runCasePair(const fs::path &volume)
{
    const fs::path stick = volume / "casepair";
    const std::string upper = "Contents/" + CaseUpper;
    const std::string lower = "Contents/" + CaseLower;
    listForTheRecord("casepair", stick / "Contents");

    // The walk: both names open one entry, and both are left out
    // (leaveOutNamesListedTwice); or the small one is not found, and is left
    // out alone (isListedButNotFoundOnThisSystem), the capital one read as it
    // is.
    const fs::path first = archiveFor("casepair-first");
    const auto made = application::BackupStick::execute(optionsFor(stick, first));
    const Held a = holds(first);
    report("casepair first", made, a);
    const bool upperRead = a.files.count(upper) == 1;
    std::cout << "casepair first: " << (upperRead ? "the capital one was read, the small one left out" : "both left out")
              << std::endl;
    for (const auto &[path, content] : a.files) {
        expect(path == "Contents/plain.mp3" || (path == upper && content == "upper's bytes"),
               "casepair first: nothing under another's name or bytes: " + hex(path) + "= " + content);
    }
    expect(made.partOfStickNotRead && a.status == BackupStatus::PartialSkipped, "casepair first: incomplete");
    expect(warningsNaming(made, lower) >= (upperRead ? 1u : 2u),
           "casepair first: what was left out is named, with what to do");

    // An update over a Linux computer's backup keeps both earlier copies.
    const Files linux{{"Contents/plain.mp3", "plain"}, {upper, "upper's bytes"}, {lower, "lower's bytes"}};
    const fs::path update = archiveFor("casepair-update");
    backupFromElsewhere(update, linux);
    const auto updated = application::BackupStick::execute(optionsFor(stick, update));
    const Held b = holds(update);
    report("casepair update", updated, b);
    expect(b.files == linux, "casepair update: the earlier copies are kept: " + listed(b.files));
    expect(updated.partOfStickNotRead && b.status == BackupStatus::PartialSkipped, "casepair update: incomplete");

    // That backup restored onto an empty stick: the two would be one file
    // here, and are refused (namesKeptAsOne), the plain file written.
    const fs::path out = volume / "out" / "casepair";
    fs::create_directories(out);
    const fs::path whole = archiveFor("casepair-whole");
    backupFromElsewhere(whole, linux);
    application::RestoreOptions options;
    options.archivePath = whole;
    options.targetRoot = out;
    const auto restored = application::RestoreStickBackup::execute(options);
    std::cout << "casepair restore: " << restored.rejected.size() << " refused, " << restored.writeErrors.size()
              << " errors; " << restored.message << std::endl;
    for (const auto &[name, reason] : restored.rejected) {
        std::cout << "  refused: " << hex(name) << ": " << reason << std::endl;
    }
    for (const std::string &error : restored.writeErrors) {
        std::cout << "  error: " << error << std::endl;
    }
    std::set<std::string> refused;
    for (const auto &[name, reason] : restored.rejected) {
        refused.insert(name);
    }
    expect(refused == std::set<std::string>{upper, lower} && restored.writeErrors.empty(), "casepair restore: both refused, and said");
    expect(read(out / "Contents" / "plain.mp3") == "plain" && musicBelow(out / "Contents") == 1,
           "casepair restore: only the plain file is written: " + std::to_string(musicBelow(out / "Contents")) + " entries");
}

// (b) U+00EA U+0323: macOS lists it as 65 cc 82 cc a3 and opens it, and
// storedName() composes that back to the stick's own c3 aa cc a3.
void runDotBelow(const fs::path &volume)
{
    const fs::path stick = volume / "dotbelow";
    const Files whole{{"Contents/plain.mp3", "plain"}, {"Contents/" + DotBelow, "dot below"}};
    listForTheRecord("dotbelow", stick / "Contents");

    const fs::path first = archiveFor("dotbelow-first");
    const auto made = application::BackupStick::execute(optionsFor(stick, first));
    const Held a = holds(first);
    report("dotbelow first", made, a);
    expect(a.files == whole, "dotbelow first: whole, the name as stored: " + listed(a.files));
    expect(!made.partOfStickNotRead && a.status == BackupStatus::Complete && made.warnings.empty(), "dotbelow first: complete");

    const fs::path update = archiveFor("dotbelow-update");
    backupFromElsewhere(update, whole);
    const auto updated = application::BackupStick::execute(optionsFor(stick, update));
    const Held b = holds(update);
    report("dotbelow update", updated, b);
    expect(b.files == whole, "dotbelow update: whole, the name as stored: " + listed(b.files));
    expect(!updated.partOfStickNotRead && b.status == BackupStatus::Complete && updated.warnings.empty(),
           "dotbelow update: complete");
}

// U+FB2C, which macOS lists and cannot open: a first backup leaves it out and
// names it (the walk's could-not-look branch), and an update over a Linux
// computer's backup keeps the earlier copy (TreeWalk::couldNotLookAt).
void runUnopened(const fs::path &volume, const std::string &what, const Files &linux, const Files &readable,
                 const std::string &named)
{
    const fs::path stick = volume / what;
    listForTheRecord(what, stick / "Contents");
    const fs::path first = archiveFor(what + "-first");
    const auto made = application::BackupStick::execute(optionsFor(stick, first));
    const Held a = holds(first);
    report(what + " first", made, a);
    expect(a.files == readable, what + " first: only what could be read: " + listed(a.files));
    expect(made.partOfStickNotRead && a.status == BackupStatus::PartialSkipped, what + " first: incomplete");
    expect(std::any_of(made.warnings.begin(), made.warnings.end(),
                       [&](const std::string &w) {
                           return w.starts_with(named) && w.find("this Mac cannot open it") != std::string::npos
                               && w.find("Windows or Linux") != std::string::npos;
                       }),
           what + " first: " + hex(named) + "is named, with what to do");

    const fs::path update = archiveFor(what + "-update");
    backupFromElsewhere(update, linux);
    const auto updated = application::BackupStick::execute(optionsFor(stick, update));
    const Held b = holds(update);
    report(what + " update", updated, b);
    expect(b.files == linux, what + " update: the earlier copies are kept: " + listed(b.files));
    expect(updated.partOfStickNotRead && b.status == BackupStatus::PartialSkipped, what + " update: incomplete");
}

void runShin(const fs::path &volume)
{
    const std::string plain = "Contents/plain.mp3";
    runUnopened(volume, "shin", {{plain, "plain"}, {"Contents/" + Shin, "shin"}}, {{plain, "plain"}}, "Contents/" + ShinListed);
    // The folder opens, listed decomposed and backed up as stored; the name
    // in it does not, and is kept by the rule for a folder holding a name
    // this Mac could not read.
    const std::string folder = "Contents/" + FolderComposed + "/";
    runUnopened(volume, "shinfolder", {{plain, "plain"}, {folder + Shin, "shin in a folder"}, {folder + "a.mp3", "a"}},
                {{plain, "plain"}, {folder + "a.mp3", "a"}}, folder + ShinListed);
    // The folder itself does not open: all of it is left out, and kept.
    const std::string decomposed = "Contents/" + FolderDecomposed;
    runUnopened(volume, "shindecomposed",
                {{plain, "plain"}, {decomposed + "/" + Shin, "shin in a folder"}, {decomposed + "/a.mp3", "a"}},
                {{plain, "plain"}}, decomposed + ": ");
}

// #478 on this Mac's own FAT32 or exFAT: a backup made on Linux, restored
// onto an empty folder. Its names need no stick of the image.
void runRestoreOnly(const fs::path &volume)
{
    struct Restore
    {
        const char *what;
        Files files;
    };
    const Restore restores[] = {
        // Folders of two spellings, each with a file of one name and
        // different bytes: the second would be written over the first.
        {"folder twins, one file name", {{"Contents/" + Composed + "/x.mp3", "A's bytes"}, {"Contents/" + Decomposed + "/x.mp3", "B's bytes"}}},
        // The same song under both spellings, as 1.0 restored a Mac's backup:
        // written once.
        {"twins, the same song", {{"Contents/" + Composed, "the same"}, {"Contents/" + Decomposed, "the same"}}},
    };
    for (const Restore &r : restores) {
        const std::string what = r.what;
        const fs::path out = volume / "out" / ("restore-" + std::to_string(&r - restores));
        fs::create_directories(out);
        const fs::path archive = archiveFor("restore-" + std::to_string(&r - restores));
        Files files = r.files;
        files["Contents/plain.mp3"] = "plain";
        backupFromElsewhere(archive, files);
        application::RestoreOptions options;
        options.archivePath = archive;
        options.targetRoot = out;
        const auto restored = application::RestoreStickBackup::execute(options);
        std::cout << what << ": " << restored.rejected.size() << " refused, " << restored.writeErrors.size() << " errors; "
                  << restored.message << std::endl;
        for (const auto &[name, reason] : restored.rejected) {
            std::cout << "  refused: " << name << ": " << reason << std::endl;
        }
        expect(read(out / "Contents" / "plain.mp3") == "plain", what + ": the plain file is written");
        const std::string first = read(out / pathFromUtf8(r.files.begin()->first));
        if (r.files.begin()->second != std::next(r.files.begin())->second) {
            expect(restored.rejected.size() == 2 && first == "gone", what + ": both refused, none written: " + first);
        } else {
            expect(restored.rejected.empty() && restored.writeErrors.empty() && first == "the same" && musicBelow(out / "Contents") == 2,
                   what + ": written once: " + first + ", " + std::to_string(musicBelow(out / "Contents")) + " entries");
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

        // (b) An exact restore of a whole backup a Mac made before, of one
        // spelling, onto the stick holding both: neither is removed, and
        // neither written over (--verify reads them back as they were).
        if (!c.earlierOnMac.empty()) {
            const fs::path old = archiveFor(what + "-old");
            Files earlier = c.earlierOnMac;
            earlier["Contents/plain.mp3"] = "plain";
            earlier["PIONEER/rekordbox/export.pdb"] = "pdb";
            backupFromElsewhere(old, earlier);
            const std::size_t there = musicBelow(stick);
            application::RestoreOptions exact;
            exact.archivePath = old;
            exact.targetRoot = stick;
            exact.exact = true;
            const auto put = application::RestoreStickBackup::execute(exact);
            std::cout << what << " exact restore of the Mac's whole backup: " << put.extrasRemoved << " removed, "
                      << put.writeErrors.size() << " errors; " << put.message << std::endl;
            for (const std::string &error : put.writeErrors) {
                std::cout << "  error: " << error << std::endl;
            }
            expect(musicBelow(stick) == there,
                   what + " exact restore of the Mac's whole backup: nothing removed: " + std::to_string(there) + " -> "
                       + std::to_string(musicBelow(stick)));
        }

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
        // Two files of one name are refused (#478); folders of two spellings
        // are one folder on this Mac, and the files of other names in them
        // all land in it.
        std::set<std::string> names;
        for (const auto &[name, content] : c.elsewhere) {
            names.insert(application::foldedText(name));
        }
        if (names.size() < c.elsewhere.size()) {
            expect(!restored.rejected.empty() && landed == 0,
                   what + " restore: the two that would share a path are refused, " + std::to_string(landed) + " landed");
        } else if (c.elsewhere.size() > 1) {
            expect(restored.rejected.empty() && restored.writeErrors.empty() && landed == c.elsewhere.size()
                       && foldersBelow(out / "Contents") == 1,
                   what + " restore: each file lands, in one folder: " + std::to_string(landed) + " landed, "
                       + std::to_string(foldersBelow(out / "Contents")) + " folders");
        } else {
            expect(restored.rejected.empty() && restored.writeErrors.empty() && landed == 1, what + " restore: one file alone is written");
        }
    }
    runSigns(volume);
    runRestoreOnly(volume);
    runCasePair(volume);
    runDotBelow(volume);
    runShin(volume);
}

void verify(const fs::path &volume)
{
    for (const Case &c : Cases) {
        for (const auto &[name, content] : c.onImage) {
            const std::string now = read(volume / c.stick / name);
            expect(now == content, std::string(c.stick) + ": on the stick as it was: " + name + " = " + now);
        }
    }
    for (const auto &[placeholder, name] : Signs) {
        expect(read(volume / "signs" / "Contents" / placeholder) == placeholder, std::string("signs: on the stick as it was: ") + placeholder);
    }
    const std::string shin = NeverComposed.first;
    for (const auto &[stick, placeholder, content] :
         {std::tuple{"casepair", CaseUpperPlaceholder, "upper's bytes"}, std::tuple{"casepair", CaseLowerPlaceholder, "lower's bytes"},
          std::tuple{"dotbelow", DotBelowPlaceholder, "dot below"}, std::tuple{"shin", shin, "shin"},
          std::tuple{"shinfolder", FolderComposed + "/" + shin, "shin in a folder"},
          std::tuple{"shindecomposed", FolderDecomposedPlaceholder + "/" + shin, "shin in a folder"},
          std::tuple{"shindecomposed", FolderDecomposedPlaceholder + "/a.mp3", "a"}}) {
        expect(read(volume / stick / "Contents" / pathFromUtf8(placeholder)) == content,
               std::string(stick) + ": on the stick as it was: " + placeholder);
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
