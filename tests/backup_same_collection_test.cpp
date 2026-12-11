// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #243: when the stick identifier cannot tell two sticks apart (none, the
// legacy one, or label and size), the library fingerprint does. The same collection updates the
// existing backup, also when its cues differ; a different collection, a
// backup without a fingerprint, and a library that cannot be read step to
// "<label> (2).zip" (the preview says "another stick's") and never touch the
// other backup. Two current identifiers still decide alone.

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "application/use_cases/backup_stick.hpp"
#include "domain/library_fingerprint.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::application;
using namespace seabass::domain;
namespace fs = std::filesystem;

namespace
{

bool completes(const BackupStickOptions &options)
{
    const BackupStickOutcome outcome = BackupStick::execute(options);
    if (outcome.status != BackupOutcomeStatus::Complete) {
        std::cerr << "  not complete: " << outcome.message << std::endl;
    }
    return outcome.status == BackupOutcomeStatus::Complete;
}

std::vector<Track> makeLibrary(std::size_t count, int seed, double cueOffsetMs = 0.0)
{
    std::vector<Track> tracks;
    for (std::size_t i = 0; i < count; ++i) {
        Track track;
        track.title = "Track " + std::to_string(i + seed * 100000);
        track.artist = "Artist " + std::to_string((i + seed) % 7);
        track.durationSeconds = 180.0 + static_cast<double>(i % 200);
        CuePoint cue;
        cue.positionMs = 1000.0 * static_cast<double>(1 + i % 5) + cueOffsetMs;
        track.cues.push_back(cue);
        tracks.push_back(track);
    }
    return tracks;
}

std::string serialized(const std::vector<Track> &tracks)
{
    return fingerprintLibrary(tracks).serialize();
}

std::string bytesOf(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

fs::path makeStick(const fs::path &root, const std::string &name)
{
    const fs::path stick = root / ("stick-" + name);
    fs::create_directories(stick / "Contents");
    std::ofstream(stick / "Contents" / "a.mp3", std::ios::binary) << std::string(4096 + 100 * name.size(), 'a') << name;
    return stick;
}

BackupStickOptions optionsFor(const fs::path &stick, const fs::path &archive, const std::string &identifier,
                              const std::string &fingerprint)
{
    BackupStickOptions options;
    options.stickRoot = stick;
    options.archivePath = archive;
    options.stickIdentifier = identifier;
    options.stickLabel = "SANDISK";
    if (!fingerprint.empty()) {
        options.readLibraryFingerprint = [fingerprint] { return fingerprint; };
    }
    return options;
}

// The first backup, with the identifier and library given.
fs::path firstBackup(const fs::path &root, const std::string &identifier, const std::string &fingerprint)
{
    const fs::path stick = makeStick(root, "one");
    const fs::path archive = root / "SANDISK.zip";
    const BackupStickOutcome outcome = BackupStick::execute(optionsFor(stick, archive, identifier, fingerprint));
    assert(outcome.status == BackupOutcomeStatus::Complete);
    return archive;
}

void refusedAndUntouched(BackupStickOptions options, const fs::path &archive)
{
    const std::string before = bytesOf(archive);
    assert(BackupStick::preview(options).identifierMismatch);
    const BackupStickOutcome outcome = BackupStick::execute(options);
    assert(outcome.anotherSticksBackup);
    assert(outcome.status != BackupOutcomeStatus::Complete);
    assert(bytesOf(archive) == before);
}

void sameCollectionWithoutIdentifierUpdates(const fs::path &root)
{
    const std::string fp = serialized(makeLibrary(40, 1));
    const fs::path archive = firstBackup(root, "", fp);
    const fs::path other = makeStick(root, "second");
    std::ofstream(other / "Contents" / "b.mp3", std::ios::binary) << "more";
    BackupStickOptions options = optionsFor(other, archive, "", fp);
    assert(!BackupStick::preview(options).identifierMismatch);
    assert(completes(options));
}

void sameCollectionWithChangedCuesUpdates(const fs::path &root)
{
    const auto before = makeLibrary(40, 1);
    const auto after = makeLibrary(40, 1, 37.0);
    // Guard: the two really are "same tracks, different cues", not just "same".
    assert(compareFingerprints(fingerprintLibrary(after), fingerprintLibrary(before)).verdict
           == FingerprintSimilarity::Verdict::SameCollectionDifferentState);
    const fs::path archive = firstBackup(root, "", serialized(before));
    BackupStickOptions options = optionsFor(makeStick(root, "second"), archive, "", serialized(after));
    assert(!BackupStick::preview(options).identifierMismatch);
    assert(completes(options));
}

void legacyIdentifierFollowsTheSameRule(const fs::path &root)
{
    const std::string fp = serialized(makeLibrary(40, 1));
    const fs::path archive = firstBackup(root, "SANDISK-1000", fp);
    BackupStickOptions same = optionsFor(makeStick(root, "second"), archive, "ABCD-1234", fp);
    same.legacyStickIdentifier = "SANDISK-1000";
    assert(!BackupStick::preview(same).identifierMismatch);
    BackupStickOptions different = same;
    different.readLibraryFingerprint = [] { return serialized(makeLibrary(40, 2)); };
    refusedAndUntouched(different, archive);
    assert(completes(same));
}

void differentCollectionGetsASecondBackup(const fs::path &root)
{
    const fs::path archive = firstBackup(root, "", serialized(makeLibrary(40, 1)));
    refusedAndUntouched(optionsFor(makeStick(root, "second"), archive, "", serialized(makeLibrary(40, 2))), archive);
}

void noStoredFingerprintGetsASecondBackup(const fs::path &root)
{
    const fs::path archive = firstBackup(root, "", "");
    refusedAndUntouched(optionsFor(makeStick(root, "second"), archive, "", serialized(makeLibrary(40, 1))), archive);
}

void unreadableLibraryNeverOverwrites(const fs::path &root)
{
    const std::string fp = serialized(makeLibrary(40, 1));
    const fs::path archive = firstBackup(root, "", fp);
    BackupStickOptions empty = optionsFor(makeStick(root, "second"), archive, "", fp);
    empty.readLibraryFingerprint = [] { return std::string(); };
    refusedAndUntouched(empty, archive);
    BackupStickOptions throws = empty;
    throws.readLibraryFingerprint = []() -> std::string { throw std::runtime_error("catalog parse failed"); };
    refusedAndUntouched(throws, archive);
    BackupStickOptions absent = optionsFor(makeStick(root, "thirdly"), archive, "", "");
    refusedAndUntouched(absent, archive);
}

void twoCurrentIdentifiersDecideAlone(const fs::path &root)
{
    const std::string fp = serialized(makeLibrary(40, 1));
    const fs::path archive = firstBackup(root, "AAAA-1111", fp);
    // Another stick with the very same music, but its own identifier: not updated.
    refusedAndUntouched(optionsFor(makeStick(root, "second"), archive, "BBBB-2222", fp), archive);
    // The same identifier with another library is the same stick.
    BackupStickOptions mine = optionsFor(makeStick(root, "thirdly"), archive, "AAAA-1111", serialized(makeLibrary(40, 2)));
    assert(!BackupStick::preview(mine).identifierMismatch);
}

// "SANDISK-1000" is what the app passes for a stick without a UUID.
void labelAndSizeDoNotDecide(const fs::path &root)
{
    const std::string fp = serialized(makeLibrary(40, 1));
    const fs::path archive = firstBackup(root, "SANDISK-1000", fp);
    const fs::path stick = makeStick(root, "second");
    refusedAndUntouched(optionsFor(stick, archive, "SANDISK-1000", serialized(makeLibrary(40, 2))), archive);
    BackupStickOptions later = optionsFor(stick, archive, "SANDISK-1000", serialized(makeLibrary(40, 2)));
    later.laterName = true;
    refusedAndUntouched(later, archive);
    assert(completes(optionsFor(stick, archive, "SANDISK-1000", fp)));
}

void labelAndSizeNeverReplaceAUuid(const fs::path &root)
{
    const std::string fp = serialized(makeLibrary(40, 1));
    const fs::path archive = firstBackup(root, "AAAA-1111", fp);
    const fs::path stick = makeStick(root, "second");
    refusedAndUntouched(optionsFor(stick, archive, "SANDISK-1000", serialized(makeLibrary(40, 2))), archive);
    const BackupStickOptions options = optionsFor(stick, archive, "SANDISK-1000", fp);
    assert(completes(options));
    assert(BackupStick::preview(options).previousIdentifier == "AAAA-1111");
}

// No library to go by: too small, or not readable. The stick's "(2)" is
// updated by its files, not copied again on every run, and not overwritten
// by a stick with other files.
void aSecondBackupWithoutAUsableLibrary(const fs::path &root)
{
    int n = 0;
    for (const std::string &fp : {serialized(makeLibrary(3, 1)), std::string()}) {
        const fs::path here = root / std::to_string(++n);
        const fs::path stick = makeStick(here, "one");
        fs::create_directories(here);
        for (const std::string identifier : {"SANDISK-1000", ""}) {
            const fs::path archive = here / ("SANDISK (2)" + identifier + ".zip");
            BackupStickOptions options = optionsFor(stick, archive, identifier, fp);
            options.laterName = true;
            assert(completes(options));
            std::ofstream(stick / "Contents" / ("small" + identifier + ".txt"), std::ios::binary) << "new";
            assert(!BackupStick::preview(options).identifierMismatch);
            assert(completes(options));
            BackupStickOptions stranger = options;
            stranger.stickRoot = makeStick(here, "stranger");
            refusedAndUntouched(stranger, archive);
        }
    }
    // Under the plain name a small library has its fingerprint stored, so
    // the files may speak for it. Without one it is always a "(2)".
    const fs::path archive = firstBackup(root, "SANDISK-1000", serialized(makeLibrary(3, 1)));
    std::ofstream(root / "stick-one" / "Contents" / "small.txt", std::ios::binary) << "new";
    assert(completes(optionsFor(root / "stick-one", archive, "SANDISK-1000", serialized(makeLibrary(4, 1)))));
    refusedAndUntouched(optionsFor(makeStick(root, "stranger"), archive, "SANDISK-1000", serialized(makeLibrary(3, 1))),
                        archive);
    fs::remove(archive);
    firstBackup(root, "SANDISK-1000", "");
    refusedAndUntouched(optionsFor(root / "stick-one", archive, "SANDISK-1000", serialized(makeLibrary(40, 1))), archive);
}

// A first backup that was stopped and kept has no fingerprint yet: its own
// stick goes on with it, another with the same label and size does not.
void aKeptPartialGoesOn(const fs::path &root)
{
    const std::string fp = serialized(makeLibrary(40, 1));
    const fs::path stick = makeStick(root, "one");
    std::ofstream(stick / "Contents" / "b.mp3", std::ios::binary) << std::string(3000, 'b');
    const fs::path archive = root / "SANDISK.zip";
    const BackupStickOptions options = optionsFor(stick, archive, "SANDISK-1000", fp);
    BackupStickOptions stopped = options;
    CancellationToken cancel;
    stopped.cancel = cancel;
    stopped.onProgress = [&cancel](const BackupProgress &p) {
        if (p.phase == BackupProgress::Phase::Reading && p.filesDone == 1) {
            cancel.cancel();
        }
    };
    BackupStickOutcome outcome = BackupStick::execute(stopped);
    assert(outcome.status == BackupOutcomeStatus::Cancelled && outcome.pending);
    assert(outcome.pending->keep().status == BackupOutcomeStatus::KeptPartial);
    outcome.pending.reset();
    refusedAndUntouched(optionsFor(makeStick(root, "stranger"), archive, "SANDISK-1000", fp), archive);
    assert(!BackupStick::preview(options).identifierMismatch);
    assert(completes(options));
}

// Stopped, or the stick pulled, while the library is read for the question:
// that is what is said, not "another stick's".
void stoppedWhileTheLibraryIsRead(const fs::path &root)
{
    const std::string fp = serialized(makeLibrary(40, 1));
    const fs::path archive = firstBackup(root, "SANDISK-1000", fp);
    const std::string before = bytesOf(archive);
    const fs::path stick = makeStick(root, "second");
    BackupStickOptions cancelled = optionsFor(stick, archive, "SANDISK-1000", fp);
    CancellationToken cancel;
    cancelled.cancel = cancel;
    cancelled.readLibraryIdentity = [cancel]() mutable {
        cancel.cancel();
        return std::string();
    };
    const BackupStickOutcome stopped = BackupStick::execute(cancelled);
    assert(stopped.status == BackupOutcomeStatus::Cancelled && !stopped.anotherSticksBackup);
    BackupStickOptions pulled = optionsFor(stick, archive, "SANDISK-1000", fp);
    pulled.readLibraryIdentity = [stick] {
        fs::remove_all(stick);
        return std::string();
    };
    const BackupStickOutcome gone = BackupStick::execute(pulled);
    std::cout << "  pulled: " << gone.message << "\n";
    assert(gone.status == BackupOutcomeStatus::Failed && !gone.anotherSticksBackup);
    assert(bytesOf(archive) == before);
}

// #330: a stick without an identifier, on a later name, library not
// comparable: the files would call an identifier-less archive this stick's,
// but one recording another label (exact compare) is another stick's.
void anotherLabelWithoutIdentifierIsAnotherStick(const fs::path &root)
{
    const fs::path archive = firstBackup(root, "", "");  // label "SANDISK", no identifier
    const fs::path stick = root / "stick-one";           // the very files in it
    BackupStickOptions same = optionsFor(stick, archive, "", "");
    same.laterName = true;
    assert(!BackupStick::preview(same).identifierMismatch);
    BackupStickOptions other = same;
    other.stickLabel = "Sandisk";
    refusedAndUntouched(other, archive);
}

}  // namespace

int main()
{
    const fs::path scratch = seabass::testing::scratchRoot() / "backup-same-collection";
    struct Case
    {
        const char *name;
        void (*run)(const fs::path &);
    };
    const Case cases[] = {
        {"same collection, no identifier: updates", sameCollectionWithoutIdentifierUpdates},
        {"same collection, changed cues: updates", sameCollectionWithChangedCuesUpdates},
        {"legacy identifier: the library decides", legacyIdentifierFollowsTheSameRule},
        {"different collection: second backup", differentCollectionGetsASecondBackup},
        {"no stored fingerprint: second backup", noStoredFingerprintGetsASecondBackup},
        {"unreadable library: never overwrites", unreadableLibraryNeverOverwrites},
        {"two current identifiers decide alone", twoCurrentIdentifiersDecideAlone},
        {"label and size do not decide", labelAndSizeDoNotDecide},
        {"label and size never replace a UUID", labelAndSizeNeverReplaceAUuid},
        {"a (2) without a usable library", aSecondBackupWithoutAUsableLibrary},
        {"a kept partial goes on", aKeptPartialGoesOn},
        {"another label, no identifier: another stick", anotherLabelWithoutIdentifierIsAnotherStick},
        {"stopped while the library is read", stoppedWhileTheLibraryIsRead},
    };
    for (const Case &c : cases) {
        // A case's name says what it checks, with a ":" now and then, which
        // Windows refuses in a folder name; the folder gets a tamer spelling.
        std::string folder = c.name;
        for (char &ch : folder)
            if (std::string_view("<>:\"/\\|?*").find(ch) != std::string_view::npos)
                ch = '_';
        const fs::path here = scratch / folder;
        fs::remove_all(here);
        fs::create_directories(here);
        c.run(here);
        std::cout << c.name << " OK\n";
    }
    fs::remove_all(scratch);
    return 0;
}
