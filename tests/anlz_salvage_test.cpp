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

std::string said(const RescuedCues &rescued)
{
    std::string text;
    for (const auto &cue : rescued.cues) {
        text += (cue.kind == seabass::domain::CuePoint::Kind::Hot ? std::to_string(cue.hotCueNumber) : "M")
              + (cue.isLoop ? "L" : "") + "@" + std::to_string(static_cast<int>(cue.positionMs)) + cue.comment + " ";
    }
    return text + (rescued.mayBeMissing ? "missing " : "") + (rescued.fromEngine ? "from Engine " : "")
         + (rescued.leftInPlace ? "left in " + std::to_string(*rescued.leftInPlace) + " " : "")
         + (rescued.leftInEngine ? "left in Engine " : "");
}

// Where the cues of a list that was not whole come from.
void rescues()
{
    using seabass::domain::CuePoint;
    const auto hot = [](int pad, double at, const std::string &name = {}, bool loop = false) {
        CuePoint cue;
        cue.kind = CuePoint::Kind::Hot;
        cue.hotCueNumber = pad;
        cue.positionMs = at;
        cue.comment = name;
        cue.isLoop = loop;
        cue.loopEndMs = loop ? at + 1000 : 0.0;
        return cue;
    };
    const auto memory = [](double at) {
        CuePoint cue;
        cue.kind = CuePoint::Kind::Memory;
        cue.positionMs = at;
        return cue;
    };
    MendedTrackAnlz set;
    set.cues = {hot(1, 1000)};
    check(said(rescueCues(set, {{hot(1, 1000, "a"), hot(2, 2000)}}, {})) == "1@1000a ",
          "nothing lost: the set's own cues, named as elsewhere, and no other");
    check(said(rescueCues(set, {{hot(1, 1500, "a")}}, {})) == "1@1000 ", "not by a cue at another place");
    set.highPadsLost = set.memoryLost = true;
    const std::vector<CuePoint> table{hot(1, 1500), hot(2, 2000), hot(5, 5000), memory(7000)};
    const std::vector<CuePoint> engine{hot(5, 5500), hot(6, 6000), hot(6, 6100, {}, true), hot(7, 7100, {}, true), memory(1)};
    check(said(rescueCues(set, {table}, engine)) == "1@1000 5@5000 M@7000 ",
          "what is lost from rekordbox's other place, and nothing the set itself speaks for");
    check(said(rescueCues(set, {{}, table}, {})) == "1@1000 left in 1 ",
          "the first place speaks, also with none: not taken from the next, and said");
    check(said(rescueCues(set, {{}}, {})) == "1@1000 ", "a track without cues is not said to have lost any");
    check(said(rescueCues(set, {}, {})) == "1@1000 missing ", "nothing to ask: said");
    check(said(rescueCues(set, {}, engine)) == "1@1000 5@5500 6@6000 7L@7100 missing from Engine ",
          "Engine's pads, a hot cue before a loop, never its main cue, and said");
    check(said(rescueCues(set, {{}}, engine)) == "1@1000 left in Engine ",
          "pads only Engine still has may have been deleted in rekordbox: not taken, and said");
    check(said(rescueCues(set, {{}}, std::vector{memory(1)})) == "1@1000 ", "Engine's main cue says nothing of that");
    check(said(rescueCues(set, {table}, std::vector{hot(8, 8000)})) == "1@1000 5@5000 M@7000 ", "nor a pad beside a table that has some");
    set.memoryLost = false;
    check(said(rescueCues(set, {}, engine)) == "1@1000 5@5500 6@6000 7L@7100 from Engine ",
          "pads are all Engine has to say: nothing unknown is left");
    check(said(rescueCues(set, {}, std::vector<CuePoint>{})) == "1@1000 ", "also when it says there are none");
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

    rescues();

    // Sections nobody can check stay behind: one of no known kind, and one
    // whose body is not of the size its header counts.
    {
        const auto be = [](std::uint32_t v) {
            return std::string{static_cast<char>(v >> 24), static_cast<char>(v >> 16), static_cast<char>(v >> 8),
                               static_cast<char>(v)};
        };
        const std::string unknown = "PZZZ" + be(12) + be(32) + std::string(20, 'x');
        const std::string wrongSize = "PWV4" + be(24) + be(44) + be(6) + be(1200) + be(0) + std::string(20, 'x');
        const std::string phrases = "PSSI" + be(32) + be(56) + be(24) + std::string("\x00\x02", 2) + std::string(38, 'x');
        const AnlzFile whole = AnlzFile::fromBytes(ext, "ext");
        const std::string cut = whole.headerBytes + unknown + wrongSize + phrases + ext.substr(whole.headerBytes.size())
                                + "PWV";
        const SalvagedAnlz salvaged = salvageAnlz(cut, builtExt);
        const std::string bytes = salvaged.file.toBytes();
        check(bytes.find("PZZZ") == std::string::npos, "a section of no known kind is not carried over");
        check(bytes.find(wrongSize) == std::string::npos, "nor one with a body of another size than it counts");
        check(bytes.find(phrases) == std::string::npos, "nor such phrases");
        check(!salvaged.cuesMayBeMissing && cueListsOf(salvaged.file) == cueListsOf(whole),
              "the cue lists behind them are");
        const auto grid = std::find_if(whole.sections.begin(), whole.sections.end(),
                                       [](const auto &section) { return section.rawBytes.starts_with("PWV3"); });
        check(grid == whole.sections.end() || bytes.find(grid->rawBytes) != std::string::npos, "and a whole waveform");
    }
    // A grid that counts more beats than it has room for is damage.
    {
        std::string bad = dat;
        const std::size_t at = bad.find("PQTZ");
        bad.replace(at + 20, 4, std::string("\x00\xff\xff\xff", 4));
        check(foundAnlz(dat).sound.has_value() && foundAnlz(bad).damaged.has_value(), "a bad beat count is damage");
        check(salvageAnlz(bad, builtDat).file.toBytes().find("PQTZ") == std::string::npos, "and that grid stays behind");
    }

    // A set: which cues nothing in it speaks for any more.
    const auto mend = [&](const std::optional<std::string> &d, const std::optional<std::string> &e) {
        return mendTrackAnlzFiles(d ? foundAnlz(*d) : FoundAnlz{}, e ? foundAnlz(*e) : FoundAnlz{}, {}, made.dat,
                                  made.ext, made.twoEx);
    };
    const auto lost = [](const MendedTrackAnlz &set) {
        return std::string(set.datMade ? "D" : "") + (set.extMade ? "E" : "") + (set.twoExMade ? "2" : "") + " "
             + (set.lowPadsLost ? "l" : "") + (set.highPadsLost ? "h" : "") + (set.memoryLost ? "m" : "") + " "
             + (set.files.ext ? "" : "no ext ") + std::to_string(set.cues.size());
    };
    check(lost(mend(dat, ext)) == "  0" && !mend(dat, ext).mended(), "two sound files are left alone");
    check(lost(mend(dat, std::nullopt)) == "  no ext 0", "an .EXT missing beside a sound .DAT stays missing");
    check(lost(mend("rubbish", ext)) == "D2  2", "a damaged .DAT: the .EXT has every cue: " + lost(mend("rubbish", ext)));
    check(lost(mend(std::nullopt, ext)) == "D2  2", "so it does for one that is gone");
    check(lost(mend(dat, "rubbish")) == "E h 2", "a damaged .EXT: pads 4 to 8 are lost: " + lost(mend(dat, "rubbish")));
    check(lost(mend("rubbish", "")) == "DE2 lhm 0", "both damaged: all");
    check(lost(mend("rubbish", std::nullopt)) == "DE2 lhm 0", "an .EXT missing beside a damaged .DAT is made too");
    for (const auto &[path, usual] : {std::pair{"/PIONEER/USBANLZ/P013/00020F27/ANLZ0000.DAT", true},
                                      std::pair{"/pioneer/usbanlz/p013/x/anlz0000.dat", true},
                                      std::pair{"/PIONEER/USBANLZ/../../ANLZ0000.DAT", false},
                                      std::pair{"/Contents/ANLZ0000.DAT", false}, std::pair{"", false},
                                      std::pair{"/PIONEER/USBANLZ/P013/ANLZ0000.EXT", false}}) {
        check(isUsualAnalysisPath(path) == usual, std::string("where one may be made: ") + path);
    }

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
