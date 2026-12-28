// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

#include "domain/beat_grid.hpp"
#include "domain/waveform_from_audio.hpp"

namespace seabass::infrastructure::rekordbox
{

// A track's three analysis files (.DAT, .EXT, .2EX) built from nothing,
// for a track Seabass puts on a stick itself: what a player needs to show
// a beat grid and waveforms, and the empty cue lists it expects to find.
//
// The layout is rekordbox 7's, measured on its own exports (300 files of
// a stick, 5198 of a collection, and the testshark_t73 fixture):
//
//   file header  PMAI, len_header 28, len_file, then 00000001 00010000
//                00010000 00000000 (all but 20 of 5498 files; those 20
//                have 00000000 first)
//   .DAT  PPTH PVBR PQTZ PWAV PWV2 PCOB(hot) PCOB(memory)   every file
//   .EXT  PPTH PWV3 PCOB PCOB PCO2(hot) PCO2(memory) PQT2 PWV5 PWV4
//   .2EX  PPTH PWV7 PWV6 PWVC
//
// What is left out, and why:
//   - PSSI (song structure, the phrases) from the .EXT: it is masked with
//     a key and holds an analysis Seabass does not make; 12 of 1734
//     collection tracks have the same .EXT without it.
//   - PVB2 from the .EXT: unknown, on 22 of 1834 tracks.
//   - PVDI from the .2EX: unknown, 289 of 1732 collection tracks have it,
//     the other 1443 do not.
//   - PQT2 when there is no grid: the two measured tracks without beats
//     have an empty PQTZ and no PQT2.
//
// Every number written, and where it comes from, is in the .cpp.
struct NewAnlzInput
{
    // As PPTH spells it on a stick, e.g. "/Contents/Artist/Album/file.wav"
    // (UTF-8 here, UTF-16BE in the file).
    std::string trackPath;
    // In order, on the timeline of `waveform`. May be empty: no grid.
    // beatInBar 0 continues the count of the beat before (1 for a first
    // beat).
    std::vector<domain::Beat> beats;
    domain::Waveform waveform;
    // Used only when `waveform` has no entries: then the scrolling
    // waveforms are this long and flat.
    double durationMs = 0.0;
    int sampleRateHz = 0;
    // PVBR. For an MP3, rekordbox stores the number of samples the
    // decoder makes, which is the frames after the Info/Xing frame times
    // 1152 (all 1312 MP3s measured), in the last of its 401 values, and
    // for a VBR file a seek table in the 400 before it (byte offsets at
    // each 1/400 of the track; 1 file of 1397 measured). For every other
    // format all 401 are 0. Leave both empty for anything but an MP3.
    std::uint32_t mp3SampleCount = 0;
    std::vector<std::uint32_t> mp3SeekOffsets;  // empty, or exactly 400
};

struct NewAnlzFiles
{
    // The complete files.
    std::string dat;
    std::string ext;
    std::string twoEx;
    // PWV6's body, as readWaveformSections() gives it (1200 x 3 bytes).
    std::string threeBandPreview;
    // PWV4's body (1200 x 6 bytes).
    std::string colourPreview;
    // Entries in PWV3, PWV5 and PWV7: 150 a second.
    std::uint32_t scrollEntries = 0;
};

// Throws std::invalid_argument on an input that cannot make a valid
// file: a path that is empty, not absolute, not UTF-8 or with a NUL in
// it, beats out of order or before 0, two beats closer than the PQTZ
// tempo field can say (above 655.35 BPM), a seek table that is not 400
// long, no length at all (no waveform entries and no positive
// durationMs), or a length of over a day.
//
// Not checked: that the beats end where the track does. A grid moved onto
// another timeline can reach past the last sample by a few milliseconds;
// the caller cuts it to the track if it wants that.
NewAnlzFiles buildAnlzFiles(const NewAnlzInput &input);

// The PPTH section buildAnlzFiles() writes for `trackPath` (as
// NewAnlzInput::trackPath), the same in all three files. Throws
// std::invalid_argument on a path that is empty, not absolute, not UTF-8
// or with a NUL in it.
std::string anlzPathSection(const std::string &trackPath);

// The folder a player looks in for a track's analysis files,
// "/PIONEER/USBANLZ/Pxxx/xxxxxxxx", computed from the track's path on the
// stick as its row and the files' PPTH spell it ("/Contents/..."). The
// players (XDJ-RX2, OMNIS-DUO) go by this and not by the row's
// analyze_path: files anywhere else play without waveform and beat grid
// (#550). Over the path's UTF-16 code units c, v = c * 0x93B6 +
// v * 0x34F5501D in 32 bits; the second name is v % 0x30D43 as eight
// hex digits, the first "P" and three hex digits made of that number's
// bits 0, 2, 6, 7, 9, 13 and 16, the lowest first. It fits every
// rekordbox track measured: 100 on a real stick, the 11 of
// tests/fixtures/testshark_t73, and on the 1,992 of a real library
// whose paths were changed afterwards, the first name from the second.
// std::invalid_argument as anlzPathSection() gives it.
std::string anlzFolderFor(const std::string &trackPath);

// Where a new track's files go: "<anlzFolderFor()>/ANLZnnnn.DAT", the
// lowest number with no file of `analyzePathsInUse` under it, whatever
// its extension and however the hex digits are cased. Two tracks whose
// paths give one folder share it: rekordbox numbers the second track's
// files ANLZ0001 (nine such folders in a library of 1,992 tracks, about
// as many as chance gives), and so does this. Pass the analyze paths of
// export.pdb and exportLibrary.db and of every file found under USBANLZ,
// spelled as the rows spell them, so a number whose files are gone but
// a row names is not taken, nor one whose files no row names. Throws
// std::runtime_error when all 10,000 numbers are taken.
std::string newAnlzPathFor(const std::string &trackPath, const std::unordered_set<std::string> &analyzePathsInUse);

}  // namespace seabass::infrastructure::rekordbox
