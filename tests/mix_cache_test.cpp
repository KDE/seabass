// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The stick's mix cache (infrastructure/local/mix_cache.hpp): what goes
// in comes out, trusted only while the file and the measure's revision
// are as they were.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "infrastructure/file_clock.hpp"
#include "infrastructure/local/mix_cache.hpp"
#include "infrastructure/stick_job_gate.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

using seabass::infrastructure::local::MixCache;
namespace fs = std::filesystem;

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

std::string writeFile(const fs::path &p, const std::string &data)
{
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    out << data;
    return seabass::pathToUtf8(p);
}

musicanalyze::experimental::MixMeasures sample()
{
    musicanalyze::experimental::MixMeasures m;
    m.kickLagMs = 41.2698;
    m.kickSpreadMs = 3.1746;
    m.kickWithoutBodyShare = 0.0417;
    m.beatIntervalMs = 468.75;
    m.kickLowEndMs = 42.6;
    m.kickOnsetMs = 24.1;
    m.isKickSteady = true;
    m.gridOffsetMs = -0.4535;
    m.hasDownbeat = true;
    m.gridOnBeatRatio = 2.5;
    m.groove.emplace();
    for (std::size_t band = 0; band < musicanalyze::experimental::GrooveBands; ++band) {
        for (std::size_t step = 0; step < musicanalyze::experimental::GrooveSteps; ++step) {
            (*m.groove)[band][step] = step % 24 == band ? 0.123456f : (step == 95 ? 0.000004f : 0.0f);
        }
    }
    return m;
}

bool closeTo(double a, double b, double room)
{
    return std::abs(a - b) <= room;
}

}  // namespace

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "seabass_mix_cache_test";
    fs::remove_all(root);
    fs::create_directories(root);
    const std::string audio = writeFile(root / "Contents" / "a" / "track.mp3", "not really audio, but a real file");
    const std::string other = writeFile(root / "Contents" / "b" / "short.mp3", "another file");
    const std::string elsewhere = writeFile(seabass::testing::scratchRoot() / "seabass_mix_cache_elsewhere.mp3", "x");

    // A round trip: the measures, rounded as written, and an error alone.
    {
        MixCache cache(seabass::pathToUtf8(root));
        check(!cache.lookup(audio).has_value(), "an empty cache knows nothing");
        cache.store(audio, sample());
        musicanalyze::experimental::MixMeasures refused;
        refused.error = musicanalyze::AnalysisError::TooShort;
        cache.store(other, refused);
        const std::string offBeat = writeFile(root / "Contents" / "c" / "off.mp3", "a third file");
        musicanalyze::experimental::MixMeasures notFitting;
        notFitting.error = musicanalyze::AnalysisError::GridDoesNotFit;
        notFitting.gridOnBeatRatio = 0.0000123456;
        cache.store(offBeat, notFitting);
        // A ratio a hair under the cut, refused: it reads back under it,
        // not rounded up onto it.
        const std::string nearTheCut = writeFile(root / "Contents" / "c" / "near.mp3", "a fourth file");
        musicanalyze::experimental::MixMeasures justUnder;
        justUnder.error = musicanalyze::AnalysisError::GridDoesNotFit;
        justUnder.gridOnBeatRatio = musicanalyze::experimental::MixOnBeatRatioBelow - 3.0e-7;
        cache.store(nearTheCut, justUnder);
        // Another refusal keeps its error alone, a ratio beside it or not.
        const std::string tooShort = writeFile(root / "Contents" / "c" / "short.mp3", "a fifth file");
        musicanalyze::experimental::MixMeasures shortWithRatio;
        shortWithRatio.error = musicanalyze::AnalysisError::TooShort;
        shortWithRatio.gridOnBeatRatio = 1.5;
        cache.store(tooShort, shortWithRatio);
        cache.store(elsewhere, sample());
        check(cache.size() == 5, "a file off the stick is not kept");
        check(cache.save(), "saved");
        check(fs::exists(root / "Seabass" / "caches" / "mix.jsonl"), "at <stick>/Seabass/caches/mix.jsonl");

        const MixCache reloaded(seabass::pathToUtf8(root));
        const auto got = reloaded.lookup(audio);
        check(got.has_value(), "read back");
        if (got) {
            check(got->kickLagMs && closeTo(*got->kickLagMs, 41.2698, 0.001), "the lag");
            check(got->kickSpreadMs && closeTo(*got->kickSpreadMs, 3.1746, 0.001), "the spread");
            check(closeTo(got->kickWithoutBodyShare, 0.0417, 1e-6), "the share without a body");
            check(closeTo(got->beatIntervalMs, 468.75, 1e-6) && got->kickLowEndMs && closeTo(*got->kickLowEndMs, 42.6, 1e-6),
                  "the beat and the kick's low end");
            check(got->isKickSteady && got->hasDownbeat && got->groove.has_value(), "steady, bar known, a groove");
            check(closeTo(got->gridOffsetMs, -0.4535, 0.001), "the offset");
            check(got->kickOnsetMs && closeTo(*got->kickOnsetMs, 24.1, 1e-6), "the onset");
            check(got->gridOnBeatRatio && *got->gridOnBeatRatio == 2.5, "the on-beat ratio");
            check(got->groove && closeTo((*got->groove)[2][2], 0.12346, 1e-7), "the groove, to 5 decimals");
            check(got->groove && (*got->groove)[0][95] == 0.0f, "a value under the fifth decimal is 0");
            check(got->revision == musicanalyze::experimental::mixRevision() && got->isValid(), "revision, no error");
        }
        const auto refusedBack = reloaded.lookup(other);
        check(refusedBack && refusedBack->error == musicanalyze::AnalysisError::TooShort && !refusedBack->kickLagMs && !refusedBack->gridOnBeatRatio,
              "the error alone");
        const auto notFittingBack = reloaded.lookup(offBeat);
        check(notFittingBack && notFittingBack->error == musicanalyze::AnalysisError::GridDoesNotFit && notFittingBack->gridOnBeatRatio
                  && closeTo(*notFittingBack->gridOnBeatRatio, 0.0000123456, 1e-12),
              "a grid that does not fit keeps its on-beat ratio");
        const auto justUnderBack = reloaded.lookup(nearTheCut);
        check(justUnderBack && justUnderBack->gridOnBeatRatio
                  && *justUnderBack->gridOnBeatRatio == musicanalyze::experimental::MixOnBeatRatioBelow - 3.0e-7
                  && musicanalyze::experimental::isGridHalfBeatOut(*justUnderBack),
              "a ratio a hair under the cut reads back exactly, still under it");
        const auto tooShortBack = reloaded.lookup(tooShort);
        check(tooShortBack && tooShortBack->error == musicanalyze::AnalysisError::TooShort && !tooShortBack->gridOnBeatRatio,
              "another refusal keeps its error alone");
    }

    // A refusal is written in the words the file has always had, so a line
    // written before the measures had an AnalysisError reads back as the
    // same refusal; a word the cache does not know is not trusted.
    {
        const std::vector<std::pair<musicanalyze::AnalysisError, std::string>> spelled{
            {musicanalyze::AnalysisError::TooShort, "too short"},
            {musicanalyze::AnalysisError::TooLong, "too long"},
            {musicanalyze::AnalysisError::SampleRateUnsupported, "unsupported sample rate"},
            {musicanalyze::AnalysisError::GridNotUsable, "grid not usable"},
            {musicanalyze::AnalysisError::NoBeatFound, "no beat found"},
            {musicanalyze::AnalysisError::NoSampleRate, "no sample rate"},
            {musicanalyze::AnalysisError::NoSamples, "no samples"},
            // The two words that are not errorString()'s ("the sample rate
            // is too low", "already finished"), so they show it when
            // lineFor() writes the log's text instead of the file's.
            {musicanalyze::AnalysisError::SampleRateTooLow, "sample rate too low"},
            {musicanalyze::AnalysisError::AlreadyFinished, "finished"},
            // Last: the unknown word below replaces this one.
            {musicanalyze::AnalysisError::GridDoesNotFit, "grid does not fit"},
        };
        const fs::path file = root / "Seabass" / "caches" / "mix.jsonl";
        for (const auto &[error, words] : spelled) {
            MixCache cache(seabass::pathToUtf8(root));
            musicanalyze::experimental::MixMeasures refusal;
            refusal.error = error;
            refusal.gridOnBeatRatio = 0.5;
            cache.store(other, refusal);
            check(cache.save(), "stored the refusal " + words);
            std::ifstream in(file, std::ios::binary);
            const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            check(text.find("\"error\":\"" + words + "\"") != std::string::npos, "written as \"" + words + "\"");
            const auto back = MixCache(seabass::pathToUtf8(root)).lookup(other);
            check(back && back->error == error, "\"" + words + "\" reads back as the same refusal");
            check(back && back->gridOnBeatRatio.has_value() == (error == musicanalyze::AnalysisError::GridDoesNotFit),
                  "\"" + words + "\": the on-beat ratio kept only where the grid does not fit");
        }
        std::ifstream in(file, std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();
        const std::string was = "\"error\":\"grid does not fit\"";
        const std::size_t at = text.find(was);
        check(at != std::string::npos, "the error word to change");
        if (at != std::string::npos) {
            text.replace(at, was.size(), "\"error\":\"a word from elsewhere\"");
            writeFile(file, text);
            check(!MixCache(seabass::pathToUtf8(root)).lookup(other).has_value(), "an error word the cache does not know: not trusted");
        }
        // The same on a line that has every measure: not read as measured.
        MixCache measured(seabass::pathToUtf8(root));
        measured.store(other, sample());
        check(measured.save(), "stored a measured line");
        std::ifstream again(file, std::ios::binary);
        std::string full((std::istreambuf_iterator<char>(again)), std::istreambuf_iterator<char>());
        again.close();
        // On the line of that file, not on another file's.
        const std::string none = "\"error\":\"\"";
        const std::size_t path = full.find("\"path\":\"Contents/b/short.mp3\"");
        const std::size_t lineStart = path == std::string::npos ? std::string::npos : full.rfind('\n', path);
        const std::size_t empty = full.find(none, lineStart == std::string::npos ? 0 : lineStart);
        const std::size_t lineEnd = full.find('\n', path == std::string::npos ? 0 : path);
        check(path != std::string::npos && empty != std::string::npos && empty < lineEnd, "a measured line has an empty error");
        if (empty != std::string::npos) {
            full.replace(empty, none.size(), "\"error\":\"a word from elsewhere\"");
            writeFile(file, full);
            check(!MixCache(seabass::pathToUtf8(root)).lookup(other).has_value(),
                  "an error word the cache does not know beside every measure: not trusted");
        }
    }

    // A cancelled measurement says nothing of the file: not stored, and
    // the measures stored before it stay.
    {
        MixCache cache(seabass::pathToUtf8(root));
        cache.store(other, sample());
        check(cache.save(), "stored the measures before the cancel");
        musicanalyze::experimental::MixMeasures cancelled;
        cancelled.error = musicanalyze::AnalysisError::Cancelled;
        cache.store(other, cancelled);
        const auto kept = cache.lookup(other);
        check(kept && kept->isValid(), "a cancelled measurement does not replace the stored one in memory");
        cache.save();
        const auto back = MixCache(seabass::pathToUtf8(root)).lookup(other);
        check(back && back->isValid() && back->beatIntervalMs == sample().beatIntervalMs,
              "a cancelled measurement does not replace the stored one in the file");
        // Never written, so a line that says it was made by hand or
        // elsewhere: not trusted, even with every measure beside it.
        const fs::path file = root / "Seabass" / "caches" / "mix.jsonl";
        std::ifstream in(file, std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();
        const std::string none = "\"error\":\"\"";
        const std::size_t path = text.find("\"path\":\"Contents/b/short.mp3\"");
        const std::size_t lineStart = path == std::string::npos ? std::string::npos : text.rfind('\n', path);
        const std::size_t empty = text.find(none, lineStart == std::string::npos ? 0 : lineStart);
        const std::size_t lineEnd = text.find('\n', path == std::string::npos ? 0 : path);
        check(path != std::string::npos && empty != std::string::npos && empty < lineEnd, "the measured line to change to cancelled");
        if (empty != std::string::npos) {
            text.replace(empty, none.size(), "\"error\":\"cancelled\"");
            writeFile(file, text);
            check(!MixCache(seabass::pathToUtf8(root)).lookup(other).has_value(), "a hand-written \"cancelled\" line: not trusted");
        }
    }

    // No lag (fewer than 16 kicks): none read back.
    {
        MixCache cache(seabass::pathToUtf8(root));
        musicanalyze::experimental::MixMeasures m = sample();
        m.kickLagMs.reset();
        m.kickSpreadMs.reset();
        m.isKickSteady = false;
        cache.store(other, m);
        check(cache.save(), "saved again");
        const MixCache reloaded(seabass::pathToUtf8(root));
        const auto got = reloaded.lookup(other);
        check(got && !got->kickLagMs && !got->isKickSteady && got->groove.has_value(), "no lag, a groove");
    }

    // A file whose size changed is stale.
    {
        writeFile(root / "Contents" / "a" / "track.mp3", "not really audio, but a real file, now longer");
        const MixCache reloaded(seabass::pathToUtf8(root));
        check(!reloaded.lookup(audio).has_value(), "size changed: stale");
    }

    // A file whose mtime changed and size did not is stale.
    {
        MixCache cache(seabass::pathToUtf8(root));
        cache.store(audio, sample());
        check(cache.save(), "stored anew");
        check(MixCache(seabass::pathToUtf8(root)).lookup(audio).has_value(), "trusted again");
        const fs::path path = seabass::pathFromUtf8(audio);
        fs::last_write_time(path, fs::last_write_time(path) + std::chrono::hours(3));
        check(!MixCache(seabass::pathToUtf8(root)).lookup(audio).has_value(), "mtime changed: stale");
    }

    // An entry of another revision, older or newer than the linked
    // library's mixRevision(), is not trusted, and the next save leaves
    // it out: the cache compares with mixRevision(), not the header's
    // MixRevision, so this does too.
    for (const int delta : {-1, +1}) {
        const std::string which = delta < 0 ? "an older revision" : "a newer revision";
        MixCache cache(seabass::pathToUtf8(root));
        cache.store(audio, sample());
        check(cache.save(), "stored once more for " + which);
        const fs::path file = root / "Seabass" / "caches" / "mix.jsonl";
        std::ifstream in(file, std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();
        const int linked = musicanalyze::experimental::mixRevision();
        const std::string now = "\"revision\":\"" + std::to_string(linked) + "\"";
        const std::string stored = "\"revision\":\"" + std::to_string(linked + delta) + "\"";
        check(text.find(now) != std::string::npos, "stored at mixRevision() before " + which);
        for (std::size_t at = text.find(now); at != std::string::npos; at = text.find(now, at)) {
            text.replace(at, now.size(), stored);
        }
        writeFile(file, text);
        MixCache changed(seabass::pathToUtf8(root));
        check(!changed.lookup(audio).has_value() && !changed.lookup(other).has_value(), which + ": not trusted, measured again");
        check(changed.dirty() && changed.save(), which + ": dropped at the next save");
        std::ifstream again(file, std::ios::binary);
        const std::string left((std::istreambuf_iterator<char>(again)), std::istreambuf_iterator<char>());
        check(left.empty(), which + ": nothing of it is left: " + left);
    }

    // A torn line costs its own entry only.
    {
        MixCache cache(seabass::pathToUtf8(root));
        cache.store(audio, sample());
        check(cache.save(), "stored for the torn line");
        const fs::path file = root / "Seabass" / "caches" / "mix.jsonl";
        std::ofstream append(file, std::ios::binary | std::ios::app);
        append << "{\"path\":\"Contents/b/short.mp3\",\"size\":\"1";
        append.close();
        check(MixCache(seabass::pathToUtf8(root)).lookup(audio).has_value(), "the whole line still read");
    }

    // The mtime is kept as Unix time, whatever the standard library's
    // file clock counts from: a stick goes between machines.
    {
        MixCache cache(seabass::pathToUtf8(root));
        cache.store(audio, sample());
        check(cache.save(), "stored for the clock");
        const fs::path path = seabass::pathFromUtf8(audio);
        const auto unixNow = std::chrono::duration_cast<std::chrono::seconds>(
                                 seabass::infrastructure::toSystemClock(fs::last_write_time(path)).time_since_epoch())
                                 .count();
        const std::string expected = "\"mtime\":\"" + std::to_string(unixNow) + "\"";
        std::ifstream in(root / "Seabass" / "caches" / "mix.jsonl", std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        check(text.find(expected) != std::string::npos, "the mtime as Unix time: " + expected);
    }

    // Entries of files gone are dropped at the next save; those whose
    // file is still there stay.
    {
        const std::string gone = writeFile(root / "Contents" / "c" / "gone.mp3", "soon gone");
        MixCache cache(seabass::pathToUtf8(root));
        cache.store(gone, sample());
        cache.store(audio, sample());
        check(cache.save(), "stored the soon gone");
        fs::remove(seabass::pathFromUtf8(gone));
        MixCache again(seabass::pathToUtf8(root));
        const std::size_t before = again.size();
        again.store(audio, sample());
        check(again.save(), "saved after the file went");
        const MixCache after(seabass::pathToUtf8(root));
        check(after.size() == before - 1, "the gone file's entry dropped: " + std::to_string(after.size()));
        check(after.lookup(audio).has_value(), "the present one kept");
    }

    // A groove value outside 0 to 1 is brought back into it.
    {
        MixCache cache(seabass::pathToUtf8(root));
        cache.store(audio, sample());
        check(cache.save(), "stored for the damaged value");
        const fs::path file = root / "Seabass" / "caches" / "mix.jsonl";
        std::ifstream in(file, std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();
        const std::size_t at = text.find("0.12346");
        check(at != std::string::npos, "the value to damage");
        text.replace(at, 7, "7.5");
        const std::size_t second = text.find("0.12346");
        text.replace(second, 7, "-3");
        writeFile(file, text);
        const auto got = MixCache(seabass::pathToUtf8(root)).lookup(audio);
        check(got.has_value(), "read with damaged values");
        if (got) {
            float highest = 0.0f;
            float least = 1.0f;
            for (const auto &band : got->groove.value_or(musicanalyze::experimental::GrooveProfile{})) {
                for (const float v : band) {
                    highest = std::max(highest, v);
                    least = std::min(least, v);
                }
            }
            check(highest <= 1.0f && least >= 0.0f, "every value within 0 to 1");
        }
    }

    // Any other value outside what a measure gives makes the entry
    // untrusted: the file is listened to again.
    for (const auto &[field, value] : std::vector<std::pair<std::string, std::string>>{
             {"lag", "41.27"}, {"spread", "3.175"}, {"offset", "-0.454"}, {"beat", "468.75"}, {"lowend", "42.6"},
             {"onset", "24.1"}, {"nobody", "0.0417"}, {"onbeat", "2.5"}}) {
        for (const std::string &wrong : field == "beat"     ? std::vector<std::string>{"-500", "1e9", "0"}
                                         : field == "onbeat" ? std::vector<std::string>{"-500", "0", "nan"}
                                                             : std::vector<std::string>{"-500", "1e9"}) {
            MixCache cache(seabass::pathToUtf8(root));
            cache.store(audio, sample());
            check(cache.save(), "stored for the " + field);
            const fs::path file = root / "Seabass" / "caches" / "mix.jsonl";
            std::ifstream in(file, std::ios::binary);
            std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            in.close();
            const std::string was = "\"" + field + "\":\"" + value + "\"";
            const std::size_t at = text.find(was);
            check(at != std::string::npos, "the " + field + " to damage in " + text.substr(0, 200));
            if (at == std::string::npos) {
                continue;
            }
            text.replace(at, was.size(), "\"" + field + "\":\"" + wrong + "\"");
            writeFile(file, text);
            check(!MixCache(seabass::pathToUtf8(root)).lookup(audio).has_value(),
                  "a " + field + " of " + wrong + ": not trusted");
        }
    }

    // A cache file past 64 MB is not this cache, and is not read: made
    // sparse here, so it costs no room.
    {
        const fs::path file = root / "Seabass" / "caches" / "mix.jsonl";
        MixCache cache(seabass::pathToUtf8(root));
        cache.store(audio, sample());
        check(cache.save(), "stored before it grows");
        check(MixCache(seabass::pathToUtf8(root)).size() > 0, "read while small");
        fs::resize_file(file, 65ull * 1024 * 1024);
        check(MixCache(seabass::pathToUtf8(root)).size() == 0, "not read past 64 MB");
    }

    // #402: while a backup has the stick, save() writes nothing there and
    // stays dirty; after it, the save writes.
    {
        const fs::path gated = root / "gated";
        const std::string first = writeFile(gated / "Contents" / "first.mp3", "first");
        const std::string second = writeFile(gated / "Contents" / "second.mp3", "second");
        const fs::path file = gated / "Seabass" / "caches" / "mix.jsonl";
        const auto bytesOf = [](const fs::path &p) {
            std::ifstream in(p, std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        };
        MixCache cache(seabass::pathToUtf8(gated));
        cache.store(first, sample());
        check(cache.save(), "saved before the backup");
        const std::string before = bytesOf(file);
        check(!before.empty(), "written before the backup");
        {
            const auto job = seabass::infrastructure::StickJobGate::instance().hold(gated, "backup");
            cache.store(second, sample());
            check(cache.save(), "a held stick is no failure: the save comes later");
            check(bytesOf(file) == before, "nothing written while the backup has the stick");
            check(cache.dirty(), "still dirty while the backup has the stick");
        }
        check(cache.save() && !cache.dirty(), "written once the backup is over");
        check(MixCache(seabass::pathToUtf8(gated)).lookup(second).has_value(), "and read back");
    }

    fs::remove_all(root);
    fs::remove(seabass::pathFromUtf8(elsewhere));
    if (failures != 0) {
        std::cerr << failures << " failed\n";
        return 1;
    }
    std::cout << "mix cache: all passed\n";
    return 0;
}
