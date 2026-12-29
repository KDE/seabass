// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// copyFileVerified: one audio file copied onto a stick for the track
// import. What arrives, and what is left behind when it does not.

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/no_replace_rename.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_file_writer.hpp"
#include "infrastructure/track_import/verified_file_copy.hpp"
#include "scratch_path.hpp"

using namespace seabass::infrastructure::track_import;
using seabass::infrastructure::hashing::Sha256;
namespace fs = std::filesystem;

namespace
{

// Every path under `folder`, links included and not followed.
std::vector<std::string> filesUnderAll(const fs::path &folder)
{
    std::vector<std::string> found;
    for (const auto &entry : fs::recursive_directory_iterator(folder)) {
        found.push_back(entry.path().generic_string());  // narrow-ok: ASCII test names
    }
    std::sort(found.begin(), found.end());
    return found;
}

void write(const fs::path &path, const std::string &bytes)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    assert(out.good());
}

std::string read(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    assert(in.good());
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// Bytes that differ from place to place, so a piece written twice or in
// the wrong order is another file.
std::string pattern(std::size_t size)
{
    std::string bytes(size, '\0');
    std::uint32_t state = 12345;
    for (char &byte : bytes) {
        state = state * 1664525u + 1013904223u;
        byte = static_cast<char>(state >> 24);
    }
    return bytes;
}

// Every file under `folder`, relative, sorted.
std::vector<std::string> filesUnder(const fs::path &folder)
{
    std::vector<std::string> found;
    if (!fs::exists(folder)) {
        return found;
    }
    for (const auto &entry : fs::recursive_directory_iterator(folder)) {
        if (!entry.is_directory()) {
            found.push_back(entry.path().lexically_relative(folder).generic_string());  // narrow-ok: ASCII test names
        }
    }
    std::sort(found.begin(), found.end());
    return found;
}

}  // namespace

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "seabass_verified_file_copy_test";
    fs::remove_all(root);
    const fs::path computer = root / "computer";
    const fs::path stick = root / "stick";
    fs::create_directories(stick);

    // 1. The file arrives whole in a folder that was not there, in
    //    pieces smaller than itself: bytes, size, digest, modification
    //    time, and no temporary file beside it. Progress ends at the size.
    {
        const std::string bytes = pattern(10'000);
        write(computer / "song.mp3", bytes);
        const auto modified = fs::file_time_type::clock::now() - std::chrono::hours(24 * 400);
        fs::last_write_time(computer / "song.mp3", modified);

        FileCopyOptions options;
        options.chunkSize = 4096;
        std::vector<std::uint64_t> seen;
        options.progress = [&](std::uint64_t soFar) { seen.push_back(soFar); };
        const fs::path destination = stick / "Contents" / "Someone" / "An Album" / "song.mp3";
        const FileCopyResult result = copyFileVerified(computer / "song.mp3", destination, options);
        assert(result.copied && !result.cancelled && result.error.empty());
        assert(result.bytes == 10'000);
        assert(result.sha256 == Sha256::of(bytes));
        assert(read(destination) == bytes);
        assert(fs::last_write_time(destination) == fs::last_write_time(computer / "song.mp3"));
        assert((seen == std::vector<std::uint64_t>{4096, 8192, 10'000}));
        assert((filesUnder(stick) == std::vector<std::string>{"Contents/Someone/An Album/song.mp3"}));
        assert(read(computer / "song.mp3") == bytes);
        std::cout << "case 1 (the file arrives whole, with its time, and nothing beside it) OK\n";
    }

    // 1b. A folder at the temporary name when the copy gets its own: the
    //     song's name does not become that folder.
    {
        write(computer / "swapped.mp3", pattern(700));
        seabass::infrastructure::beforePlacingWrittenFileForTesting = [](const fs::path &temp) {
            fs::remove(temp);
            fs::create_directory(temp);
        };
        const FileCopyResult result = copyFileVerified(computer / "swapped.mp3", stick / "Contents" / "swapped.mp3", {});
        seabass::infrastructure::beforePlacingWrittenFileForTesting = nullptr;
        assert(!result.copied && result.error.find("another program changed its temporary file") != std::string::npos);
        assert(!fs::exists(stick / "Contents" / "swapped.mp3"));

        fs::path swapped = stick / "Contents" / "swapped.mp3";
        swapped += ImportTempSuffix;
        assert(!fs::exists(swapped) && "nothing is left at the temporary name either");

        // Gone, as when the stick is pulled: that is nobody's change.
        seabass::infrastructure::beforePlacingWrittenFileForTesting = [](const fs::path &temp) { fs::remove(temp); };
        const FileCopyResult gone = copyFileVerified(computer / "swapped.mp3", stick / "Contents" / "swapped.mp3", {});
        seabass::infrastructure::beforePlacingWrittenFileForTesting = nullptr;
        const std::string goneText = "could not place swapped.mp3: its new copy was gone from the stick before it got its name. "
                                     "Check that the stick is plugged in, then import it again.";
        assert(!gone.copied && gone.error == goneText);
        assert(!fs::exists(stick / "Contents" / "swapped.mp3"));

        // The same when it goes after that look, right before the rename.
        FileCopyOptions lateGone;
        lateGone.beforePlacing = [&](auto &&...) { fs::remove(swapped); };
        const FileCopyResult late = copyFileVerified(computer / "swapped.mp3", stick / "Contents" / "swapped.mp3", lateGone);
        assert(!late.copied && late.error == goneText);
        assert(!fs::exists(stick / "Contents" / "swapped.mp3"));
        std::cout << "case 1b (a folder at the temporary name does not become the song) OK\n";
    }

    // 1c. A file another program puts at the song's name after the last look
    //     at it, right before the rename: not replaced, whichever way the
    //     filesystem lets the file be renamed (#583).
    {
        using seabass::infrastructure::NoReplaceRenameWays;
        write(computer / "raced.mp3", pattern(700));
        const fs::path destination = stick / "Contents" / "raced.mp3";
        for (const auto ways : {NoReplaceRenameWays::All, NoReplaceRenameWays::WithoutAtomicRename,
                                NoReplaceRenameWays::CheckThenRenameOnly}) {
            fs::remove(destination);
            bool raced = false;
            seabass::infrastructure::setNoReplaceRenameWaysForTests(ways);
            seabass::infrastructure::beforePlacingWrittenFileForTesting = [&](const fs::path &) {
                write(destination, "someone's");
                raced = true;
            };
            const FileCopyResult result = copyFileVerified(computer / "raced.mp3", destination, {});
            seabass::infrastructure::beforePlacingWrittenFileForTesting = nullptr;
            seabass::infrastructure::setNoReplaceRenameWaysForTests(NoReplaceRenameWays::All);
            assert(raced && "the file came while the copy was made");
            assert(read(destination) == "someone's" && "the other program's file is not replaced");
            assert(!result.copied && result.error.find("not replaced") != std::string::npos);
            fs::path temp = destination;
            temp += ImportTempSuffix;
            assert(!fs::exists(temp) && "the copy's temporary file is gone");
        }
        fs::remove(destination);
        std::cout << "case 1c (a file that comes right before the rename is not replaced) OK\n";
    }

    // 1d. A song nobody else flushes is on the medium, whole, before it gets
    //     its name: a library may name it from then on.
    {
        using seabass::infrastructure::stick_backup::archiveBarrierHookForTesting;
        const std::string song = pattern(5000);
        write(computer / "flushed.mp3", song);
        const fs::path destination = stick / "Contents" / "flushed.mp3";
        fs::path temporary = destination;
        temporary += ImportTempSuffix;
        int flushes = 0;
        archiveBarrierHookForTesting() = [&](const fs::path &file) {
            assert(file == temporary && read(temporary) == song);
            assert(!fs::exists(destination) && "not at its name before it is on the medium");
            ++flushes;
        };
        assert(copyFileVerified(computer / "flushed.mp3", destination, {}).copied);
        assert(flushes == 1 && read(destination) == song);

        // Flushed with the others by the caller: not here.
        fs::remove(destination);
        FileCopyOptions together;
        together.flushEach = false;
        assert(copyFileVerified(computer / "flushed.mp3", destination, together).copied);
        assert(flushes == 1);

        // The stick refuses the flush: no song, and nothing left of it.
        fs::remove(destination);
        archiveBarrierHookForTesting() = [](const fs::path &) { throw std::runtime_error("the stick said no"); };
        const FileCopyResult refused = copyFileVerified(computer / "flushed.mp3", destination, {});
        archiveBarrierHookForTesting() = nullptr;
        assert(!refused.copied && refused.error.find("could not copy") != std::string::npos);
        assert(!fs::exists(destination) && !fs::exists(temporary));
        std::cout << "case 1d (a song is on the medium before it gets its name) OK\n";
    }

    // 2. A file that is there is never replaced, and is as it was.
    {
        write(computer / "other.mp3", pattern(500));
        const fs::path destination = stick / "Contents" / "Someone" / "An Album" / "song.mp3";
        const std::string before = read(destination);
        const FileCopyResult result = copyFileVerified(computer / "other.mp3", destination, {});
        assert(!result.copied && !result.cancelled);
        assert(result.error.find("already") != std::string::npos);
        assert(read(destination) == before);
        assert(filesUnder(stick).size() == 1);
        std::cout << "case 2 (a file on the stick is not replaced) OK\n";
    }

    // 3. What an interrupted copy left under the temporary name is not
    //    the start of the next copy: longer than the new file, and the
    //    new file still arrives as itself.
    {
        const fs::path destination = stick / "Contents" / "left.mp3";
        fs::path leftover = destination;
        leftover += ImportTempSuffix;
        write(leftover, pattern(9'000));
        const std::string bytes = pattern(3'000);
        write(computer / "left.mp3", bytes);
        const FileCopyResult result = copyFileVerified(computer / "left.mp3", destination, {});
        assert(result.copied);
        assert(read(destination) == bytes);
        assert(!fs::exists(leftover));
        std::cout << "case 3 (a leftover temporary file is not part of the next copy) OK\n";
    }

    // 4. A cancel between two pieces: nothing under the name, nothing
    //    under the temporary name, and it is a cancel, not an error.
    {
        write(computer / "long.wav", pattern(50'000));
        FileCopyOptions options;
        options.chunkSize = 4096;
        std::uint64_t furthest = 0;
        options.progress = [&](std::uint64_t soFar) {
            furthest = soFar;
            if (soFar >= 8192) {
                options.cancel.cancel();
            }
        };
        const auto before = filesUnder(stick);
        const FileCopyResult result = copyFileVerified(computer / "long.wav", stick / "Contents" / "long.wav", options);
        assert(result.cancelled && !result.copied && result.error.empty());
        assert(furthest == 8192);  // it stopped there, not after writing the rest
        assert(filesUnder(stick) == before);

        // The folders made for it go again; one that was there stays.
        const FileCopyResult deep =
            copyFileVerified(computer / "long.wav", stick / "Contents" / "New Artist" / "New Album" / "long.wav", options);
        assert(deep.cancelled);
        assert(!fs::exists(stick / "Contents" / "New Artist"));
        assert(fs::is_directory(stick / "Contents"));
        std::cout << "case 4 (a cancel leaves nothing) OK\n";
    }

    // 5. What cannot be copied says so and leaves nothing: no source, a
    //    folder offered as the source, a file in the way of the
    //    destination's folder.
    {
        const auto before = filesUnder(stick);
        FileCopyResult result = copyFileVerified(computer / "missing.mp3", stick / "Contents" / "missing.mp3", {});
        assert(!result.copied && !result.cancelled && !result.error.empty());
        result = copyFileVerified(computer, stick / "Contents" / "folder.mp3", {});
        assert(!result.copied && !result.error.empty());

        write(stick / "Blocked", "a file where a folder is wanted");
        result = copyFileVerified(computer / "song.mp3", stick / "Blocked" / "Artist" / "song.mp3", {});
        assert(!result.copied && !result.cancelled && !result.error.empty());
        auto after = filesUnder(stick);
        after.erase(std::remove(after.begin(), after.end(), "Blocked"), after.end());
        assert(after == before);
        std::cout << "case 5 (what cannot be copied says so and leaves nothing) OK\n";
    }

    // 6. A file of no bytes is a file: it arrives as one, and its digest
    //    is that of nothing.
    {
        write(computer / "empty.mp3", "");
        const FileCopyResult result = copyFileVerified(computer / "empty.mp3", stick / "Contents" / "empty.mp3", {});
        assert(result.copied && result.bytes == 0);
        assert(result.sha256 == Sha256::of(std::string_view{}));
        assert(fs::file_size(stick / "Contents" / "empty.mp3") == 0);
        std::cout << "case 6 (an empty file arrives as one) OK\n";
    }

    // 7. A source written to while it is read, at the same size, is not
    //    one file's bytes: not imported, and nothing left.
    {
        write(computer / "tagged.mp3", pattern(20'000));
        FileCopyOptions options;
        options.chunkSize = 4096;
        bool rewritten = false;
        options.progress = [&](std::uint64_t soFar) {
            if (soFar >= 8192 && !rewritten) {
                rewritten = true;
                std::fstream in(computer / "tagged.mp3", std::ios::binary | std::ios::in | std::ios::out);
                // Ahead of what has been read, so the copy would carry
                // bytes of both files.
                in.seekp(15'000);
                in.write("ANOTHER TAG", 11);
                in.close();
                assert(in.good());
                // Another time whatever the filesystem's clock resolves.
                fs::last_write_time(computer / "tagged.mp3", fs::file_time_type::clock::now() + std::chrono::hours(1));
            }
        };
        const FileCopyResult result =
            copyFileVerified(computer / "tagged.mp3", stick / "Tagged" / "tagged.mp3", options);
        assert(rewritten && fs::file_size(computer / "tagged.mp3") == 20'000);
        assert(!result.copied && !result.cancelled);
        assert(result.error.find("changed") != std::string::npos);
        assert(!fs::exists(stick / "Tagged"));
        std::cout << "case 7 (a source rewritten in place during the copy is not imported) OK\n";
    }

    // 8. A file offered under the temporary name of its own destination
    //    is refused before it is emptied.
    {
        const fs::path destination = stick / "Contents" / "self.mp3";
        fs::path leftover = destination;
        leftover += ImportTempSuffix;
        const std::string bytes = pattern(700);
        write(leftover, bytes);
        const FileCopyResult result = copyFileVerified(leftover, destination, {});
        assert(!result.copied && !result.error.empty());
        assert(read(leftover) == bytes);
        assert(!fs::exists(destination));
        fs::remove(leftover);
        std::cout << "case 8 (a leftover is not copied onto itself) OK\n";
    }

    // 9. sweepImportLeftovers takes the leftovers of interrupted copies
    //    out of the folder named: files with exactly that suffix, directly
    //    in it. Not a file whose name only has the suffix inside it, not a
    //    folder of that name, not one below, not a folder outside the
    //    stick; never through a link.
    {
        const fs::path album = stick / "Contents" / "Swept" / "Album";
        const auto leftoverOf = [](const fs::path &file) {
            fs::path leftover = file;
            leftover += ImportTempSuffix;
            return leftover;
        };
        write(leftoverOf(album / "one.mp3"), pattern(900));
        write(leftoverOf(album / "two.flac"), pattern(300));
        write(album / "kept.mp3", pattern(100));
        write(album / "kept.seabass-import-tmp.mp3", pattern(100));
        write(album / "kept.seabass-import-tmpx", pattern(100));
        fs::create_directories(leftoverOf(album / "a folder"));
        write(leftoverOf(album / "Deeper" / "below.mp3"), pattern(100));
        const fs::path outside = root / "outside";
        write(leftoverOf(outside / "elsewhere.mp3"), pattern(100));
        // The suffix alone is no name of a copy: kept.
        write(album / ImportTempSuffix, pattern(10));

        // Outside the stick, and a path that leaves it: nothing.
        assert(sweepImportLeftovers(stick, outside).empty());
        assert(sweepImportLeftovers(stick, stick / ".." / "outside").empty());
        assert(fs::exists(leftoverOf(outside / "elsewhere.mp3")));
        // Not there: nothing, and no error.
        assert(sweepImportLeftovers(stick, stick / "Contents" / "Nobody").empty());

#if !defined(_WIN32)
        // A link to a leftover outside is not removed, nor its target; a
        // folder reached through a link is not looked into.
        fs::create_symlink(leftoverOf(outside / "elsewhere.mp3"), leftoverOf(album / "link.mp3"));
        fs::create_directory_symlink(outside, stick / "Contents" / "Linked");
        assert(sweepImportLeftovers(stick, stick / "Contents" / "Linked").empty());
        assert(fs::exists(leftoverOf(outside / "elsewhere.mp3")));
#endif

        const std::vector<fs::path> removed = sweepImportLeftovers(stick, album);
        assert(removed.size() == 2);
        assert(!fs::exists(leftoverOf(album / "one.mp3")) && !fs::exists(leftoverOf(album / "two.flac")));
        assert(read(album / "kept.mp3") == pattern(100));
        assert(fs::exists(album / "kept.seabass-import-tmp.mp3") && fs::exists(album / "kept.seabass-import-tmpx"));
        assert(fs::is_directory(leftoverOf(album / "a folder")));
        assert(fs::exists(leftoverOf(album / "Deeper" / "below.mp3")));
        assert(fs::exists(album / ImportTempSuffix));
        assert(fs::exists(leftoverOf(outside / "elsewhere.mp3")));
#if !defined(_WIN32)
        assert(fs::is_symlink(fs::symlink_status(leftoverOf(album / "link.mp3"))));
#endif
        std::cout << "case 9 (leftovers swept from the folder named, and nothing else) OK\n";
    }

    // 9b. A large file is sent on to the stick every megabyte while it is
    //     copied, a small one never (#525); a stick that refuses it then
    //     stops the copy, says so and is left as it was.
    {
        namespace stick_backup = seabass::infrastructure::stick_backup;
        std::size_t settled = 0;
        int refuse = 0;
        stick_backup::archiveSettleFailsForTesting() = [&] { return ++settled == 2 ? refuse : 0; };
        const std::string large = pattern((std::size_t{3} << 20) + 1000);
        write(computer / "large.wav", large);
        write(computer / "small.mp3", pattern((std::size_t{1} << 20) - 1));
        const FileCopyResult small = copyFileVerified(computer / "small.mp3", stick / "Sent" / "small.mp3", {});
        assert(small.copied && settled == 0);
        const FileCopyResult whole = copyFileVerified(computer / "large.wav", stick / "Sent" / "large.wav", {});
        assert(whole.copied && settled == 3);
        assert(read(stick / "Sent" / "large.wav") == large);
        settled = 0;
        refuse = EIO;
        const FileCopyResult refused = copyFileVerified(computer / "large.wav", stick / "Refused" / "large.wav", {});
        stick_backup::archiveSettleFailsForTesting() = {};
        assert(!refused.copied && settled == 2 && refused.error.find("large.wav") != std::string::npos);
        assert(filesUnder(stick / "Refused").empty() && !fs::exists(stick / "Refused"));
        std::cout << "case 9b (a large file is sent on as it is copied, and a refusal stops it) OK\n";
    }

#if !defined(_WIN32)
    // 10. The copy's descriptor goes to the close pool once the file is
    //     flushed, and the call can still fail after that: a cancel during
    //     the read-back, a read-back that does not match, a place taken
    //     meanwhile. Each leaves no temporary file, and the pool has the
    //     descriptor (still pending, since every close waits) until it is
    //     drained.
    {
        using seabass::infrastructure::deferredClosesPending;
        using seabass::infrastructure::drainDeferredCloses;
        using seabass::infrastructure::setDeferredCloseDelayForTesting;
        const std::string bytes = pattern(20'000);
        write(computer / "late.mp3", bytes);
        // The last progress call comes after the last piece and before the
        // flush and the hand-over: what is done there lands after the
        // copy's own loop.
        const auto lastPiece = [&](FileCopyOptions &options, std::function<void()> action) {
            options.chunkSize = 4096;
            options.progress = [&bytes, action](std::uint64_t soFar) {
                if (soFar == bytes.size()) {
                    action();
                }
            };
        };
        const auto leftNothing = [&](const fs::path &folder, const std::vector<std::string> &expected) {
            assert(filesUnder(folder) == expected);
            assert(deferredClosesPending() > 0 && "the descriptor went to the pool");
            drainDeferredCloses();
            assert(deferredClosesPending() == 0);
        };
        drainDeferredCloses();
        setDeferredCloseDelayForTesting(400);

        {
            FileCopyOptions options;
            lastPiece(options, [&] { options.cancel.cancel(); });
            const FileCopyResult result = copyFileVerified(computer / "late.mp3", stick / "Late" / "a" / "late.mp3", options);
            assert(result.cancelled && !result.copied && result.error.empty());
            leftNothing(stick / "Late", {});
        }
        {
            const fs::path destination = stick / "Late" / "b" / "late.mp3";
            fs::path temp = destination;
            temp += ImportTempSuffix;
            FileCopyOptions options;
            lastPiece(options, [&] {
                // Another byte where the copy wrote: what is read back is
                // not what was read.
                std::fstream out(temp, std::ios::binary | std::ios::in | std::ios::out);
                out.seekp(100);
                out.put(static_cast<char>(bytes[100] ^ 0x5a));
                out.close();
                assert(out.good());
            });
            const FileCopyResult result = copyFileVerified(computer / "late.mp3", destination, options);
            assert(!result.copied && !result.cancelled);
            assert(result.error.find("did not arrive") != std::string::npos);
            leftNothing(stick / "Late", {});
        }
        {
            const fs::path destination = stick / "Late" / "c" / "late.mp3";
            FileCopyOptions options;
            lastPiece(options, [&] { write(destination, "someone else's"); });
            const FileCopyResult result = copyFileVerified(computer / "late.mp3", destination, options);
            assert(!result.copied && !result.cancelled);
            assert(result.error.find("already") != std::string::npos);
            assert(read(destination) == "someone else's");
            leftNothing(stick / "Late", {"c/late.mp3"});
        }
        setDeferredCloseDelayForTesting(0);
        std::cout << "case 10 (cancel, mismatch and a taken place after the hand-over to the close pool leave "
                     "nothing, and the pool drains) OK\n";
    }
#endif

    // 11. Library Health's look for what interrupted imports left
    //     (findImportLeftovers): every file under Contents, at any depth,
    //     whose name ends in exactly one of the two suffixes, a whole
    //     waiting file told from a temporary one; read only. Not a file
    //     that only has the suffix inside its name, nor the suffix alone,
    //     nor a folder, nor anything a live copy holds, nor what is
    //     reached through a link, nor anything outside Contents.
    //     importLeftoverRefusal() says the same of one path at the time
    //     of a remove, and why not otherwise.
    {
        const fs::path health = root / "health";
        const fs::path contents = health / "Contents";
        fs::path waiting = contents / "A" / "B" / "one.mp3";
        waiting += ImportVerifiedSuffix;
        fs::path temp = contents / "A" / "two.flac";
        temp += ImportTempSuffix;
        fs::path held = contents / "A" / "held.mp3";
        held += ImportVerifiedSuffix;
        fs::path outsideContents = health / "PIONEER" / "x.mp3";
        outsideContents += ImportVerifiedSuffix;
        write(waiting, pattern(700));
        write(temp, pattern(300));
        write(held, pattern(10));
        write(outsideContents, pattern(10));
        write(contents / "A" / "kept.mp3", pattern(10));
        write(contents / "A" / "kept.seabass-import-ok.mp3", pattern(10));
        write(contents / "A" / ImportVerifiedSuffix, pattern(10));
        fs::path folder = contents / "A" / "folder";
        folder += ImportVerifiedSuffix;
        fs::create_directories(folder);
        assert(holdImportWaitingFile(held));
#if !defined(_WIN32)
        const fs::path elsewhere = root / "elsewhere";
        fs::path linkedTarget = elsewhere / "far.mp3";
        linkedTarget += ImportVerifiedSuffix;
        write(linkedTarget, pattern(10));
        fs::create_directory_symlink(elsewhere, contents / "Linked");
        fs::path fileLink = contents / "A" / "link.mp3";
        fileLink += ImportVerifiedSuffix;
        fs::create_symlink(linkedTarget, fileLink);
#endif
        const auto before = filesUnderAll(health);
        auto found = findImportLeftovers(health, {});
        std::sort(found.begin(), found.end(), [](const auto &l, const auto &r) { return l.path < r.path; });
        assert(found.size() == 2);
        assert(found[0].path == waiting && found[0].whole && found[0].bytes == 700);
        assert(found[1].path == temp && !found[1].whole && found[1].bytes == 300);
        assert(filesUnderAll(health) == before);

        assert(importLeftoverRefusal(health, waiting).empty());
        assert(importLeftoverRefusal(health, temp).empty());
        const auto refused = [&](const fs::path &path) {
            const std::string why = importLeftoverRefusal(health, path);
            assert(!why.empty() && why.find("--") == std::string::npos);
            return why;
        };
        refused(held);
        refused(outsideContents);
        refused(contents / "A" / "kept.mp3");
        refused(contents / "A" / "kept.seabass-import-ok.mp3");
        refused(contents / "A" / ImportVerifiedSuffix);
        refused(folder);
        refused(contents / "A" / "gone.mp3.seabass-import-ok");
#if !defined(_WIN32)
        refused(fileLink);
        refused(contents / "Linked" / "far.mp3.seabass-import-ok");
#endif
        releaseImportWaitingFile(held);
        found = findImportLeftovers(health, {});
        assert(found.size() == 3);
        // A cancel stops the look.
        seabass::application::CancellationToken cancelled;
        cancelled.cancel();
        bool stopped = false;
        try {
            (void)findImportLeftovers(health, cancelled);
        } catch (const seabass::application::OperationCancelled &) {
            stopped = true;
        }
        assert(stopped);
        // No Contents: nothing, and no error.
        assert(findImportLeftovers(root / "nothing", {}).empty());
        std::cout << "case 11 (Library Health finds the leftovers under Contents, and only those) OK\n";
    }

    // 12. The temporary file of a copy a live CopyAhead is making
    //     ("<waiting>.seabass-import-tmp", the waiting name held) is not a
    //     leftover: Library Health neither lists it nor lets it be
    //     removed while that copy runs, and the sweep keeps it.
    {
        const fs::path health = root / "health12";
        const fs::path folder = health / "Contents" / "A";
        fs::path waiting = folder / "copying.mp3";
        waiting += ImportVerifiedSuffix;
        fs::path temp = waiting;
        temp += ImportTempSuffix;
        write(temp, pattern(100));
        assert(holdImportWaitingFile(waiting));
        assert(findImportLeftovers(health, {}).empty());
        assert(!importLeftoverRefusal(health, temp).empty());
        assert(sweepImportLeftovers(health, folder).empty());
        assert(fs::exists(temp));
        releaseImportWaitingFile(waiting);
        assert(findImportLeftovers(health, {}).size() == 1);
        assert(importLeftoverRefusal(health, temp).empty());
        std::cout << "case 12 (the temporary file of a live copy is held with its waiting name) OK\n";
    }

    fs::remove_all(root);
    std::cout << "ALL VERIFIED FILE COPY CASES PASSED\n";
    return 0;
}
