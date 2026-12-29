// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A named backup has to be findable again.
//
// The Back Up page builds its archive path from the stick's LABEL, and a
// backup that was given a name is renamed to that name. So the page went
// looking for <label>.zip, found nothing, said "no backup of this stick
// yet", and the obvious next action wrote a SECOND full archive under
// the label while the named one sat beside it, invisible to the page
// that made it.
//
// The default name is the stick's own label, which maps to the same
// filename, so no rename happens and every test written against the
// default found its archive again. Only someone who typed a real name --
// the person who cared enough to -- ever met this.

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>

#include <vector>

#include "application/find_stick_archive.hpp"
#include "domain/library_fingerprint.hpp"
#include "application/use_cases/backup_stick.hpp"

#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::application;
using seabass::domain::fingerprintLibrary;
using seabass::domain::Track;
namespace fs = std::filesystem;

namespace
{

std::vector<Track> libraryOf(int seed)
{
    std::vector<Track> tracks;
    for (int i = 0; i < 20; ++i) {
        Track track;
        track.title = "Track " + std::to_string(i + seed * 1000);
        track.artist = "Artist";
        track.durationSeconds = 200.0 + i;
        tracks.push_back(track);
    }
    return tracks;
}

std::string legacyLibrary()
{
    return seabass::domain::fingerprintLibrary(libraryOf(1)).serialize();
}

fs::path makeStick(const fs::path &root, const std::string &name)
{
    const fs::path stick = root / ("stick-" + name);
    fs::create_directories(stick / "Contents");
    std::ofstream(stick / "Contents" / "a.mp3", std::ios::binary) << std::string(4096, 'a') << name;
    return stick;
}

// A real archive, written by the real backup, under whatever file name
// is asked for. The point of the check is that the FILE NAME and the
// stick it belongs to have come apart, so a fake would prove nothing.
fs::path backUp(const fs::path &stick, const fs::path &archivePath, const std::string &identifier,
                const std::string &label, const std::string &fingerprint = {})
{
    BackupStickOptions options;
    options.stickRoot = stick;
    options.archivePath = archivePath;
    options.stickIdentifier = identifier;
    options.stickLabel = label;
    if (!fingerprint.empty()) {
        options.readLibraryFingerprint = [fingerprint] { return fingerprint; };
    }
    const BackupStickOutcome outcome = BackupStick::execute(options);
    assert(outcome.status == BackupOutcomeStatus::Complete);
    return archivePath;
}

void aBackupUnderItsOwnNameIsStillFound(const fs::path &root)
{
    const fs::path stick = makeStick(root, "one");
    const fs::path dir = root / "backups";
    fs::create_directories(dir);
    // Named "Whaleshark live set", so the file is not <label>.zip -- the
    // exact case the page could not find.
    const fs::path named = backUp(stick, dir / "Whaleshark live set.zip", "uuid-one", "WHALESHARK");

    const fs::path found = findStickArchive(dir, "uuid-one", "WHALESHARK");
    std::cout << "  looking for uuid-one, found " << seabass::pathToUtf8(found.filename()) << "\n";
    assert(found == named);
}

void theRightStickWhenTwoShareALabel(const fs::path &root)
{
    const fs::path dir = root / "backups";
    fs::create_directories(dir);
    // Two sticks, the same label, different identifiers. This is the
    // case the label cannot answer and the identifier can: two sticks
    // called SANDISK are ordinary, and picking either would hand the
    // page the wrong stick's backup to update.
    backUp(makeStick(root, "a"), dir / "first.zip", "uuid-a", "SANDISK");
    const fs::path second = backUp(makeStick(root, "b"), dir / "second.zip", "uuid-b", "SANDISK");

    const fs::path found = findStickArchive(dir, "uuid-b", "SANDISK");
    std::cout << "  two sticks labelled SANDISK, uuid-b found " << seabass::pathToUtf8(found.filename()) << "\n";
    assert(found == second);
}

void nothingForAStickThatHasNoBackup(const fs::path &root)
{
    const fs::path dir = root / "backups";
    fs::create_directories(dir);
    backUp(makeStick(root, "c"), dir / "someone-else.zip", "uuid-c", "OTHER");

    // The ordinary case: a stick nobody has backed up. An empty answer,
    // not somebody else's archive.
    const fs::path found = findStickArchive(dir, "uuid-never-seen", "NEVER");
    std::cout << "  a stick with no backup finds nothing: " << (found.empty() ? "yes" : "no") << "\n";
    assert(found.empty());
}

void anEmptyOrMissingFolderIsNotAnError(const fs::path &root)
{
    assert(findStickArchive(root / "not-there", "uuid", "LABEL").empty());
    const fs::path empty = root / "empty";
    fs::create_directories(empty);
    assert(findStickArchive(empty, "uuid", "LABEL").empty());
    std::cout << "  a missing folder and an empty one both answer empty\n";
}

// Before Linux read a label with a space properly, "Stick 1" was
// identified as "<label>-<size>", which another stick of that name and size
// shares. And some backups recorded no identifier. Either may be another
// stick's, so neither is this stick's backup under another file name (#243).
void aBackupThatMayBeAnotherSticksIsNotTaken(const fs::path &root)
{
    const fs::path dir = root / "backups";
    fs::create_directories(dir);
    backUp(makeStick(root, "none"), dir / "Before.zip", "", "Stick 1");
    const fs::path byLabel = findStickArchive(dir, "ABCD-1234", "Stick 1", "Stick 1-1000");
    std::cout << "  no identifier: took '" << seabass::pathToUtf8(byLabel.filename()) << "'\n";
    const fs::path legacyDir = root / "legacy";
    fs::create_directories(legacyDir);
    backUp(makeStick(root, "legacy"), legacyDir / "Gig.zip", "Stick 1-1000", "Stick 1");
    const fs::path byLegacy = findStickArchive(legacyDir, "ABCD-1234", "Stick 1", "Stick 1-1000");
    std::cout << "  the legacy identifier: took '" << seabass::pathToUtf8(byLegacy.filename()) << "'\n";
    assert(byLabel.empty() && byLegacy.empty());

    // They are named, for the page to say that they stay.
    fs::path possible;
    assert(findStickArchive(dir, "ABCD-1234", "Stick 1", "Stick 1-1000", &possible).empty());
    assert(possible == dir / "Before.zip");
    assert(findStickArchive(legacyDir, "ABCD-1234", "Stick 1", "Stick 1-1000", &possible).empty());
    assert(possible == legacyDir / "Gig.zip");

    // By the label only: one of a stick with another name is not.
    assert(findStickArchive(dir, "ABCD-1234", "Stick 2", "Stick 2-1000", &possible).empty());
    assert(possible.empty());

    // One recorded under the current identifier is.
    const fs::path current = backUp(makeStick(root, "mine"), legacyDir / "current.zip", "ABCD-1234", "Stick 1");
    assert(findStickArchive(legacyDir, "ABCD-1234", "Stick 1", "Stick 1-1000", &possible) == current);
    assert(possible.empty());
}

// Under the usual file name a legacy backup is updated: not refused as
// another stick's, and it records the new identifier.
void theLegacyBackupIsUpdatedInPlace(const fs::path &root)
{
    const fs::path stick = makeStick(root, "space");
    const fs::path archive = backUp(stick, root / "Stick 1.zip", "Stick 1-1000", "Stick 1", legacyLibrary());
    std::ofstream(stick / "Contents" / "b.mp3", std::ios::binary) << std::string(4096, 'b');

    BackupStickOptions options;
    options.stickRoot = stick;
    options.archivePath = archive;
    options.stickIdentifier = "ABCD-1234";
    options.legacyStickIdentifier = "Stick 1-1000";
    options.stickLabel = "Stick 1";
    // The legacy identifier alone cannot vouch for it (#243): the library
    // does. The same collection, as at the first backup.
    options.readLibraryFingerprint = [] { return legacyLibrary(); };
    const BackupPreview preview = BackupStick::preview(options);
    std::cout << "  preview says another stick: " << (preview.identifierMismatch ? "yes" : "no") << "\n";
    assert(!preview.identifierMismatch);
    // Under any other file name too, and another collection under neither.
    options.laterName = true;
    assert(!BackupStick::preview(options).identifierMismatch);
    for (const bool later : {true, false}) {
        BackupStickOptions different = options;
        different.laterName = later;
        different.readLibraryFingerprint = [] { return fingerprintLibrary(libraryOf(2)).serialize(); };
        assert(BackupStick::execute(different).status == BackupOutcomeStatus::Failed);
        assert(BackupStick::preview(options).previousIdentifier == "Stick 1-1000");
    }
    options.laterName = false;
    const BackupStickOutcome outcome = BackupStick::execute(options);
    std::cout << "  update: " << outcome.message << "\n";
    assert(outcome.status == BackupOutcomeStatus::Complete);
    assert(BackupStick::preview(options).previousIdentifier == "ABCD-1234");

    // A stick that merely shares the label is still refused.
    BackupStickOptions other = options;
    other.stickRoot = makeStick(root, "stranger");
    other.stickIdentifier = "EEEE-0000";
    other.legacyStickIdentifier = "Stick 1-2000";
    other.readLibraryFingerprint = [] { return fingerprintLibrary(libraryOf(2)).serialize(); };
    assert(BackupStick::preview(other).identifierMismatch);
    assert(BackupStick::execute(other).status != BackupOutcomeStatus::Complete);
}

// Label and size only: another stick can have both, so the library finds
// the stick's own backup under another file name.
void labelAndSizeFindItByTheLibrary(const fs::path &root)
{
    const fs::path dir = root / "backups";
    fs::create_directories(dir);
    const std::string theirs = fingerprintLibrary(libraryOf(2)).serialize();
    const fs::path other = backUp(makeStick(root, "other"), dir / "A.zip", "Stick 1-1000", "Stick 1", theirs);
    const auto run = [&] {
        BackupStickOptions options;
        options.stickRoot = root / "stick-mine";
        options.archivePath = dir / "Stick 1.zip";
        options.stickIdentifier = "Stick 1-1000";
        options.stickLabel = "Stick 1";
        options.readLibraryFingerprint = [] { return legacyLibrary(); };
        return options;
    };
    fs::path possible;
    assert(findStickArchive(dir, "Stick 1-1000", "Stick 1", {}, &possible).empty());
    assert(possible == other);
    BackupStickOptions options = run();
    assert(!takeCertainArchive(options) && options.archivePath == dir / "Stick 1.zip");

    const fs::path mine = backUp(makeStick(root, "mine"), dir / "Gig.zip", "Stick 1-1000", "Stick 1", legacyLibrary());
    options = run();
    assert(takeCertainArchive(options) && options.archivePath == mine);
}

// A backup made before #660 has "MY_STICK" for a stick called "MY STICK",
// in its file name and inside.
void aBackupWithAnUnderscoreForTheSpace(const fs::path &root)
{
    const fs::path dir = root / "backups";
    fs::create_directories(dir);
    const fs::path stick = makeStick(root, "one");
    const fs::path old = backUp(stick, dir / "MY_STICK.zip", "uuid-one", "MY_STICK");
    assert(findStickArchive(dir, "uuid-one", "MY STICK") == old);
    BackupStickOptions options;
    options.stickRoot = stick;
    options.archivePath = dir / "MY STICK.zip";
    options.stickIdentifier = "uuid-one";
    options.stickLabel = "MY STICK";
    assert(takeCertainArchive(options) && options.archivePath == old && "updated, not made a second time");

    // Without a number: named as one that may be this stick's.
    const fs::path other = root / "without a number";
    fs::create_directories(other);
    const fs::path weak = backUp(stick, other / "MY_STICK.zip", "MY_STICK-1000", "MY_STICK");
    fs::path possible;
    assert(findStickArchive(other, "MY_STICK-1000", "MY STICK", {}, &possible).empty() && possible == weak);
    // Another name is another name.
    std::vector<fs::path> undecided;
    assert(findStickArchive(other, "MY-STICK-1000", "MY-STICK", {}, &possible, &undecided).empty());
    assert(possible.empty() && undecided.empty());
}

}  // namespace

int main()
{
    const fs::path scratch = seabass::testing::scratchRoot() / "find-stick-archive";
    fs::remove_all(scratch);
    struct Case
    {
        const char *name;
        void (*run)(const fs::path &);
    };
    const Case cases[] = {
        {"a backup under its own name is still found", aBackupUnderItsOwnNameIsStillFound},
        {"the right stick when two share a label", theRightStickWhenTwoShareALabel},
        {"nothing for a stick that has no backup", nothingForAStickThatHasNoBackup},
        {"an empty or missing folder is not an error", anEmptyOrMissingFolderIsNotAnError},
        {"a backup that may be another stick's is not taken", aBackupThatMayBeAnotherSticksIsNotTaken},
        {"the legacy backup is updated in place", theLegacyBackupIsUpdatedInPlace},
        {"label and size: found by the library", labelAndSizeFindItByTheLibrary},
        {"an underscore for the space in its stick's name", aBackupWithAnUnderscoreForTheSpace},
    };
    for (const Case &c : cases) {
        // A case's name says what it checks, with a ":" now and then, which
        // Windows refuses in a folder name; the folder gets a tamer spelling.
        std::string folder = c.name;
        for (char &ch : folder)
            if (std::string_view("<>:\"/\\|?*").find(ch) != std::string_view::npos)
                ch = '_';
        const fs::path here = scratch / folder;
        fs::create_directories(here);
        std::cout << c.name << "\n";
        c.run(here);
    }
    fs::remove_all(scratch);
    std::cout << "find_stick_archive_test: ok\n";
    return 0;
}
