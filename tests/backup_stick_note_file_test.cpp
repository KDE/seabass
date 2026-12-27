// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The note on a backup stick (#348): when it counts, that every field comes
// back from the file, and that a file with anything wrong is refused by
// name. A note taken for another stick's, or half read, would say that the
// DJ removed or changed what they never touched.

#include "infrastructure/local/backup_stick_note_file.hpp"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <limits>
#include <locale>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/local/gzip_text.hpp"
#include "infrastructure/local/record_text.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using application::BackupStickNote;
using application::StickIdentity;
using application::noteCounts;
using domain::CuePoint;
using infrastructure::local::readBackupStickNote;
using infrastructure::local::writeBackupStickNote;
namespace paths = infrastructure::paths;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << "\n";
        ++failures;
    }
}

StickIdentity stick(const std::string &serial, const std::string &uuid, const std::string &label = "DJ")
{
    StickIdentity identity;
    identity.hardwareSerial = serial;
    identity.filesystemUuid = uuid;
    identity.label = label;
    identity.capacityBytes = 64'000'000'000;
    return identity;
}

void whoseNote()
{
    BackupStickNote note;
    note.mainStick = stick("S1", "1A2B-3C4D");
    note.backup = stick("S2", "5E6F-7A8B");
    const auto counts = [&](const StickIdentity &a, const StickIdentity &b) { return noteCounts(note, a, b); };
    const StickIdentity a = note.mainStick;
    const StickIdentity b = note.backup;
    check(counts(a, b), "the two sticks of the note");
    check(counts(stick("S1", "1A2B-3C4D", "New name"), stick("S2", "5E6F-7A8B", "")), "a stick renamed is the same");
    check(counts(stick("S1", "1a2b3c4d"), stick("", "5e6f7a8b")), "another system's spelling, and no serial there");
    check(!counts(b, a), "the two the other way round");
    check(!counts(stick("S1", "9999-9999"), b), "the main stick formatted since");
    check(!counts(a, stick("S2", "9999-9999")), "the backup formatted since");
    check(!counts(stick("S3", "3333-3333"), b), "another main stick");
    check(!counts(a, stick("S3", "3333-3333")), "the note copied to another stick");
    check(!counts(a, stick("S3", "5E6F-7A8B")), "the backup cloned bit by bit");
    check(!counts(stick("S1", ""), b), "an id known then and not now");
    check(!counts(StickIdentity(), StickIdentity()), "nothing known");
    note.mainStick = stick("", "");
    check(!counts(stick("", ""), b), "never by label and size");
    note.mainStick = stick("S1", "");
    check(counts(stick("S1", ""), b), "a serial where the filesystem has no id");
    note.mainStick = a;
    note.backup = stick("", "1A2B-3C4D");
    check(!counts(a, stick("", "1A2B-3C4D")), "two sticks nothing tells apart");
    note.backup = b;
    StickIdentity folder = b;
    folder.explicitLibraryId = "/home/x";
    check(!counts(a, folder), "a folder is no stick");
}

BackupStickNote fullNote()
{
    BackupStickNote note;
    note.mainStick = stick("S1", "1A2B-3C4D", "Main\tstick");
    note.backup = stick("", "5E6F-7A8B", "Ersatz ü");
    note.updatedAtUnix = 1798400000;
    note.writer = "Seabass 2.0";
    auto &track = note.inCommon.tracks["contents/b/ü one.mp3"];
    track.placeOnA = "contents/a/one.mp3";
    track.sizeOnA = 5000000001;
    track.sizeOnB = 7;
    auto &row = track.rows["rekordbox"];
    row.rating = 0;
    row.comment = "two\nlines, a\ttab and a \\";
    row.genre = "House";
    row.grid = "g1";
    row.waveforms = "w1";
    CuePoint hot;
    hot.kind = CuePoint::Kind::Hot;
    hot.hotCueNumber = 8;
    hot.positionMs = 1234.0 + 1.0 / 3.0;
    hot.comment = "Drop";
    hot.isLoop = true;
    hot.loopEndMs = 2345.678901234567;
    CuePoint memory;
    memory.positionMs = 0.0;
    row.cues = {hot, memory};
    track.rows["engine"];
    note.inCommon.tracks["contents/b/two.mp3"].placeOnA = "contents/a/two.mp3";
    note.inCommon.playlists["rekordbox"][{"Sets"}].folder = true;
    note.inCommon.playlists["rekordbox"][{"Sets", ""}].members = {{"contents/b/two.mp3", true}, {"contents/b/ü one.mp3", false}};
    note.inCommon.playlists["engine"][{"Sets\tand"}];
    note.inCommon.declined["9:rekordbox1:4"] = "";
    note.inCommon.declined["key\n2"] = "state";
    return note;
}

// The short ways for whole numbers, and the one stream for the others, give
// what a new stream gives, also after a text that is no number.
void numbers()
{
    using infrastructure::local::formatDouble;
    using infrastructure::local::parseDouble;
    for (const double value : {0.0, -0.0, 1.0, -5.0, 217370.0, 999999999999999.0, 1e15, 123456789012345678.0, 1e17, 1e300, 0.1,
                               1234.0 + 1.0 / 3.0, 1e-7, 5e-324}) {
        std::ostringstream plain;
        plain.imbue(std::locale::classic());
        plain.precision(17);
        plain << value;
        const std::string text = formatDouble(value);
        check(text == plain.str(), "written as before: " + plain.str() + ", not " + text);
        double back = 1;
        check(value == 5e-324 || (parseDouble(text, back) && back == value && std::signbit(back) == std::signbit(value)),
              "read back the same: " + text);
        for (const char *bad : {"", " 1", "x", "1x", "1.5 ", "1e999", "nan"}) {
            check(!parseDouble(bad, back), std::string("not a number: \"") + bad + "\"");
        }
    }
    for (const auto &[text, value] : std::vector<std::pair<std::string, double>>{
             {"007", 7}, {"123456789012345", 123456789012345.0}, {"1234567890123456", 1234567890123456.0}, {"1.50", 1.5}, {"1e3", 1000}, {"+3", 3}}) {
        double read = 0;
        check(parseDouble(text, read) && read == value, "read: " + text);
    }
}

bool sameIdentity(const StickIdentity &a, const StickIdentity &b)
{
    return a.hardwareSerial == b.hardwareSerial && a.filesystemUuid == b.filesystemUuid && a.label == b.label
        && a.capacityBytes == b.capacityBytes;
}

bool sameNote(const BackupStickNote &a, const BackupStickNote &b)
{
    if (!sameIdentity(a.mainStick, b.mainStick) || !sameIdentity(a.backup, b.backup) || a.updatedAtUnix != b.updatedAtUnix
        || a.writer != b.writer || a.inCommon.declined != b.inCommon.declined || a.inCommon.tracks.size() != b.inCommon.tracks.size()
        || a.inCommon.playlists.size() != b.inCommon.playlists.size()) {
        return false;
    }
    for (const auto &[place, track] : a.inCommon.tracks) {
        const auto other = b.inCommon.tracks.find(place);
        if (other == b.inCommon.tracks.end() || other->second.placeOnA != track.placeOnA || other->second.sizeOnA != track.sizeOnA
            || other->second.sizeOnB != track.sizeOnB || other->second.rows.size() != track.rows.size()) {
            return false;
        }
        for (const auto &[format, row] : track.rows) {
            const auto found = other->second.rows.find(format);
            if (found == other->second.rows.end()) {
                return false;
            }
            const auto &two = found->second;
            if (row.rating != two.rating || row.comment != two.comment || row.genre != two.genre || row.grid != two.grid
                || row.waveforms != two.waveforms || row.cues.size() != two.cues.size()) {
                return false;
            }
            for (std::size_t i = 0; i < row.cues.size(); ++i) {
                const CuePoint &x = row.cues[i];
                const CuePoint &y = two.cues[i];
                if (x.kind != y.kind || x.hotCueNumber != y.hotCueNumber || x.positionMs != y.positionMs || x.comment != y.comment
                    || x.isLoop != y.isLoop || x.loopEndMs != y.loopEndMs) {
                    return false;
                }
            }
        }
    }
    for (const auto &[format, lists] : a.inCommon.playlists) {
        const auto other = b.inCommon.playlists.find(format);
        if (other == b.inCommon.playlists.end() || other->second.size() != lists.size()) {
            return false;
        }
        for (const auto &[titles, list] : lists) {
            const auto found = other->second.find(titles);
            if (found == other->second.end() || found->second.folder != list.folder || found->second.members != list.members) {
                return false;
            }
        }
    }
    return true;
}

std::string bytesOf(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

void put(const fs::path &file, const std::string &bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
}

std::string textOf(const std::string &gzipped)
{
    std::istringstream in(gzipped);
    std::string text;
    std::string problem;
    check(infrastructure::local::gunzip(in, false, 1u << 24, &text, &problem), "the note is gzip: " + problem);
    return text;
}

void theFile()
{
    const fs::path root = testing::scratchRoot() / "backup_stick_note_file_test" / pathFromUtf8("Stick ü");
    std::error_code ec;
    fs::remove_all(root, ec);
    const auto noHook = [](const std::string &) {};
    std::string error;

    check(!writeBackupStickNote(root, fullNote(), noHook, &error) && !error.empty(), "no stick there: not written");
    check(!fs::exists(root), "and none is made");
    fs::create_directories(root);
    bool asked = false;
    check(!writeBackupStickNote(root, fullNote(), [&](const std::string &) { asked = true; }, &error) && fs::is_empty(root) && !asked,
          "nor is anything done in the mount point a stick left behind");
    fs::create_directories(root / "PIONEER");
    error = "old";
    check(!readBackupStickNote(root, &error) && error.empty(), "a stick without a note is no error");

    const fs::path file = paths::stickBackupNote(root);
    std::string told;
    bool there = true;
    check(writeBackupStickNote(root, fullNote(),
                               [&](const std::string &path) {
                                   told = path;
                                   there = fs::exists(file);
                               },
                               &error),
          "written: " + error);
    check(told == pathToUtf8(file) && !there, "the save hears of the file before it changes");
    const auto back = readBackupStickNote(root, &error);
    check(back && error.empty(), "read back: " + error);
    check(back && sameNote(*back, fullNote()), "every field comes back");
    const std::string good = bytesOf(file);

    BackupStickNote wrong = fullNote();
    wrong.inCommon.tracks["contents/b/ü one.mp3"].rows["rekordbox"].cues[0].positionMs = std::numeric_limits<double>::quiet_NaN();
    told.clear();
    check(!writeBackupStickNote(root, wrong, [&](const std::string &path) { told = path; }, &error) && !error.empty(), "a cue at no place");
    wrong = fullNote();
    wrong.inCommon.tracks["x"];
    check(!writeBackupStickNote(root, wrong, [&](const std::string &path) { told = path; }, &error), "a track with no place on A");
    check(told.empty() && bytesOf(file) == good, "nothing is touched by a note that can't be written");

    const auto refused = [&](const std::string &bytes, const std::string &what) {
        put(file, bytes);
        const auto note = readBackupStickNote(root, &error);
        check(!note, what + ": is no note");
        check(error.find(pathToUtf8(file)) == 0, what + ": the error names the file: " + error);
        check(bytesOf(file) == bytes, what + ": reading leaves it alone");
    };
    refused("", "an empty file");
    refused("not gzip at all", "another file");
    refused(good.substr(0, good.size() / 2), "half a file");
    refused(good + "x", "something behind it");
    std::string flipped = good;
    flipped[good.size() / 2] = static_cast<char>(flipped[good.size() / 2] ^ 0x10);
    refused(flipped, "a flipped bit");

    // The text changed: once with the old hash, once with a right one.
    const std::string text = textOf(good);
    const std::string body = text.substr(0, text.rfind("#sha256"));
    const auto zipped = [](const std::string &plain) {
        std::string problem;
        return infrastructure::local::gzipBytes(plain, &problem).value_or("");
    };
    const auto signedText = [&](const std::string &plain) {
        return zipped(plain + "#sha256\t" + infrastructure::hashing::toHex(infrastructure::hashing::Sha256::of(plain)) + "\n");
    };
    const auto with = [&](const std::string &from, const std::string &to) {
        std::string changed = body;
        const std::size_t at = changed.find(from);
        check(at != std::string::npos, "the test finds " + from);
        return at == std::string::npos ? changed : changed.replace(at, from.size(), to);
    };
    put(file, signedText(body));
    check(readBackupStickNote(root, &error).has_value(), "the test signs as the writer does: " + error);
    refused(zipped(body), "no hash line");
    refused(zipped(with("House", "Techno") + text.substr(body.size())), "a changed word");
    refused(signedText(with("note\t1\t", "note\t2\t")), "a newer version");
    check(error.find("newer format version") != std::string::npos, "is told as that: " + error);
    bool newer = false;
    check(!readBackupStickNote(root, &error, &newer) && newer, "so that a save can leave it");
    refused(zipped(with("note\t1\t", "note\t2\t") + text.substr(body.size())), "a newer version, damaged");
    check(!readBackupStickNote(root, &error, &newer) && !newer, "is only damaged");
    refused(signedText(with("seabass-backup-stick-note", "seabass-rekordbox-baseline")), "another record");
    refused(signedText(with("\ns\tbackup", "\ns\tmain")), "one stick named twice");
    refused(signedText(body.substr(0, body.find("\ns\tbackup") + 1)), "one stick missing");
    refused(signedText(with("\nc\thot\t8", "\nc\thot\teight")), "a pad that is no number");
    refused(signedText(with("\nr\trekordbox\t0", "\nr\trekordbox\t")), "a rating that is none");
    refused(signedText(with("\np\t", "\nq\t")), "an unknown line");
    refused(signedText(with("\nr\tengine", "\nm\t1\tx\nr\tengine")), "a member outside a playlist");
    refused(signedText(body + "c\tmemory\t0\t1\t0\t0\t\n"), "a cue outside a track");
    refused(signedText(body + "x\tkey\\n2\tother\n"), "one item twice");
    refused(signedText(body + "t\tcontents/b/two.mp3\ty\t0\t0\n"), "one track twice");
    refused(signedText(with("\t7\t5000000001\n", "\t7\n")), "a track with one size");
    refused(signedText(with("\t7\t5000000001\n", "\t-7\t5000000001\n")), "a size that is none");
    refused(signedText(body + "x\tbad\\q\t\n"), "a bad escape");
    refused(signedText(""), "nothing in it");

    // Replaced whole; and a folder in the way is no note.
    BackupStickNote small;
    small.mainStick = stick("S1", "1");
    small.backup = stick("S2", "2");
    check(writeBackupStickNote(root, small, noHook, &error), "a damaged note is replaced: " + error);
    const auto second = readBackupStickNote(root, &error);
    check(second && sameNote(*second, small), "by the new one, whole");
    fs::remove(file);
    fs::create_directories(file / "x");
    check(!readBackupStickNote(root, &error) && !error.empty(), "a folder in its place");
    check(!writeBackupStickNote(root, small, noHook, &error) && !error.empty(), "can't be written over");
    fs::remove_all(root, ec);
}

}  // namespace

int main()
{
    whoseNote();
    numbers();
    theFile();
    if (failures != 0) {
        std::cerr << failures << " checks failed\n";
        return 1;
    }
    std::cout << "backup_stick_note_file_test passed\n";
    return 0;
}
