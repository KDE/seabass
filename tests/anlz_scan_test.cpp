// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The scan for broken analysis files (#363): what is listed, as what, and
// what is not; a cancel, and a stick that goes, half way.

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_scan.hpp"
#include "infrastructure/whole_file.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::infrastructure;
using namespace seabass::infrastructure::rekordbox;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(const std::string &got, const std::string &wanted, const std::string &what)
{
    if (got != wanted) {
        std::cerr << "FAILED: " << what << "\n  got:    " << got << "\n  wanted: " << wanted << std::endl;
        ++failures;
    }
}

void put(const fs::path &file, const std::string &bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
}

std::string said(const AnlzScanResult &result)
{
    std::string text;
    for (const auto &track : result.broken) {
        text += track.title + (track.audioThere ? "" : " (no audio)") + ":";
        for (const auto &file : track.files) {
            using State = BrokenAnlzFile::State;
            text += " " + pathToUtf8(pathFromUtf8(file.path).extension())
                  + (file.state == State::Missing ? " missing" : file.state == State::Damaged ? " damaged" : " unreadable");
        }
        text += "; ";
    }
    return text + std::to_string(result.tracksChecked) + "/" + std::to_string(result.tracks)
         + (result.cancelled ? " cancelled" : "") + (result.stickGone ? " gone" : "");
}

}  // namespace

int main()
{
    const fs::path fixture = fs::path(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "testshark_t73" / "stick" / "PIONEER"
                             / "USBANLZ" / "P013" / "00020F27";
    const auto bytesOf = [](const fs::path &file) {
        std::ifstream in(file, std::ios::binary);
        return std::string{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    };
    const std::string dat = bytesOf(fixture / "ANLZ0000.DAT");
    const std::string ext = bytesOf(fixture / "ANLZ0000.EXT");
    const fs::path root = testing::scratchRoot() / "anlz_scan_test";
    std::vector<domain::Track> rekordbox;
    const auto track = [&](const std::string &name, bool audio = true) {
        domain::Track row;
        row.title = name;
        row.filePath = pathToUtf8(root / "Contents" / (name + ".mp3"));
        row.analysisFile = "/PIONEER/USBANLZ/" + name + "/ANLZ0000.DAT";
        rekordbox.push_back(row);
        const fs::path at = root / "PIONEER" / "USBANLZ" / name / "ANLZ0000.DAT";
        put(at, dat);
        put(fs::path(at).replace_extension("EXT"), ext);
        if (audio) {
            put(pathFromUtf8(row.filePath), "audio");
        }
        return at;
    };
    const auto extOf = [](const fs::path &at) { return fs::path(at).replace_extension("EXT"); };
    const auto twoExOf = [](const fs::path &at) { return fs::path(at).replace_extension("2EX"); };

    track("sound");
    fs::remove(extOf(track("no ext")));
    put(track("empty dat"), "");
    const fs::path cut = extOf(track("cut ext"));
    put(cut, ext.substr(0, ext.size() / 2));
    put(twoExOf(track("rubbish 2ex")), "rubbish");
    const fs::path gone = track("all gone", false);
    fs::remove_all(gone.parent_path());
    const fs::path stops = track("stops");
    const fs::path folder = extOf(track("folder"));
    fs::remove(folder);
    fs::create_directories(folder);
    domain::Track never;
    never.title = "never analysed";
    never.filePath = pathToUtf8(root / "Contents" / "never.mp3");
    rekordbox.push_back(never);
    // OneLibrary names the same tracks, one with a set of its own.
    std::vector<domain::Track> oneLibrary = rekordbox;
    oneLibrary[0].analysisFile = "/PIONEER/USBANLZ/other/ANLZ0000.DAT";

    readStopsAtForTesting() = [&](const std::string &path) -> std::optional<std::size_t> {
        // By path, not by spelling: the scan writes the separators the rows do.
        return pathFromUtf8(path).lexically_normal() == stops.lexically_normal() ? std::optional<std::size_t>(100)
                                                                                 : std::nullopt;
    };
    const std::string all = "empty dat: .DAT damaged; cut ext: .EXT damaged; rubbish 2ex: .2EX damaged; "
                            "all gone (no audio): .DAT missing; stops: .DAT unreadable; folder: .EXT unreadable; ";
    check(said(scanAnlzFiles({&rekordbox}, root, {})), all + "8/8", "each kind of damage, and nothing that is none");
    check(said(scanAnlzFiles({&rekordbox, &oneLibrary}, root, {})), "sound: .DAT missing; " + all + "8/8",
          "a track once, with every set its rows name");
    const std::size_t read = scanAnlzFiles({&rekordbox, &rekordbox}, root, {}).filesRead;
    check(std::to_string(read), std::to_string(scanAnlzFiles({&rekordbox}, root, {}).filesRead), "each file read once");

    bool stop = false;
    check(said(scanAnlzFiles({&rekordbox}, root, [&] { return stop; },
                             [&](std::size_t done, std::size_t) {
                                 if (done == 4) {
                                     stop = true;
                                 }
                             })),
          "empty dat: .DAT damaged; cut ext: .EXT damaged; 4/8 cancelled", "a cancel keeps what was found");

    check(said(scanAnlzFiles({&rekordbox}, root, {},
                             [&](std::size_t done, std::size_t) {
                                 if (done == 4) {
                                     fs::rename(root / "PIONEER", root / "away");
                                 }
                             })),
          "empty dat: .DAT damaged; cut ext: .EXT damaged; 4/8 gone", "a stick that goes is not a stick of broken files");
    readStopsAtForTesting() = {};
    fs::remove_all(root);

    std::cout << (failures ? "anlz_scan_test: FAILED\n" : "anlz_scan_test: OK\n");
    return failures ? 1 : 0;
}
