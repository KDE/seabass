// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// What is carried over from a damaged analysis file (#362), on a pair
// rekordbox wrote (tests/fixtures/testshark_t73): cut short at every
// length, a broken length, a broken cue list, an empty file. Never a cue
// list that is not whole, and never silence about one that is gone.

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

#include "infrastructure/rekordbox/anlz_analysis_merge.hpp"
#include "infrastructure/rekordbox/anlz_builder.hpp"
#include "infrastructure/rekordbox/anlz_cue_codec.hpp"
#include "infrastructure/rekordbox/anlz_legacy_cue_codec.hpp"
#include "infrastructure/rekordbox/anlz_salvage.hpp"
#include "infrastructure/rekordbox/big_endian.hpp"

using namespace seabass::infrastructure::rekordbox;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << std::endl;
        ++failures;
    }
}

std::string bytesOf(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::vector<std::string> cueListsOf(const AnlzFile &file)
{
    std::vector<std::string> lists;
    for (const auto &section : file.sections) {
        if (isCueListSection(section.fourcc)) {
            lists.push_back(section.rawBytes);
        }
    }
    return lists;
}

// Where the n-th cue list starts in the file's bytes.
std::size_t cueListAt(const AnlzFile &file, std::size_t n)
{
    std::size_t at = file.headerBytes.size();
    for (const auto &section : file.sections) {
        if (isCueListSection(section.fourcc) && n-- == 0) {
            return at;
        }
        at += section.rawBytes.size();
    }
    return std::string::npos;
}

// A hot cue and a memory cue in every list of `bytes` that can hold one.
std::string withCues(const std::string &bytes)
{
    AnlzFile file = AnlzFile::fromBytes(bytes, "fixture");
    for (auto &section : file.sections) {
        if (!isCueListSection(section.fourcc)) {
            continue;
        }
        const std::uint32_t type = readU32BE(section.rawBytes, 12);
        const std::uint32_t pad = type == CueListTypeHot ? 1 : 0;
        if (section.rawBytes.compare(0, 4, "PCOB") == 0) {
            LegacyCueEntry cue;
            cue.hotCueNumber = pad;
            cue.timeMs = 12345;
            section.rawBytes = AnlzLegacyCueCodec::encodeCues({cue}, type);
        } else {
            RawHotCueEntry cue;
            cue.hotCueNumber = pad;
            cue.timeMs = 12345;
            section.rawBytes = AnlzCueCodec::encodeHotCues({cue}, type);
        }
    }
    return file.toBytes();
}

void damage(const std::string &name, const std::string &whole, const AnlzFile &built)
{
    const AnlzFile good = AnlzFile::fromBytes(whole, name);
    const auto lists = cueListsOf(good);
    check(lists.size() == cueListsOf(built).size() && cueListsAreWhole(good), name + ": the lists a file of its kind has");

    const SalvagedAnlz all = salvageAnlz(whole, built);
    check(!all.cuesMayBeMissing && cueListsOf(all.file) == lists, name + ": a whole file gives all its cue lists");

    // Cut short anywhere: a list is there byte for byte or said to be gone.
    bool sound = true;
    for (std::size_t length = 0; length < whole.size(); length += 1 + whole.size() / 4000) {
        const SalvagedAnlz cut = salvageAnlz(whole.substr(0, length), built);
        const auto kept = cueListsOf(cut.file);
        bool allThere = true;
        for (std::size_t i = 0; i < lists.size(); ++i) {
            const bool empty = kept.size() == lists.size() && kept[i] == cueListsOf(built)[i];
            sound = sound && kept.size() == lists.size() && (kept[i] == lists[i] || empty);
            allThere = allThere && kept[i] == lists[i];
        }
        sound = sound && cut.cuesMayBeMissing == !allThere;
        AnlzFile::fromBytes(cut.file.toBytes(), "salvaged");
    }
    check(sound, name + ": cut short, each cue list is kept whole or said to be missing");

    // An impossible length in the first section: the lists behind it stay.
    std::string badLength = whole;
    badLength.replace(good.headerBytes.size() + 8, 4, "\xff\xff\xff\xff");
    const SalvagedAnlz resynced = salvageAnlz(badLength, built);
    check(!resynced.cuesMayBeMissing && cueListsOf(resynced.file) == lists,
          name + ": a bad length does not take the cue lists behind it along");

    // Each list broken in turn, in ways a reader may take for an empty one.
    for (std::size_t n = 0; n < lists.size(); ++n) {
        const std::size_t at = cueListAt(good, n);
        for (const auto &[what, offset, with] :
             {std::tuple{"its type", std::size_t{12}, std::string("\x09\x09\x09\x09", 4)},
              std::tuple{"its count and what follows", std::size_t{16}, std::string(4, '\0')},
              std::tuple{"its first entry", lists[n].size() - 40, std::string(40, '\x5a')}}) {
            std::string broken = whole;
            broken.replace(at + offset, with.size(), with);
            if (broken.substr(at, lists[n].size()) == lists[n]) {
                continue;
            }
            const bool entryOnly = offset > 20;
            const AnlzFile parsed = AnlzFile::fromBytes(broken, name);
            const SalvagedAnlz one = salvageAnlz(broken, built);
            auto wanted = lists;
            wanted[n] = cueListsOf(built)[n];
            if (entryOnly && cueListsAreWhole(parsed)) {
                continue;  // bytes nothing can check
            }
            check(!cueListsAreWhole(parsed) && one.cuesMayBeMissing && cueListsOf(one.file) == wanted,
                  name + ": list " + std::to_string(n) + " with " + what + " broken is said, the others stay");
        }
    }

    check(salvageAnlz({}, built).cuesMayBeMissing, name + ": an empty file");
    check(salvageAnlz(std::string(whole.size(), '\0'), built).cuesMayBeMissing, name + ": a file of zeros");
}

}  // namespace

int main()
{
    const fs::path fixture = fs::path(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "testshark_t73" / "stick" / "PIONEER"
                             / "USBANLZ" / "P013" / "00020F27";
    NewAnlzInput input;
    input.trackPath = "/Contents/Somebody/Something.mp3";
    for (int i = 0; i < 400; ++i) {
        input.beats.push_back({i * 500.0, i % 4 + 1});
    }
    input.durationMs = 200000.0;
    input.sampleRateHz = 44100;
    const NewAnlzFiles made = buildAnlzFiles(input);
    const AnlzFile builtDat = AnlzFile::fromBytes(made.dat, "built");
    const AnlzFile builtExt = AnlzFile::fromBytes(made.ext, "built");
    const std::string dat = withCues(bytesOf(fixture / "ANLZ0000.DAT"));
    const std::string ext = withCues(bytesOf(fixture / "ANLZ0000.EXT"));
    damage(".DAT", dat, builtDat);
    damage(".EXT", ext, builtExt);

    // The phrases count the beats of the old grid: gone with it.
    TrackAnlzFiles old;
    old.dat = salvageAnlz({}, builtDat).file;
    old.ext = AnlzFile::fromBytes(ext, "ext");
    const auto merged = mergeTrackAnlzFiles(old, made.dat, made.ext, made.twoEx);
    check(merged && merged->phrasesRemoved && !merged->phrasesKept, "no old grid, no phrases");
    check(merged && pqtzBeatTimes(*merged->files.dat).size() == 400, "and the new grid is in");

    std::cout << (failures ? "anlz_salvage_test: FAILED\n" : "anlz_salvage_test: OK\n");
    return failures ? 1 : 0;
}
