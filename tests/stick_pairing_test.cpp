// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Which track of the backup stick each track of the main stick is (#348):
// what the note settles where the matcher alone cannot, and which sizes are
// handed on.

#include "domain/stick_pairing.hpp"

#include <cctype>
#include <cstdint>
#include <iostream>
#include <set>
#include <string>
#include <vector>

using namespace seabass::domain;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

std::string key(const std::string &path)
{
    std::string lower = path;
    for (char &c : lower) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return lower;
}

Track file(const std::string &path, std::uint64_t size, double seconds = 200.0)
{
    Track track;
    track.filePath = path;
    track.fileSizeBytes = size;
    track.durationSeconds = seconds;
    return track;
}

SticksInCommon noteOf(const std::string &placeOnA, std::uint64_t sizeOnA, const std::string &placeOnB, std::uint64_t sizeOnB)
{
    SticksInCommon note;
    SticksInCommon::Track track;
    track.placeOnA = placeOnA;
    track.sizeOnA = sizeOnA;
    track.sizeOnB = sizeOnB;
    note.tracks[placeOnB] = track;
    return note;
}

PairedSticks pair(const std::vector<Track> &a, const std::vector<Track> &b, const SticksInCommon *note,
                  const std::set<std::string> &doubtA = {}, const std::set<std::string> &doubtB = {})
{
    return pairSticks(a, "/A", doubtA, b, "/B", doubtB, key, note);
}

bool paired(const PairedSticks &result, const std::string &onA, const std::string &onB)
{
    return result.pairing.same.size() == 1 && result.pairing.same.front().placeOnA == onA
        && result.pairing.same.front().placeOnB == onB && !result.pairing.leftOutOnA.contains(onA);
}

bool leftOut(const PairedSticks &result, const std::string &onA, const std::string &onB)
{
    return result.pairing.same.empty() && result.pairing.leftOutOnA.contains(onA) && result.pairing.leftOutOnB.contains(onB)
        && !result.whyLeftOut.at(onA).empty();
}

void tagsWrittenOnOneStick()
{
    const SticksInCommon note = noteOf("/x.mp3", 100, "/x.mp3", 100);
    check(paired(pair({file("/A/x.mp3", 100)}, {file("/B/x.mp3", 100)}, nullptr), "/x.mp3", "/x.mp3"), "nothing changed");
    check(paired(pair({file("/A/x.mp3", 130)}, {file("/B/x.mp3", 100)}, &note), "/x.mp3", "/x.mp3"), "tags written on A");
    check(paired(pair({file("/A/x.mp3", 100)}, {file("/B/x.mp3", 130)}, &note), "/x.mp3", "/x.mp3"), "tags written on B");
    check(leftOut(pair({file("/A/x.mp3", 130)}, {file("/B/x.mp3", 100)}, nullptr), "/x.mp3", "/x.mp3"), "no note");
    check(leftOut(pair({file("/A/x.mp3", 130)}, {file("/B/x.mp3", 140)}, &note), "/x.mp3", "/x.mp3"), "both sizes otherwise");
    check(leftOut(pair({file("/A/x.mp3", 130, 260.0)}, {file("/B/x.mp3", 100)}, &note), "/x.mp3", "/x.mp3"), "another length");
    check(leftOut(pair({file("/A/x.mp3", 130, 0.0)}, {file("/B/x.mp3", 100)}, &note), "/x.mp3", "/x.mp3"), "a length not known");
    check(leftOut(pair({file("/A/x.mp3", 130, 0.0)}, {file("/B/x.mp3", 100, 0.0)}, &note), "/x.mp3", "/x.mp3"), "neither length known");
    const SticksInCommon other = noteOf("/y.mp3", 100, "/x.mp3", 100);
    check(leftOut(pair({file("/A/x.mp3", 130)}, {file("/B/x.mp3", 100)}, &other), "/x.mp3", "/x.mp3"), "noted with another place of A");
    const SticksInCommon unknown = noteOf("/x.mp3", 0, "/x.mp3", 0);
    check(leftOut(pair({file("/A/x.mp3", 130)}, {file("/B/x.mp3", 100)}, &unknown), "/x.mp3", "/x.mp3"), "sizes not noted");
}

void elsewhereOnB()
{
    // Paired at two places by an earlier update, tags written on A since.
    const SticksInCommon note = noteOf("/new/x.mp3", 100, "/old/x.mp3", 100);
    check(paired(pair({file("/A/new/x.mp3", 130)}, {file("/B/old/x.mp3", 100)}, &note), "/new/x.mp3", "/old/x.mp3"), "the note's two places");
    // A has another file at B's own place now: B's file is not two of A's.
    const PairedSticks two = pair({file("/A/new/x.mp3", 130), file("/A/old/x.mp3", 100)}, {file("/B/old/x.mp3", 100)}, &note);
    check(two.pairing.same.size() == 1 && two.pairing.same.front().placeOnA == "/old/x.mp3"
              && two.pairing.leftOutOnA == std::set<std::string>{"/new/x.mp3"},
          "one file of B is paired once");
    // Two files of B it could be: neither is said to be only on B.
    const PairedSticks several = pair({file("/A/new/x.mp3", 130)}, {file("/B/old/x.mp3", 100), file("/B/z/x.mp3", 90)}, &note);
    check(several.pairing.same.empty() && several.pairing.leftOutOnB == std::set<std::string>{"/old/x.mp3", "/z/x.mp3"}, "two candidates");
}

void onlyMeasuredSizes()
{
    // What a library says is no size of the file.
    Track said = file("/A/x.mp3", 0);
    said.catalogFileBytes = 130;
    const SticksInCommon note = noteOf("/x.mp3", 130, "/x.mp3", 90);
    const PairedSticks result = pair({said}, {file("/B/x.mp3", 100)}, &note);
    check(leftOut(result, "/x.mp3", "/x.mp3"), "a size from a library settles nothing");
    check(result.pairing.sizesOnA.empty() && result.pairing.sizesOnB.at("/x.mp3") == 100, "nor is it handed on");

    const SticksInCommon noSizeOnA = noteOf("/x.mp3", 0, "/x.mp3", 90);
    check(leftOut(pair({said}, {file("/B/x.mp3", 100)}, &noSizeOnA), "/x.mp3", "/x.mp3"), "not known then and now is not the same size");

    // A place in doubt: its size may be the other file's.
    const PairedSticks doubtA = pair({file("/A/x.mp3", 100)}, {file("/B/x.mp3", 100)}, nullptr, {"/x.mp3"});
    check(doubtA.pairing.sizesOnA.empty() && doubtA.pairing.sizesOnB.size() == 1 && doubtA.pairing.inDoubtOnA.contains("/x.mp3"), "in doubt on A");
    const PairedSticks doubtB = pair({file("/A/x.mp3", 100)}, {file("/B/x.mp3", 100)}, nullptr, {}, {"/x.mp3"});
    check(doubtB.pairing.sizesOnB.empty() && doubtB.pairing.sizesOnA.size() == 1 && doubtB.pairing.inDoubtOnB.contains("/x.mp3"), "in doubt on B");
}

void namesThatShareAPlace()
{
    const PairedSticks onB = pair({file("/A/x.mp3", 100)}, {file("/B/x.mp3", 100), file("/B/X.mp3", 120)}, nullptr);
    check(leftOut(onB, "/x.mp3", "/x.mp3") && onB.pairing.sizesOnB.empty(), "two files of B at one place");
    const PairedSticks onA = pair({file("/A/x.mp3", 100), file("/A/X.mp3", 120)}, {file("/B/x.mp3", 100)}, nullptr);
    check(leftOut(onA, "/x.mp3", "/x.mp3") && onA.pairing.sizesOnA.empty(), "two files of A at one place");
}

void onlyOnOneStick()
{
    const PairedSticks result = pair({file("/A/a.mp3", 100)}, {file("/B/b.mp3", 90)}, nullptr);
    check(result.pairing.same.empty() && result.pairing.leftOutOnA.empty() && result.pairing.leftOutOnB.empty() && result.whyLeftOut.empty(),
          "one new on A, one only on B");
}

}  // namespace

int main()
{
    tagsWrittenOnOneStick();
    elsewhereOnB();
    onlyMeasuredSizes();
    namesThatShareAPlace();
    onlyOnOneStick();
    if (failures == 0) {
        std::cout << "stick_pairing_test passed\n";
    }
    return failures == 0 ? 0 : 1;
}
