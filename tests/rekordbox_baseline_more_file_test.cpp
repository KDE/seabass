// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The rekordbox record's companion (#368,
// src/infrastructure/local/rekordbox_baseline_more_file.hpp): facts the
// record's version 1 has no room for, bound to the record by its #sha256
// line. A bound line that counts against a record it was not written with
// would be a genre "recorded" from a state the libraries are not in, and
// the planner would tick a change on it. So every way the binding can come
// apart is a case here, with Seabass 1.0's reader and writer of the record
// (format version 1, the grammar of the record file today: the code since
// 1.0.6 moved gzip into gzip_text and added the RecordsOwnSaves suffix of
// the writer field, which 1.0 reads as part of the writer).
//
//  1. Round trip: genres with escapes, "no genre" apart from "not recorded".
//  2. Writing g leaves a d line and unknown kinds byte for byte; writing d
//     leaves g the same.
//  3. A new record: stale b lines of every kind go, f lines stay.
//  4. No record: g not recorded, d counts; a bound line is refused.
//  5. A damaged companion records nothing; the writer replaces it, but not
//     one of another version.
//  6. A damaged record: b lines do not count, f lines do; the writer
//     refuses.
//  7. 1.0 compatibility: 1.0's reader reads the record with the companion
//     beside it, unchanged by it; 1.0's writer rewrites the record and g is
//     no longer recorded while d counts.
//  8. A crash between the writes of a save: genre-only (the old g still
//     counts, and is what the libraries held before that save), and a save
//     that wrote a new record (g not recorded).
//  9. 1.0's Undo puts back the record alone: from another save's record g
//     is not recorded; to the record g was written with, g is that save's.
// 10. The reader's per-track rules: duplicate, missing field, binding f,
//     extra fields.
// 11. The writer refuses lines it cannot write, writing nothing.

#include "infrastructure/local/rekordbox_baseline_more_file.hpp"

#include <algorithm>
#include <cassert>
#include <map>
#include <optional>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

#include <zlib.h>

#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/local/rekordbox_baseline_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using seabass::pathFromUtf8;
using seabass::domain::BaselineTrack;
using seabass::domain::RekordboxBaseline;
using namespace seabass::infrastructure::local;
namespace paths = seabass::infrastructure::paths;
namespace hashing = seabass::infrastructure::hashing;
using File = BaselineMoreReading::File;

namespace
{

const auto NoHook = [](const std::string &) {};

fs::path freshStick(const std::string &name)
{
    const fs::path root = seabass::testing::scratchRoot() / "rekordbox_baseline_more_file_test" / pathFromUtf8(name);
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    return root;
}

std::string readBytes(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    assert(in);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void writeBytes(const fs::path &file, const std::string &bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    assert(out);
}

std::string gzip(const std::string &text)
{
    z_stream s{};
    assert(deflateInit2(&s, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) == Z_OK);
    std::string out(deflateBound(&s, static_cast<uLong>(text.size())) + 32, '\0');
    s.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(text.data()));
    s.avail_in = static_cast<uInt>(text.size());
    s.next_out = reinterpret_cast<Bytef *>(out.data());
    s.avail_out = static_cast<uInt>(out.size());
    assert(deflate(&s, Z_FINISH) == Z_STREAM_END);
    out.resize(s.total_out);
    deflateEnd(&s);
    return out;
}

std::string gunzip(const std::string &bytes)
{
    z_stream s{};
    assert(inflateInit2(&s, 15 + 16) == Z_OK);
    std::string out;
    char buffer[65536];
    s.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(bytes.data()));
    s.avail_in = static_cast<uInt>(bytes.size());
    int result = Z_OK;
    while (result != Z_STREAM_END) {
        s.next_out = reinterpret_cast<Bytef *>(buffer);
        s.avail_out = sizeof buffer;
        result = inflate(&s, Z_NO_FLUSH);
        assert(result == Z_OK || result == Z_STREAM_END);
        out.append(buffer, sizeof buffer - s.avail_out);
    }
    inflateEnd(&s);
    return out;
}

std::string sealed(const std::string &body)
{
    return body + "#sha256\t" + hashing::toHex(hashing::Sha256::of(body)) + "\n";
}

fs::path companionOf(const fs::path &stick)
{
    return paths::stickRekordboxBaselineMore(stick);
}

fs::path recordOf(const fs::path &stick)
{
    return paths::stickRekordboxBaseline(stick);
}

std::string companionText(const fs::path &stick)
{
    return gunzip(readBytes(companionOf(stick)));
}

void plantCompanion(const fs::path &stick, const std::string &hash, const std::string &lines)
{
    writeBytes(companionOf(stick), gzip(sealed("seabass-rekordbox-baseline-more\t1\t" + hash + "\tSeabass\n" + lines)));
}

bool contains(const std::string &haystack, const std::string &needle)
{
    return haystack.find(needle) != std::string::npos;
}

// A record as this Seabass writes it, or (`asOneZero`) as 1.0 does: 1.0's
// serialize wrote the writer field as it is, which is today's with
// authorUnknown set; everything else of the grammar is the same.
RekordboxBaseline record(std::uint64_t sequence, bool asOneZero = false)
{
    RekordboxBaseline b;
    b.pdbSequence = sequence;
    b.engineUuid = "uuid";
    b.recordedAtUnix = 1700000000 + static_cast<std::int64_t>(sequence);
    b.writer = asOneZero ? "Seabass 1.0.6" : "Seabass test";
    b.authorUnknown = asOneZero;
    BaselineTrack t;
    t.pathKey = "contents/one.mp3";
    t.stickRelativePath = "Contents/One.mp3";
    t.bpm = 120.0;
    t.durationMs = 1000 * static_cast<int>(sequence % 1000);
    b.tracks = {t};
    return b;
}

std::string writeRecord(const fs::path &stick, const RekordboxBaseline &b)
{
    std::string error;
    assert(writeRekordboxBaseline(stick, b, NoHook, &error) && error.empty());
    const auto hash = readRekordboxBaselineHash(stick, &error);
    assert(hash && error.empty() && hash->size() == 64);
    return *hash;
}

// The exact stick-relative path the tests give the file of `key`: spelled
// apart from the key, as a record's t line is.
std::string pathOf(const std::string &key)
{
    return "Stick/" + key;
}

std::map<GenreTrack, std::string> tracks(const std::map<std::string, std::string> &byKey)
{
    std::map<GenreTrack, std::string> out;
    for (const auto &[key, genre] : byKey) {
        out.emplace(GenreTrack{key, pathOf(key)}, genre);
    }
    return out;
}

// A g line as the writer writes it, for a key without escapes.
std::string gLine(const std::string &key, const std::string &genre)
{
    return "g\tb\t" + key + "\t" + genre + "\t" + pathOf(key) + "\n";
}

bool writeGenres(const fs::path &stick, const std::map<std::string, std::string> &genres,
                 BaselineMoreWriteNote *note = nullptr, std::string *errorOut = nullptr)
{
    std::string error;
    const bool ok = writeRekordboxBaselineGenres(stick, tracks(genres), NoHook, &error, note);
    assert(ok == error.empty());
    if (errorOut != nullptr) {
        *errorOut = error;
    }
    return ok;
}

// The genre of `key` as the planner would read it now.
std::optional<std::string> genreNow(const fs::path &stick, const std::string &key)
{
    return recordedGenres(readRekordboxBaselineMore(stick)).genreOf(key, pathOf(key));
}

const std::string DLine = "d\tf\tcontents/gone.mp3\t2026-12-24\tSome Artist\tSome Title\t312000";
const std::string ZFree = "z\tf\tcontents/z.mp3\tfuture\tfield\\ttab\tmore";
const std::string ZBound = "z\tb\tcontents/z.mp3\tbound future";

}  // namespace

int main()
{
    const std::string K1 = "contents/one.mp3";
    const std::string K2 = "contents/two.mp3";
    const std::string K3 = "contents/drei ☃\tx\\y.mp3";
    const std::string K4 = "contents/never.mp3";

    // 1. Round trip.
    {
        const fs::path stick = freshStick("round_trip");
        const std::string hash = writeRecord(stick, record(10));
        int hooked = 0;
        std::string hookedPath;
        std::string error;
        BaselineMoreWriteNote note;
        assert(writeRekordboxBaselineGenres(
            stick, tracks({{K1, "House"}, {K2, ""}, {K3, "Drum\t& Bass\n\\ ☃"}}),
            [&](const std::string &path) {
                ++hooked;
                hookedPath = path;
                assert(!fs::exists(companionOf(stick)) && "the hook runs before the file is written");
            },
            &error, &note));
        assert(error.empty() && hooked == 1 && pathFromUtf8(hookedPath) == companionOf(stick));
        assert(!note.replacedDamaged && note.staleBoundDropped == 0);
        const std::string text = companionText(stick);
        assert(text.rfind("seabass-rekordbox-baseline-more\t1\t" + hash + "\tSeabass\n", 0) == 0
               && "the header carries the record's #sha256 value");

        const BaselineMoreReading reading = readRekordboxBaselineMore(stick);
        assert(reading.companion == File::Read && reading.record == File::Read && reading.error.empty());
        assert(reading.boundToHash == hash && reading.recordHash == hash && reading.boundLinesCount());
        assert(reading.kindRecorded(GenreKind) && reading.kindRecorded(DeletedKind) && !reading.kindRecorded("z"));
        assert(reading.lines.size() == 3 && reading.countedLines(GenreKind).size() == 3);
        const RecordedGenres genres = recordedGenres(reading);
        assert(genres.recorded);
        assert(genres.genreOf(K1, pathOf(K1)) == std::optional<std::string>("House"));
        assert(genres.genreOf(K2, pathOf(K2)) == std::optional<std::string>("") && "recorded, no genre");
        assert(genres.genreOf(K3, pathOf(K3)) == std::optional<std::string>("Drum\t& Bass\n\\ ☃"));
        assert(!genres.genreOf(K4, pathOf(K4)) && "a track without a g line is not recorded");
        std::cout << "case 1 (round trip; no genre apart from not recorded) OK\n";
    }

    // 2. Other kinds are kept byte for byte.
    {
        const fs::path stick = freshStick("keep_other_kinds");
        const std::string hash = writeRecord(stick, record(11));
        plantCompanion(stick, hash, gLine(K1, "Old") + DLine + "\n" + ZFree + "\n" + ZBound + "\n");
        assert(genreNow(stick, K1) == std::optional<std::string>("Old"));
        assert(writeGenres(stick, {{K1, "New"}}));
        std::string text = companionText(stick);
        assert(contains(text, "\n" + DLine + "\n") && contains(text, "\n" + ZFree + "\n")
               && contains(text, "\n" + ZBound + "\n") && "other kinds kept, the unknown bound one too");
        assert(!contains(text, "\tOld\t") && contains(text, gLine(K1, "New")));
        assert(genreNow(stick, K1) == std::optional<std::string>("New"));
        BaselineMoreReading reading = readRekordboxBaselineMore(stick);
        assert(reading.countedLines(DeletedKind).size() == 1);
        assert((reading.countedLines(DeletedKind)[0].fields
                == std::vector<std::string>{"2026-12-24", "Some Artist", "Some Title", "312000"}));
        assert(reading.countedLines("z").size() == 2);

        // Another session's d lines written: g stays as it was, byte for byte.
        const std::string newLine = gLine(K1, "New");
        std::string error;
        assert(writeRekordboxBaselineMoreKind(
            stick, DeletedKind, {{"d", false, "contents/other.mp3", {"2026-12-25", "A", "T", "1"}, {}}}, NoHook, &error));
        text = companionText(stick);
        assert(contains(text, "\n" + newLine) && !contains(text, DLine) && contains(text, "\n" + ZFree + "\n"));
        assert(genreNow(stick, K1) == std::optional<std::string>("New"));
        std::cout << "case 2 (writing one kind keeps the others byte for byte) OK\n";
    }

    // 3. A new record: stale b lines go first, of every kind; f lines stay.
    {
        const fs::path stick = freshStick("stale_bound");
        const std::string first = writeRecord(stick, record(12));
        plantCompanion(stick, first, gLine(K1, "Old") + DLine + "\n" + ZFree + "\n" + ZBound + "\n");
        const std::string second = writeRecord(stick, record(13));
        assert(first != second);
        assert(!genreNow(stick, K1) && "a new record: the old g no longer counts");
        assert(readRekordboxBaselineMore(stick).countedLines(DeletedKind).size() == 1 && "d counts all the same");

        BaselineMoreWriteNote note;
        assert(writeGenres(stick, {{K2, "Techno"}}, &note));
        assert(note.staleBoundDropped == 1 && "the unknown bound z line went");
        const std::string text = companionText(stick);
        assert(contains(text, "\t" + second + "\t") && !contains(text, first));
        assert(!contains(text, ZBound) && contains(text, "\n" + DLine + "\n") && contains(text, "\n" + ZFree + "\n"));
        assert(!genreNow(stick, K1) && genreNow(stick, K2) == std::optional<std::string>("Techno"));

        // Another kind written over a new record drops stale g lines too.
        writeRecord(stick, record(14));
        std::string error;
        assert(writeRekordboxBaselineMoreKind(stick, DeletedKind, {}, NoHook, &error, &note));
        assert(note.staleBoundDropped == 1 && !contains(companionText(stick), "Techno"));
        std::cout << "case 3 (a new record: stale bound lines of every kind go, free ones stay) OK\n";
    }

    // 4. No record.
    {
        const fs::path stick = freshStick("no_record");
        plantCompanion(stick, "", gLine(K1, "House") + DLine + "\n");
        BaselineMoreReading reading = readRekordboxBaselineMore(stick);
        assert(reading.companion == File::Read && reading.record == File::Missing && reading.error.empty());
        assert(!reading.kindRecorded(GenreKind) && reading.kindRecorded(DeletedKind));
        assert(!recordedGenres(reading).recorded && !genreNow(stick, K1));
        assert(reading.countedLines(DeletedKind).size() == 1);

        // A record that came and went: the companion bound to it, the record gone.
        const fs::path gone = freshStick("record_gone");
        const std::string hash = writeRecord(gone, record(15));
        plantCompanion(gone, hash, gLine(K1, "House") + DLine + "\n");
        fs::remove(recordOf(gone));
        reading = readRekordboxBaselineMore(gone);
        assert(reading.record == File::Missing && !reading.kindRecorded(GenreKind) && !genreNow(gone, K1));
        assert(reading.countedLines(DeletedKind).size() == 1);

        const std::string before = readBytes(companionOf(stick));
        std::string error;
        assert(!writeGenres(stick, {{K1, "House"}}, nullptr, &error) && contains(error, "no record"));
        assert(readBytes(companionOf(stick)) == before && "refused: nothing written");
        BaselineMoreWriteNote note;
        assert(writeRekordboxBaselineMoreKind(stick, DeletedKind,
                                              {{"d", false, "contents/x.mp3", {"2026-12-25", "A", "T", "1"}, {}}},
                                              NoHook, &error, &note));
        assert(note.staleBoundDropped == 1 && "a bound line with no record never counts and goes");
        assert(contains(companionText(stick), "seabass-rekordbox-baseline-more\t1\t\tSeabass\n"));
        std::cout << "case 4 (no record: g not recorded, d counts, bound lines refused) OK\n";
    }

    // 5. A damaged companion records nothing.
    {
        const fs::path stick = freshStick("damaged");
        const std::string hash = writeRecord(stick, record(16));
        const std::string header = "seabass-rekordbox-baseline-more\t1\t" + hash + "\tSeabass\n";
        const std::string good = header + gLine(K1, "House") + DLine + "\n";
        struct Damage
        {
            const char *name;
            std::string bytes;
            bool otherVersion;
        };
        std::string flipped = gzip(sealed(good));
        std::string badTrailer = sealed(good);
        badTrailer[header.size() + 7] = 'X';  // the body changed under its #sha256 line
        const std::vector<Damage> damages = {
            {"bad magic", gzip(sealed("seabass-rekordbox-baseline\t1\t" + hash + "\tSeabass\n" + gLine(K1, "House"))), false},
            {"version 2", gzip(sealed("seabass-rekordbox-baseline-more\t2\t" + hash + "\tSeabass\n" + DLine + "\n")), true},
            {"bad trailer", gzip(badTrailer), false},
            {"no trailer", gzip(good), false},
            {"bad escape", gzip(sealed(header + "g\tb\t" + K1 + "\tHou\\qse\n" + DLine + "\n")), false},
            {"bad escape in an unknown kind", gzip(sealed(header + "z\tf\tk\t\\q\n" + DLine + "\n")), false},
            {"binding x", gzip(sealed(header + "g\tx\t" + K1 + "\tHouse\n" + DLine + "\n")), false},
            {"no pathKey", gzip(sealed(header + "d\tf\n")), false},
            {"bad header hash", gzip(sealed("seabass-rekordbox-baseline-more\t1\tnothex\tSeabass\n" + DLine + "\n")), false},
            {"short header", gzip(sealed("seabass-rekordbox-baseline-more\t1\t" + hash + "\n" + DLine + "\n")), false},
            {"truncated gzip", flipped.substr(0, flipped.size() / 2), false},
            {"not gzip", sealed(good), false},
            {"empty", std::string(), false},
        };
        for (const Damage &damage : damages) {
            writeBytes(companionOf(stick), damage.bytes);
            const BaselineMoreReading reading = readRekordboxBaselineMore(stick);
            if (reading.companion != File::Damaged || reading.error.empty()) {
                std::cerr << "not refused: " << damage.name << "\n";
                return 1;
            }
            assert(reading.record == File::Read && reading.lines.empty());
            assert(!reading.kindRecorded(GenreKind) && !reading.kindRecorded(DeletedKind));
            assert(!recordedGenres(reading).recorded && reading.countedLines(DeletedKind).empty());

            BaselineMoreWriteNote note;
            std::string error;
            const bool written = writeGenres(stick, {{K2, "Techno"}}, &note, &error);
            if (damage.otherVersion) {
                assert(!written && contains(error, "another version"));
                assert(readBytes(companionOf(stick)) == damage.bytes && "a newer Seabass's file is left alone");
            } else {
                assert(written && note.replacedDamaged && !note.damage.empty());
                assert(genreNow(stick, K2) == std::optional<std::string>("Techno") && !genreNow(stick, K1));
                assert(!contains(companionText(stick), "Some Artist") && "nothing of a damaged file is carried over");
                // That d lines may have gone with it is said once, and stays.
                assert(readRekordboxBaselineMore(stick).countedLines(DeletionsLostKind).size() == 1);
                assert(writeGenres(stick, {{K1, "House"}}, &note, &error) && !note.replacedDamaged);
                assert(readRekordboxBaselineMore(stick).countedLines(DeletionsLostKind).size() == 1);
            }
        }
        std::cout << "case 5 (a damaged companion records nothing: " << damages.size() << " kinds of damage) OK\n";
    }

    // 6. A damaged record.
    {
        const fs::path stick = freshStick("damaged_record");
        const std::string hash = writeRecord(stick, record(17));
        plantCompanion(stick, hash, gLine(K1, "House") + DLine + "\n");
        std::string recordText = gunzip(readBytes(recordOf(stick)));
        recordText[recordText.find("contents/one.mp3")] = 'C';  // under its own #sha256 line
        writeBytes(recordOf(stick), gzip(recordText));
        const BaselineMoreReading reading = readRekordboxBaselineMore(stick);
        assert(reading.companion == File::Read && reading.record == File::Damaged && !reading.error.empty());
        assert(!reading.kindRecorded(GenreKind) && !genreNow(stick, K1));
        assert(reading.countedLines(DeletedKind).size() == 1);
        const std::string before = readBytes(companionOf(stick));
        std::string error;
        assert(!writeGenres(stick, {{K1, "House"}}, nullptr, &error) && contains(error, "cannot be read"));
        assert(readBytes(companionOf(stick)) == before);
        std::cout << "case 6 (a damaged record: bound lines do not count, free ones do; no write) OK\n";
    }

    // 7. Seabass 1.0.
    {
        const fs::path stick = freshStick("one_zero");
        const RekordboxBaseline ours = record(18);
        const std::string hash = writeRecord(stick, ours);
        const std::string recordBytes = readBytes(recordOf(stick));
        std::string error;
        const auto withoutCompanion = readRekordboxBaseline(stick, &error);
        assert(withoutCompanion && error.empty());
        plantCompanion(stick, hash, DLine + "\n");
        assert(writeGenres(stick, {{K1, "House"}}));
        assert(readBytes(recordOf(stick)) == recordBytes && "the companion's writer never touches the record");
        // 1.0 reads only the record's path, with the same grammar: what it
        // reads is what it read without the companion.
        const auto withCompanion = readRekordboxBaseline(stick, &error);
        assert(withCompanion && error.empty());
        assert(withCompanion->pdbSequence == withoutCompanion->pdbSequence
               && withCompanion->tracks.size() == withoutCompanion->tracks.size()
               && withCompanion->writer == withoutCompanion->writer);
        // The record's own header has 6 fields and version 1, as 1.0 asks.
        const std::string recordText = gunzip(recordBytes);
        assert(recordText.rfind("seabass-rekordbox-baseline\t1\t18\tuuid\t", 0) == 0);
        assert(std::count(recordText.begin(), recordText.begin() + static_cast<long>(recordText.find('\n')), '\t') == 5);

        // 1.0 saves: it rewrites the record (1.0's writer field), never the
        // companion.
        const std::string companionBytes = readBytes(companionOf(stick));
        const std::string oneZero = writeRecord(stick, record(19, true));
        assert(oneZero != hash);
        assert(!contains(gunzip(readBytes(recordOf(stick))), ", records its own saves"));
        assert(readBytes(companionOf(stick)) == companionBytes);
        const BaselineMoreReading reading = readRekordboxBaselineMore(stick);
        assert(reading.companion == File::Read && reading.record == File::Read && !reading.boundLinesCount());
        assert(!reading.kindRecorded(GenreKind) && !genreNow(stick, K1) && "after 1.0's save g is not recorded");
        assert(reading.kindRecorded(DeletedKind) && reading.countedLines(DeletedKind).size() == 1 && "d counts");
        std::cout << "case 7 (1.0 reads the record beside the companion; after 1.0's save g is not recorded, d counts) OK\n";
    }

    // 8. A crash between the writes of a save.
    {
        // Save 1 left both libraries with House on K1 and recorded it.
        const fs::path stick = freshStick("crash_between");
        const std::string hash = writeRecord(stick, record(20));
        assert(writeGenres(stick, {{K1, "House"}}));
        assert(readRekordboxBaselineMore(stick).countedLines(DeletionsLostKind).empty() && "nothing was lost");
        std::string librariesBeforeSave2 = "House";
        // Save 2 changes only the genre: the libraries get Techno, the
        // record and its hash stay, and the companion's write is cut off
        // (the hook throws where the stick would go away).
        std::string error;
        bool threw = false;
        try {
            writeRekordboxBaselineGenres(
                stick, tracks({{K1, "Techno"}}), [](const std::string &) { throw std::runtime_error("stick pulled"); }, &error);
        } catch (const std::runtime_error &) {
            threw = true;
        }
        assert(threw);
        std::string now;
        assert(readRekordboxBaselineHash(stick, &now) == hash && "a genre-only save leaves the record alone");
        assert(genreNow(stick, K1) == std::optional<std::string>(librariesBeforeSave2)
               && "the old genre still counts, and it is what the libraries held before the save");

        // Save 3 writes a new record and is cut off before the companion.
        writeRecord(stick, record(21));
        assert(!genreNow(stick, K1) && "a new record without its companion: g not recorded");
        std::cout << "case 8 (a crash between the writes: the old genre is the libraries' before that save) OK\n";
    }

    // 9. 1.0's Undo puts back the record alone.
    {
        // (a) From another save's record: our save 2 wrote record R2 and g
        //     with it; 1.0's Undo of it puts back R1 alone.
        const fs::path a = freshStick("undo_hash_differs");
        const std::string h1 = writeRecord(a, record(30));
        const std::string r1 = readBytes(recordOf(a));
        plantCompanion(a, h1, DLine + "\n");
        writeRecord(a, record(31));
        assert(writeGenres(a, {{K1, "Techno"}}));
        assert(genreNow(a, K1) == std::optional<std::string>("Techno"));
        writeBytes(recordOf(a), r1);
        const BaselineMoreReading undone = readRekordboxBaselineMore(a);
        assert(!undone.kindRecorded(GenreKind) && !genreNow(a, K1) && "the hash differs: g not recorded");
        assert(undone.countedLines(DeletedKind).size() == 1);

        // (b) To the record g was written with: our save 1 wrote R1 and g;
        //     1.0's save 2 wrote R2 (never a genre); 1.0's Undo puts back R1,
        //     and the libraries as save 1 left them.
        const fs::path b = freshStick("undo_hash_fits");
        writeRecord(b, record(32));
        const std::string r1b = readBytes(recordOf(b));
        assert(writeGenres(b, {{K1, "House"}, {K2, ""}}));
        writeRecord(b, record(33, true));
        assert(!genreNow(b, K1) && "after 1.0's save: not recorded");
        writeBytes(recordOf(b), r1b);
        assert(genreNow(b, K1) == std::optional<std::string>("House") && genreNow(b, K2) == std::optional<std::string>("")
               && "back at save 1's record: save 1's genres, which 1.0's Undo put back in the libraries");
        std::cout << "case 9 (1.0's Undo: another record, g not recorded; save 1's record, save 1's genres) OK\n";
    }

    // 10. The reader's rules per track.
    {
        const fs::path stick = freshStick("per_track");
        const std::string hash = writeRecord(stick, record(40));
        const std::string p1 = pathOf(K1);
        const std::string p4 = pathOf(K4);
        plantCompanion(stick, hash,
                       "g\tb\t" + K1 + "\tA\t" + p1 + "\n"
                       "g\tb\t" + K1 + "\tB\t" + p1 + "\n"
                       "g\tb\t" + K1 + "\tA\t" + p1 + "\n"
                       "g\tb\t" + K2 + "\tTechno\n"
                       "g\tb\tcontents/five.mp3\n"
                       "g\tb\tcontents/six.mp3\tHouse\t\n"
                       "g\tf\tcontents/three.mp3\tFree\tStick/contents/three.mp3\n"
                       "g\tb\t" + K4 + "\tHouse\t" + p4 + "\tlater field\n"
                       "g\tb\t\tNoKey\tStick/nokey.mp3\n");
        const RecordedGenres genres = recordedGenres(readRekordboxBaselineMore(stick));
        assert(genres.recorded);
        assert(!genres.genreOf(K1, p1) && "two lines for one key and path: neither believed");
        assert(!genres.genreOf(K2, pathOf(K2)) && !genres.genreOf(K2, "")
               && "a g line without a path (this branch's first commit): not recorded");
        assert(!genres.genreOf("contents/five.mp3", "") && "no genre field: not recorded (an empty field is)");
        assert(!genres.genreOf("contents/six.mp3", "") && "an empty path: not recorded");
        assert(!genres.genreOf("contents/three.mp3", "Stick/contents/three.mp3") && "a free g line records nothing");
        assert(genres.genreOf(K4, p4) == std::optional<std::string>("House") && "fields after the path are ignored");
        assert(!genres.genreOf("", "Stick/nokey.mp3") && genres.byTrack.size() == 1);
        std::cout << "case 10 (per track: duplicates, no path, missing field, binding f, extra fields) OK\n";
    }

    // 11. Lines the writer cannot write: nothing written, the hook not called.
    {
        const fs::path stick = freshStick("refusals");
        writeRecord(stick, record(50));
        int hooked = 0;
        const auto hook = [&](const std::string &) { ++hooked; };
        std::string error;
        const std::string P1 = pathOf(K1);
        const std::vector<std::pair<std::string, std::vector<BaselineMoreLine>>> refused = {
            {"g", {{"d", false, K1, {"x"}, {}}}},
            {"g", {{"g", false, K1, {"House", P1}, {}}}},
            {"g", {{"g", true, K1, {}, {}}}},
            {"g", {{"g", true, K1, {"A"}, {}}}},
            {"g", {{"g", true, K1, {"A", ""}, {}}}},
            {"g", {{"g", true, K1, {"A", P1, "B"}, {}}}},
            {"g", {{"g", true, "", {"A", P1}, {}}}},
            {"g", {{"g", true, K1, {"A", P1}, {}}, {"g", true, K1, {"B", P1}, {}}}},
            {"G", {}},
            {"", {}},
            {"g\tb", {}},
        };
        for (const auto &[kind, lines] : refused) {
            assert(!writeRekordboxBaselineMoreKind(stick, kind, lines, hook, &error) && !error.empty());
        }
        assert(hooked == 0 && !fs::exists(companionOf(stick)));
        bool threw = false;
        try {
            writeRekordboxBaselineMoreKind(stick, GenreKind, {}, NoHook, nullptr);
        } catch (const std::invalid_argument &) {
            threw = true;
        }
        assert(threw);
        // And no stick root is ever made.
        assert(!writeRekordboxBaselineMoreKind(stick / "gone", DeletedKind, {}, hook, &error));
        assert(hooked == 0 && !fs::exists(stick / "gone"));
        std::cout << "case 11 (the writer refuses what it cannot write, writing nothing) OK\n";
    }

    // 12. The path decides, byte for byte (#473): two files under one
    // pathKey each keep their own genre; a file asked under another spelling
    // than the recorded one is not recorded, never "no genre".
    {
        const fs::path stick = freshStick("exact_path");
        writeRecord(stick, record(60));
        const std::string key = "contents/cafe.mp3";
        const std::string nfc = "Contents/Caf\xC3\xA9.mp3";      // é, one code point
        const std::string nfd = "Contents/Cafe\xCC\x81.mp3";     // e + combining acute
        const std::string ete = "Contents/\xC3\x89t\xC3\xA9.mp3";  // Été
        const std::string eteSmall = "Contents/\xC3\xA9t\xC3\xA9.mp3";  // été, the same file on FAT
        std::string error;
        assert(writeRekordboxBaselineGenres(
            stick, {{{key, nfc}, "House"}, {{key, nfd}, "Techno"}, {{"contents/ete.mp3", ete}, "Disco"}}, NoHook,
            &error));
        const std::string text = companionText(stick);
        assert(contains(text, "g\tb\t" + key + "\tHouse\t" + nfc + "\n")
               && contains(text, "g\tb\t" + key + "\tTechno\t" + nfd + "\n") && "one line per file, as given");
        const RecordedGenres genres = recordedGenres(readRekordboxBaselineMore(stick));
        assert(genres.genreOf(key, nfc) == std::optional<std::string>("House"));
        assert(genres.genreOf(key, nfd) == std::optional<std::string>("Techno"));
        assert(genres.genreOf("contents/ete.mp3", ete) == std::optional<std::string>("Disco"));
        assert(!genres.genreOf("contents/ete.mp3", eteSmall) && "another spelling of the file: not recorded");
        assert(!genres.genreOf(key, "Contents/cafe.mp3") && "no such path: not recorded");
        std::cout << "case 12 (one pathKey, two exact paths, told apart; another spelling not recorded) OK\n";
    }

    // 13. A companion that cannot be read is not a damaged one: it may hold
    // d lines and unknown free lines that still count. The reader records
    // nothing from it; the writer refuses and leaves it where it is.
    // (A folder in its place: no permission tricks.)
    {
        const fs::path stick = freshStick("unreadable");
        writeRecord(stick, record(65));
        fs::create_directories(companionOf(stick));
        {
            std::ofstream inside(companionOf(stick) / "keep");
            inside << "kept\n";
        }
        const BaselineMoreReading reading = readRekordboxBaselineMore(stick);
        assert(reading.companion == File::Damaged && !reading.error.empty());
        assert(!reading.kindRecorded(GenreKind) && !reading.kindRecorded(DeletedKind));
        int hooked = 0;
        std::string error;
        BaselineMoreWriteNote note;
        assert(!writeRekordboxBaselineGenres(
            stick, tracks({{K1, "House"}}), [&](const std::string &) { ++hooked; }, &error, &note));
        assert(contains(error, "cannot be read") && hooked == 0 && !note.replacedDamaged);
        assert(fs::is_directory(companionOf(stick)) && fs::exists(companionOf(stick) / "keep"));
        std::cout << "case 13 (a companion that cannot be read: nothing recorded, never replaced) OK\n";
    }

    // 14. The record and its hash from one read; the companion weighed
    // against the hash the caller read, not against the record a later
    // save left on the stick.
    {
        const fs::path stick = freshStick("one_read");
        std::string error;
        std::string hash = "stale";
        assert(!readRekordboxBaselineAndHash(stick, &hash, &error) && error.empty() && hash.empty());
        writeRecord(stick, record(70));
        std::string h1;
        const auto r1 = readRekordboxBaselineAndHash(stick, &h1, &error);
        assert(r1 && error.empty() && r1->pdbSequence == 70);
        assert(h1 == *readRekordboxBaselineHash(stick, &error) && h1.size() == 64);
        assert(writeGenres(stick, {{K1, "Old"}}));
        // Another save between the planner's read and its look at g.
        const std::string h2 = writeRecord(stick, record(71));
        assert(h2 != h1);
        assert(writeGenres(stick, {{K1, "New"}}));
        const auto asPlanned = recordedGenres(readRekordboxBaselineMore(stick, h1, ""));
        assert(!asPlanned.recorded && !asPlanned.genreOf(K1, pathOf(K1))
               && "g bound to a later record than the one read: not recorded");
        assert(recordedGenres(readRekordboxBaselineMore(stick, h2, "")).genreOf(K1, pathOf(K1))
               == std::optional<std::string>("New"));
        const BaselineMoreReading none = readRekordboxBaselineMore(stick, std::nullopt, "");
        assert(none.record == File::Missing && !none.kindRecorded(GenreKind));
        const BaselineMoreReading refused = readRekordboxBaselineMore(stick, std::nullopt, "the record: bad");
        assert(refused.record == File::Damaged && contains(refused.error, "the record: bad")
               && !refused.kindRecorded(GenreKind));
        std::cout << "case 14 (record and hash from one read; g weighed against that hash) OK\n";
    }

    // 15. Bytes a field may hold: CR, NUL, bytes that are not UTF-8, in the
    // genre and in the path, round trip unchanged.
    {
        const fs::path stick = freshStick("odd_bytes");
        writeRecord(stick, record(80));
        const std::string genre = std::string("Hou\rse\0x\xFF\xFE end", 14);
        const std::string path = std::string("Contents/a\rb\0c\xC3(.mp3", 20);
        std::string error;
        assert(writeRekordboxBaselineGenres(stick, {{{"contents/odd.mp3", path}, genre}}, NoHook, &error));
        // Written as the main file writes them: only tab, newline and
        // backslash are escaped; the rest stays as it is, and reads back.
        assert(contains(companionText(stick), std::string("\t") + std::string("Hou\rse\0x", 8)));
        assert(recordedGenres(readRekordboxBaselineMore(stick)).genreOf("contents/odd.mp3", path)
               == std::optional<std::string>(genre));
        std::cout << "case 15 (CR, NUL and bytes that are not UTF-8 round trip) OK\n";
    }

    // 16. genresToRecord: per track of the record, the genre both libraries
    // agree on now, else the one counted before, else none (#368 S3).
    {
        const GenreTrack a{"contents/a.mp3", "Contents/A.mp3"};
        const GenreTrack b{"contents/b.mp3", "Contents/B.mp3"};
        const GenreTrack c{"contents/c.mp3", "Contents/C.mp3"};
        const GenreTrack gone{"contents/gone.mp3", "Contents/Gone.mp3"};
        const GenreTrack elsewhere{"contents/new.mp3", "Contents/New.mp3"};
        GenresAfterCommit after;
        after.agreed = {{b, "New"}, {elsewhere, "Not in the record"}};
        const auto genres = genresToRecord({a, b, c}, {{a, "Old"}, {b, "Old B"}, {gone, "Gone"}}, after);
        assert((genres == std::map<GenreTrack, std::string>{{a, "Old"}, {b, "New"}}));
        // A Sync lists EVERY track whose genres agree, the unchanged ones
        // too: the same result where they agree with what was counted.
        after.agreed = {{a, "Old"}, {b, "New"}};
        assert((genresToRecord({a, b, c}, {{a, "Old"}, {b, "Old B"}}, after)
                == std::map<GenreTrack, std::string>{{a, "Old"}, {b, "New"}}));
        std::cout << "case 16 (genresToRecord: agreed, else carried, else none; only the record's tracks) OK\n";
    }

    // 16b. Forget (#368 S3 review): an agreed genre under another spelling
    // of the path, or a key whose genre changed and could not be read back,
    // carries nothing; the old genre is never kept as if it still held.
    {
        const GenreTrack eteBig{"contents/ete.mp3", "Contents/\xC3\x89t\xC3\xA9.mp3"};    // Été
        const GenreTrack eteSmall{"contents/ete.mp3", "Contents/\xC3\xA9t\xC3\xA9.mp3"};  // été, the same file on FAT
        const GenreTrack other{"contents/other.mp3", "Contents/Other.mp3"};
        const GenreTrack kept{"contents/kept.mp3", "Contents/Kept.mp3"};
        GenresAfterCommit after;
        after.agreed = {{eteSmall, "Disco"}};
        after.unknownKeys = {"contents/other.mp3"};
        const auto genres =
            genresToRecord({eteBig, other, kept}, {{eteBig, "Old"}, {other, "Old"}, {kept, "Kept"}}, after);
        assert((genres == std::map<GenreTrack, std::string>{{kept, "Kept"}})
               && "spelling mismatch and unread key: forgotten; the rest carried");
        std::cout << "case 16b (forget: another spelling, a key not read back) OK\n";
    }

    // 17. rewriteRecordedGenres after a new record: the g lines counted
    // before it count again, bound to it; an agreed genre replaces one.
    {
        const fs::path stick = freshStick("rewrite_after_record");
        std::string error;
        // Nothing to record and no companion: nothing written.
        writeRecord(stick, record(90));
        assert(rewriteRecordedGenres(stick, CountedGenres{}, GenresAfterCommit{}, NoHook, &error) && error.empty());
        assert(!fs::exists(companionOf(stick)));

        const GenreTrack one{"contents/one.mp3", "Contents/One.mp3"};  // record()'s track
        assert(writeRekordboxBaselineGenres(stick, {{one, "House"}}, NoHook, &error));
        const CountedGenres counted = countedGenres(stick);
        assert(counted.state == CountedGenres::State::Read
               && (counted.byTrack == std::map<GenreTrack, std::string>{{one, "House"}}));
        const std::string next = writeRecord(stick, record(91));
        assert(!recordedGenres(readRekordboxBaselineMore(stick)).genreOf(one.first, one.second)
               && "a new record: the old g lines are stale");
        int hooked = 0;
        assert(rewriteRecordedGenres(stick, counted, GenresAfterCommit{}, [&](const std::string &) { ++hooked; }, &error));
        assert(hooked == 1 && readRekordboxBaselineMore(stick).boundToHash == next);
        assert(recordedGenres(readRekordboxBaselineMore(stick)).genreOf(one.first, one.second)
               == std::optional<std::string>("House"));

        writeRecord(stick, record(92));
        GenresAfterCommit techno;
        techno.agreed = {{one, "Techno"}};
        techno.changed = true;
        assert(rewriteRecordedGenres(stick, countedGenres(stick), techno, NoHook, &error));
        assert(recordedGenres(readRekordboxBaselineMore(stick)).genreOf(one.first, one.second)
               == std::optional<std::string>("Techno"));

        // No record any more: genres to record cannot be bound.
        fs::remove(stick / "Seabass" / "rekordbox-baseline.tsv.gz");
        CountedGenres house;
        house.byTrack = {{one, "House"}};
        assert(!rewriteRecordedGenres(stick, house, GenresAfterCommit{}, NoHook, &error) && !error.empty());
        std::cout << "case 17 (rewriteRecordedGenres carries the counted genres onto a new record) OK\n";
    }

    // 18. rewriteRecordedGenres never throws: a backup hook that throws
    // (the stick full or pulled) is false with the reason, and nothing
    // is written.
    {
        const fs::path stick = freshStick("throwing_hook");
        writeRecord(stick, record(95));
        const GenreTrack one{"contents/one.mp3", "Contents/One.mp3"};
        CountedGenres counted;
        counted.byTrack = {{one, "House"}};
        std::string error;
        bool threw = false;
        bool written = true;
        try {
            written = rewriteRecordedGenres(
                stick, counted, GenresAfterCommit{}, [](const std::string &) { throw std::runtime_error("stick pulled"); },
                &error);
        } catch (...) {
            threw = true;
        }
        assert(!threw && !written && contains(error, "stick pulled") && !fs::exists(companionOf(stick)));
        std::cout << "case 18 (a throwing backup hook: false with the reason, never a throw) OK\n";
    }

    // 19. countedGenres does not hide what it could not read: a companion
    // that could not be read is not carried as "no genres" (one bad read
    // would erase them all), and one of a newer version is left to the
    // Seabass that wrote it, without a write and without failing.
    {
        const fs::path stick = freshStick("counted_states");
        const std::string hash = writeRecord(stick, record(96));
        const GenreTrack one{"contents/one.mp3", "Contents/One.mp3"};
        fs::create_directories(companionOf(stick));  // a folder in its place
        const CountedGenres unreadable = countedGenres(stick);
        assert(unreadable.state == CountedGenres::State::Unreadable && !unreadable.error.empty());
        std::string error;
        GenresAfterCommit after;
        after.agreed = {{one, "House"}};
        assert(!rewriteRecordedGenres(stick, unreadable, after, NoHook, &error) && contains(error, "could not be read"));
        assert(fs::is_directory(companionOf(stick)));
        fs::remove(companionOf(stick));

        const std::string newer =
            gzip(sealed("seabass-rekordbox-baseline-more\t2\t" + hash + "\tSeabass\n" + DLine + "\n"));
        writeBytes(companionOf(stick), newer);
        const CountedGenres other = countedGenres(stick);
        assert(other.state == CountedGenres::State::OtherVersion);
        std::string note;
        assert(rewriteRecordedGenres(stick, other, after, NoHook, &error, &note) && error.empty()
               && contains(note, "newer version"));
        assert(readBytes(companionOf(stick)) == newer && "the newer Seabass's file is left alone");
        std::cout << "case 19 (countedGenres: unreadable is not empty; a newer version is left alone) OK\n";
    }

    // 20. countedGenres when the RECORD cannot be read once (third review
    // round): whether the g lines are bound to it cannot be told, so it is
    // Unreadable, never Read with no genres, which the next record write
    // would turn into a companion without a single genre, silently. Once
    // the record reads again, the same lines count again.
    {
        const fs::path stick = freshStick("counted_record_damaged");
        const std::string hash = writeRecord(stick, record(97));
        plantCompanion(stick, hash, gLine(K1, "House") + DLine + "\n");
        const std::string recordBytes = readBytes(recordOf(stick));
        std::string recordText = gunzip(recordBytes);
        recordText[recordText.find("contents/one.mp3")] = 'C';  // under its own #sha256 line
        writeBytes(recordOf(stick), gzip(recordText));
        const CountedGenres damaged = countedGenres(stick);
        assert(damaged.state == CountedGenres::State::Unreadable && "a damaged record is not a record with no genres");
        assert(!damaged.error.empty() && damaged.byTrack.empty());
        const std::string companionBefore = readBytes(companionOf(stick));
        std::string error;
        assert(!rewriteRecordedGenres(stick, damaged, GenresAfterCommit{}, NoHook, &error)
               && contains(error, "could not be read"));
        assert(readBytes(companionOf(stick)) == companionBefore && "no g line written over it");

        writeBytes(recordOf(stick), recordBytes);  // reads again
        const CountedGenres again = countedGenres(stick);
        assert(again.state == CountedGenres::State::Read && again.byTrack.size() == 1
               && again.byTrack.begin()->second == "House");
        std::cout << "case 20 (countedGenres: a record that cannot be read is Unreadable, not no genres) OK\n";
    }

    fs::remove_all(seabass::testing::scratchRoot() / "rekordbox_baseline_more_file_test");
    std::cout << "all cases passed\n";
    return 0;
}
