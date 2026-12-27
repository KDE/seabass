// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// CopyAhead: the audio of an import copied onto a stick while the
// analysis runs, under waiting names, for the save to take. What arrives,
// and what a cancel, a mismatch or a full stick leave behind.

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/track_import/copy_ahead.hpp"
#include "infrastructure/track_import/verified_file_copy.hpp"
#include "scratch_path.hpp"

using namespace seabass::infrastructure::track_import;
using seabass::infrastructure::FilesystemFlush;
using seabass::infrastructure::setFilesystemFlushForTests;
using seabass::infrastructure::hashing::Sha256;
namespace fs = std::filesystem;

namespace
{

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

std::string pattern(std::size_t size, std::uint32_t seed)
{
    std::string bytes(size, '\0');
    std::uint32_t state = seed;
    for (char &byte : bytes) {
        state = state * 1664525u + 1013904223u;
        byte = static_cast<char>(state >> 24);
    }
    return bytes;
}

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

bool hasDash(const std::string &text)
{
    return text.find("--") != std::string::npos || text.find("\xE2\x80\x94") != std::string::npos;
}

CopyAhead::Options roomy()
{
    CopyAhead::Options options;
    options.availableSpace = [](const fs::path &) {
        return std::optional<std::uint64_t>(std::uint64_t{1} << 40);
    };
    options.chunkSize = 4096;
    return options;
}

}  // namespace

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "seabass_copy_ahead_test";
    fs::remove_all(root);
    const fs::path computer = root / "computer";
    const fs::path stick = root / "stick";
    fs::create_directories(stick / "Contents");
    const std::string a = pattern(10'000, 1);
    const std::string b = pattern(20'000, 2);
    const std::string c = pattern(5'000, 3);
    write(computer / "a.mp3", a);
    write(computer / "b.flac", b);
    write(computer / "c.wav", c);
    const auto plan = [&](const std::string &album) {
        return std::vector<CopyAheadFile>{
            {computer / "a.mp3", stick / "Contents" / "Artist" / album / "a.mp3"},
            {computer / "b.flac", stick / "Contents" / "Artist" / album / "b.flac"},
            {computer / "c.wav", stick / "Contents" / "Other" / album / "c.wav"},
        };
    };

    // 1. Each file is copied, verified and renamed to its waiting name,
    //    never to its own: bytes, size and digest are recorded, every file
    //    is reported on the stick, no temporary file stays. flush() marks
    //    them flushed.
    {
        std::atomic<int> reported{0};
        CopyAhead::Options options = roomy();
        options.onStick = [&](std::size_t) {
            ++reported;
        };
        const auto files = plan("One");
        CopyAhead copy(stick, files, options);
        assert(copy.start().empty());
        copy.wait();
        assert(reported == 3 && copy.onStickCount() == 3);
        assert(copy.stopped().empty() && !copy.cancelled());
        const std::string bytes[] = {a, b, c};
        for (std::size_t i = 0; i < files.size(); ++i) {
            const auto done = copy.copied(i);
            assert(done && done->destination == files[i].destination);
            assert(done->waiting == waitingNameFor(files[i].destination));
            assert(done->bytes == bytes[i].size() && done->sha256 == Sha256::of(bytes[i]));
            assert(!done->flushed);
            assert(!fs::exists(files[i].destination));
            assert(read(done->waiting) == bytes[i]);
            assert(fileMatches(done->waiting, done->bytes, done->sha256).empty());
        }
        assert((filesUnder(stick)
                == std::vector<std::string>{"Contents/Artist/One/a.mp3.seabass-import-ok",
                                            "Contents/Artist/One/b.flac.seabass-import-ok",
                                            "Contents/Other/One/c.wav.seabass-import-ok"}));
        std::vector<std::string> flushedAt;
        setFilesystemFlushForTests([&](const std::string &path, std::error_code &) {
            flushedAt.push_back(path);
            return FilesystemFlush::Done;
        });
        assert(copy.flush().empty());
        setFilesystemFlushForTests({});
        assert(flushedAt.size() == 1);
        for (std::size_t i = 0; i < files.size(); ++i) {
            assert(copy.copied(i)->flushed);
        }
        // What the save would check: a changed byte is not the file.
        {
            std::fstream out(copy.copied(0)->waiting, std::ios::binary | std::ios::in | std::ios::out);
            out.seekp(7);
            out.put(static_cast<char>(a[7] ^ 0x5a));
        }
        assert(!fileMatches(copy.copied(0)->waiting, a.size(), Sha256::of(a)).empty());
        assert(!fileMatches(copy.copied(0)->waiting, a.size() + 1, Sha256::of(a)).empty());
        assert(!fileMatches(stick / "Contents" / "none.mp3", 1, Sha256::of(a)).empty());
        std::cout << "case 1 (copied, verified, renamed to the waiting name, "
                     "flushed once) OK\n";

        // removeCopied takes them and the folders made for them; the
        // Contents folder that was there stays.
        const auto removed = copy.removeCopied();
        assert(removed.size() == 3);
        assert(filesUnder(stick).empty());
        assert(!fs::exists(stick / "Contents" / "Artist") && !fs::exists(stick / "Contents" / "Other"));
        assert(fs::is_directory(stick / "Contents"));
        assert(!copy.copied(0) && copy.onStickCount() == 0);
        std::cout << "case 2 (removeCopied takes the copies and the folders made) OK\n";
    }

    // 3. A file that does not read back as its source leaves neither a
    //    waiting file nor a temporary one; the others still arrive.
    {
        CopyAhead::Options options = roomy();
        const auto files = plan("Three");
        fs::path temp = waitingNameFor(files[1].destination);
        temp += ImportTempSuffix;
        options.progress = [&](std::size_t index, std::uint64_t written) {
            if (index == 1 && written == b.size()) {
                std::fstream out(temp, std::ios::binary | std::ios::in | std::ios::out);
                out.seekp(100);
                out.put(static_cast<char>(b[100] ^ 0x5a));
            }
        };
        CopyAhead copy(stick, files, options);
        assert(copy.start().empty());
        copy.wait();
        assert(copy.copied(0) && !copy.copied(1) && copy.copied(2));
        assert(!copy.error(1).empty() && copy.error(0).empty());
        assert(!fs::exists(temp) && !fs::exists(waitingNameFor(files[1].destination)));
        assert(!fs::exists(files[1].destination));
        assert(copy.stopped().empty());
        seabass::infrastructure::drainDeferredCloses();
        copy.removeCopied();
        assert(filesUnder(stick).empty());
        std::cout << "case 3 (a mismatch leaves no file under any name) OK\n";
    }

    // 4. A cancel during the second file: the first, already on the stick,
    //    and the second's temporary file go with removeCopied; the third
    //    was never started, so a temporary file of its name is not this
    //    copy's and stays. A file under a destination's own name (the
    //    save's, or someone's) is never removed.
    {
        CopyAhead::Options options = roomy();
        const auto files = plan("Four");
        write(files[2].destination, "already there");
        CopyAhead *self = nullptr;
        fs::path temp = waitingNameFor(files[1].destination);
        temp += ImportTempSuffix;
        bool tempSeen = false;
        options.progress = [&](std::size_t index, std::uint64_t written) {
            if (index == 1 && written >= 8192) {
                tempSeen = fs::exists(temp);
                self->cancel();
            }
        };
        CopyAhead copy(stick, files, options);
        self = &copy;
        assert(copy.start().empty());
        copy.wait();
        assert(tempSeen);
        assert(copy.cancelled() && copy.stopped().empty());
        assert(copy.copied(0) && !copy.copied(1) && !copy.copied(2));
        // copyFileVerified took its own temporary file away; a left one
        // (a crash) would go with removeCopied as well.
        write(temp, "left by a crash");
        // The temporary file of one it never tried is another run's: kept.
        fs::path untried = waitingNameFor(files[2].destination);
        untried += ImportTempSuffix;
        write(untried, "another run's");
        seabass::infrastructure::drainDeferredCloses();
        const auto removed = copy.removeCopied();
        assert(removed.size() == 2);
        assert(read(untried) == "another run's");
        fs::remove(untried);
        assert((filesUnder(stick) == std::vector<std::string>{"Contents/Other/Four/c.wav"}));
        assert(!fs::exists(stick / "Contents" / "Artist" / "Four"));
        fs::remove_all(stick / "Contents" / "Other");
        std::cout << "case 4 (a cancel: removeCopied takes copies and temporary "
                     "files, never a final name) OK\n";
    }

    // 5. Not enough room up front: nothing is copied, and the text says
    //    what, why and what to do, without a dash.
    {
        CopyAhead::Options options = roomy();
        options.reserveBytes = 0;
        options.clusterBytes = 4096;
        // a: 12 KiB, b: 20 KiB, c: 8 KiB on the stick.
        options.availableSpace = [](const fs::path &) {
            return std::optional<std::uint64_t>(40 * 1024 - 1);
        };
        {
            CopyAhead copy(stick, plan("Five"), options);
            const std::string why = copy.start();
            assert(!why.empty() && why == copy.refusal());
            assert(why.find("do not fit") != std::string::npos && why.find("Nothing was copied") != std::string::npos);
            assert(why.find("Make room") != std::string::npos && !hasDash(why));
            copy.wait();
            assert(copy.onStickCount() == 0 && filesUnder(stick).empty());
        }
        options.availableSpace = [](const fs::path &) {
            return std::optional<std::uint64_t>(40 * 1024);
        };
        {
            CopyAhead copy(stick, plan("Five"), options);
            assert(copy.refusal().empty());
        }
        options.availableSpace = [](const fs::path &) {
            return std::optional<std::uint64_t>();
        };
        {
            CopyAhead copy(stick, plan("Five"), options);
            const std::string why = copy.start();
            assert(why.find("could not find out") != std::string::npos && !hasDash(why));
            assert(filesUnder(stick).empty());
        }
        {
            CopyAhead copy(stick, {{computer / "a.mp3", root / "elsewhere" / "a.mp3"}}, roomy());
            assert(!copy.start().empty());
            assert(!fs::exists(root / "elsewhere"));
        }
        std::cout << "case 5 (no room up front: nothing copied, a clear text) OK\n";
    }

    // 6. The stick fills while it copies (something else wrote to it): the
    //    copy stops before the file that does not fit and says why; what
    //    is on the stick stays until removeCopied.
    {
        CopyAhead::Options options = roomy();
        int asked = 0;
        options.availableSpace = [&](const fs::path &) {
            ++asked;
            // refusal, then file 0, then file 1: full.
            return std::optional<std::uint64_t>(asked <= 2 ? (std::uint64_t{1} << 40) : 1024);
        };
        CopyAhead copy(stick, plan("Six"), options);
        assert(copy.start().empty());
        copy.wait();
        assert(copy.copied(0) && !copy.copied(1) && !copy.copied(2));
        const std::string why = copy.stopped();
        assert(why.find("ran out of room") != std::string::npos && why.find("2 tracks") != std::string::npos);
        assert(!hasDash(why) && !copy.cancelled());
        copy.removeCopied();
        assert(filesUnder(stick).empty());
        std::cout << "case 6 (the stick fills during the copy: it stops and says "
                     "so) OK\n";
    }

    // 6b. The stick stops saying how much room it has (pulled): the copy
    //     stops and says so, never as a stick that ran out of room.
    {
        CopyAhead::Options options = roomy();
        int asked = 0;
        options.availableSpace = [&](const fs::path &) {
            ++asked;
            return asked <= 2 ? std::optional<std::uint64_t>(std::uint64_t{1} << 40) : std::nullopt;
        };
        CopyAhead copy(stick, plan("SixB"), options);
        assert(copy.start().empty());
        copy.wait();
        assert(copy.copied(0) && !copy.copied(1) && !copy.copied(2));
        const std::string why = copy.stopped();
        std::cout << "  6b: " << why << "\n";
        assert(why.find("ran out of room") == std::string::npos && "not a full stick");
        assert(why.find("removed") != std::string::npos && why.find("2 tracks") != std::string::npos);
        assert(!hasDash(why) && !copy.cancelled());
        copy.removeCopied();
        assert(filesUnder(stick).empty());
        std::cout << "case 6b (a stick that stops answering is not called full) OK\n";
    }

    // 7. A flush that fails marks nothing flushed, so the save does not
    //    take the files.
    {
        CopyAhead copy(stick, plan("Seven"), roomy());
        assert(copy.start().empty());
        copy.wait();
        setFilesystemFlushForTests([](const std::string &, std::error_code &error) {
            error = std::make_error_code(std::errc::io_error);
            return FilesystemFlush::Failed;
        });
        const std::string why = copy.flush();
        setFilesystemFlushForTests({});
        assert(!why.empty() && !hasDash(why));
        assert(!copy.copied(0)->flushed);
        copy.removeCopied();
        assert(filesUnder(stick).empty());
        std::cout << "case 7 (a failed flush marks nothing flushed) OK\n";
    }

    // 8. A file whose own place on the stick is taken already is not
    //    copied at all: the save's rename would refuse it, so the copy
    //    would be wasted. The others still arrive.
    {
        CopyAhead::Options options = roomy();
        const auto files = plan("Eight");
        write(files[1].destination, "already there");
        bool copiedTaken = false;
        options.progress = [&](std::size_t index, std::uint64_t) {
            copiedTaken = copiedTaken || index == 1;
        };
        CopyAhead copy(stick, files, options);
        assert(copy.start().empty());
        copy.wait();
        assert(!copiedTaken && "no byte copied for a place that is taken");
        assert(copy.copied(0) && !copy.copied(1) && copy.copied(2));
        assert(copy.error(1).find("already") != std::string::npos && !hasDash(copy.error(1)));
        assert(!fs::exists(waitingNameFor(files[1].destination)));
        assert(read(files[1].destination) == "already there");
        copy.removeCopied();
        assert((filesUnder(stick) == std::vector<std::string>{"Contents/Artist/Eight/b.flac"}));
        fs::remove_all(stick / "Contents" / "Artist");
        std::cout << "case 8 (a place taken already: not copied, nothing wasted) OK\n";
    }

    // 9. A CopyAhead that goes away without removeCopied() (a save that
    //    failed, a caller that forgot) still takes away what no save took:
    //    a file the save renamed into its place stays.
    {
        const auto files = plan("Nine");
        {
            CopyAhead copy(stick, files, roomy());
            assert(copy.start().empty());
            copy.wait();
            assert(copy.flush().empty());
            // The save took the first: renamed from its waiting name.
            fs::rename(copy.copied(0)->waiting, files[0].destination);
        }
        seabass::infrastructure::drainDeferredCloses();
        assert((filesUnder(stick) == std::vector<std::string>{"Contents/Artist/Nine/a.mp3"}));
        assert(!fs::exists(stick / "Contents" / "Other"));
        fs::remove_all(stick / "Contents" / "Artist");
        std::cout << "case 9 (the destructor removes what the save did not take) OK\n";
    }

#if !defined(_WIN32)
    // 9b. A copy whose close failed, which comes later and on another
    //     thread: the flush says so and nothing is taken as copied. One that
    //     failed on another stick meanwhile is none of this import's.
    {
        std::string failing = "a.mp3";
        seabass::infrastructure::setDeferredCloseFailureForTesting(
            [&](const std::string &name) { return name.find(failing) != std::string::npos ? EIO : 0; });
        {
            CopyAhead copy(stick, plan("NineB"), roomy());
            assert(copy.start().empty());
            copy.wait();
            assert(copy.flush().find("could not be written out to the stick") != std::string::npos);
            assert(!copy.copied(0)->flushed);
        }
        seabass::infrastructure::drainDeferredCloses();
        assert(filesUnder(stick).empty());
        failing = "elsewhere";
        {
            CopyAhead copy(stick, plan("NineB"), roomy());
            assert(copy.start().empty());
            const fs::path other = stick.parent_path() / "elsewhere.jpg";
            assert(seabass::infrastructure::writeFileDurablyAtomic(seabass::pathToUtf8(other), "jpeg"));
            copy.wait();
            assert(copy.flush().empty());
            fs::remove(other);
        }
        seabass::infrastructure::setDeferredCloseFailureForTesting({});
        seabass::infrastructure::drainDeferredCloses();
        fs::remove_all(stick / "Contents");
        std::cout << "case 9b (a copy that could not be closed fails the flush, another stick's does not) OK\n";
    }
#endif

    // 10. A waiting file left by an import that was interrupted (the
    //     stick pulled): the next copy to that place replaces it, and the
    //     import's sweep leaves the waiting files a live copy holds while
    //     it takes one nothing holds.
    {
        const auto files = plan("Ten");
        const fs::path stale = waitingNameFor(files[0].destination);
        write(stale, "left by an import that was interrupted");
        const fs::path elsewhere = files[0].destination.parent_path() / "gone.mp3.seabass-import-ok";
        write(elsewhere, "left too");
        {
            CopyAhead copy(stick, files, roomy());
            assert(copy.start().empty());
            copy.wait();
            assert(copy.copied(0) && copy.error(0).empty());
            assert(read(stale) == a);
            const std::vector<fs::path> swept = sweepImportLeftovers(stick, files[0].destination.parent_path());
            assert(swept.size() == 1 && swept[0].filename() == "gone.mp3.seabass-import-ok");
            assert(read(stale) == a && read(waitingNameFor(files[1].destination)) == b);
        }
        seabass::infrastructure::drainDeferredCloses();
        // Gone with the copy: what it held is no longer held.
        write(stale, "left again");
        assert(sweepImportLeftovers(stick, files[0].destination.parent_path()).size() == 1);
        assert(filesUnder(stick).empty());
        fs::remove_all(stick / "Contents" / "Artist");
        fs::remove_all(stick / "Contents" / "Other");
        std::cout << "case 10 (a waiting file nothing holds is replaced, and swept) OK\n";
    }

    // 11. Two files of one import for one place: the first is copied, the
    //     second is not, and says why; removeCopied() still takes the
    //     first.
    {
        auto files = plan("Eleven");
        files[1].destination = files[0].destination;
        CopyAhead copy(stick, files, roomy());
        assert(copy.start().empty());
        copy.wait();
        assert(copy.copied(0) && !copy.copied(1) && copy.copied(2));
        assert(copy.error(1).find("twice") != std::string::npos && !hasDash(copy.error(1)));
        assert(read(waitingNameFor(files[0].destination)) == a);
        assert(copy.removeCopied().size() == 2);
        assert(filesUnder(stick).empty());
        std::cout << "case 11 (one place twice in an import: copied once) OK\n";
    }

    // 12. One file makes a folder, the next a folder inside it:
    //     removeCopied() takes both, the inner one first.
    {
        const std::vector<CopyAheadFile> files{
            {computer / "a.mp3", stick / "Contents" / "Twelve" / "a.mp3"},
            {computer / "b.flac", stick / "Contents" / "Twelve" / "Inner" / "b.flac"},
        };
        CopyAhead copy(stick, files, roomy());
        assert(copy.start().empty());
        copy.wait();
        assert(copy.copied(0) && copy.copied(1));
        assert(copy.removeCopied().size() == 2);
        assert(!fs::exists(stick / "Contents" / "Twelve"));
        assert(fs::is_directory(stick / "Contents"));
        std::cout << "case 12 (folders made by two files go, deepest first) OK\n";
    }

    // 13. A name with no room for its waiting name and that one's
    //     temporary name (37 characters more, 255 in all) is not copied
    //     ahead: the save copies it. Counted in UTF-16 units, as FAT32
    //     and exFAT count: a character beyond the basic plane is two.
    {
        const std::string fits = std::string(214, 'a') + ".mp3";  // 218 + 37 = 255
        const std::string tooLong = std::string(215, 'a') + ".mp3";
        assert(roomForWaitingName(stick / fits) && !roomForWaitingName(stick / tooLong));
        const std::string e = "\xC3\xA9";  // one unit, two bytes
        const std::string note = "\xF0\x9F\x8E\xB5";  // two units, four bytes
        std::string accented;
        for (int i = 0; i < 214; ++i) {
            accented += e;
        }
        assert(roomForWaitingName(stick / seabass::pathFromUtf8(accented + ".mp3")));
        std::string notes;
        for (int i = 0; i < 107; ++i) {
            notes += note;
        }
        assert(roomForWaitingName(stick / seabass::pathFromUtf8(notes + ".mp3"))
               && !roomForWaitingName(stick / seabass::pathFromUtf8(notes + "a.mp3")));

        const std::vector<CopyAheadFile> files{{computer / "a.mp3", stick / "Contents" / "Thirteen" / tooLong}};
        CopyAhead copy(stick, files, roomy());
        assert(copy.start().empty());
        copy.wait();
        assert(!copy.copied(0));
        assert(copy.error(0).find("has too long a name") != std::string::npos && !hasDash(copy.error(0)));
        assert(copy.removeCopied().empty());
        assert(filesUnder(stick / "Contents" / "Thirteen").empty());
        std::cout << "case 13 (a name with no room for its waiting name is left to the save) OK\n";
    }

    // 14. Inside the stick, with case folded as on Windows, and not
    //     otherwise. On Linux this shows the helper; that the copy folds
    //     case on Windows (inside() passes true there) only compiles here.
    {
        assert(pathInside("/media/STICK", "/media/stick/Contents/a.mp3", true));
        assert(!pathInside("/media/STICK", "/media/stick/Contents/a.mp3", false));
        assert(pathInside("/media/STICK", "/media/STICK/Contents/a.mp3", false));
        assert(!pathInside("/media/STICK", "/media/STICK", true));
        assert(!pathInside("/media/STICK", "/media/STICK2/a.mp3", true));
        assert(!pathInside("/media/STICK", "/media/STICK/../other/a.mp3", true));
        assert(pathInside(seabass::pathFromUtf8("/media/\xC3\x96L"), seabass::pathFromUtf8("/media/\xC3\xB6l/a.mp3"), true));
        std::cout << "case 14 (inside the stick, case folded on request) OK\n";
    }

    // 15. Resume: a waiting file an interrupted import left whole, the
    //     same bytes as the source, is taken as it is: not one byte is
    //     copied again, and it is recorded as any copy is (bytes, digest,
    //     the source's time). One of the same size with other bytes, and
    //     a temporary file, are never taken: copied again.
    {
        const auto files = plan("Fifteen");
        write(waitingNameFor(files[0].destination), a);
        std::string other = b;
        other[100] = static_cast<char>(other[100] ^ 0x5a);
        write(waitingNameFor(files[1].destination), other);
        fs::path temp = waitingNameFor(files[2].destination);
        temp += ImportTempSuffix;
        write(temp, c);
        std::atomic<std::uint64_t> written[3] = {0, 0, 0};
        std::atomic<int> reported{0};
        CopyAhead::Options options = roomy();
        options.progress = [&](std::size_t index, std::uint64_t bytes) {
            written[index] += bytes;
        };
        options.onStick = [&](std::size_t) {
            ++reported;
        };
        CopyAhead copy(stick, files, options);
        assert(copy.start().empty());
        copy.wait();
        assert(reported == 3 && copy.onStickCount() == 3);
        assert(written[0] == 0);
        assert(written[1] > 0 && written[2] > 0);
        const auto kept = copy.copied(0);
        assert(kept && kept->bytes == a.size() && kept->sha256 == Sha256::of(a) && !kept->flushed);
        assert(kept->sourceModified == fs::last_write_time(files[0].source));
        assert(read(waitingNameFor(files[1].destination)) == b);
        assert(read(waitingNameFor(files[2].destination)) == c && !fs::exists(temp));
        // Taken, it is this import's: a cancel of it takes it away.
        assert(copy.removeCopied().size() == 3);
        assert(filesUnder(stick).empty());
        fs::remove_all(stick / "Contents" / "Artist");
        fs::remove_all(stick / "Contents" / "Other");
        std::cout << "case 15 (a whole leftover of the same bytes is taken, not copied again) OK\n";
    }

    seabass::infrastructure::drainDeferredCloses();
    fs::remove_all(root);
    std::cout << "ALL COPY AHEAD CASES PASSED\n";
    return 0;
}
