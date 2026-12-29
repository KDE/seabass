// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <cassert>
#include <chrono>
#include <clocale>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include "infrastructure/audio/mp3_lead_in_reader.hpp"
#include "infrastructure/file_clock.hpp"
#include "infrastructure/local/cached_sample_rates.hpp"
#include "infrastructure/local/flat_json.hpp"
#include "infrastructure/local/metadata_cache.hpp"
#include "infrastructure/stick_job_gate_hold.hpp"

#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"
// Last: on Windows it brings in windows.h's macros.
#include "disk_times.hpp"

using seabass::application::FileMetadata;
using seabass::domain::Mp3LeadIn;
using seabass::infrastructure::local::CachedSampleRates;
using seabass::infrastructure::local::MetadataCache;
namespace fs = std::filesystem;

namespace
{

std::string writeFile(const fs::path &p, const std::string &data)
{
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    out << data;
    return seabass::pathToUtf8(p);
}

// The same two values MetadataCache itself stats, so a hand-written
// cache line can be made to match a real file and actually hit.
std::string currentSizeBytes(const std::string &path)
{
    return std::to_string(static_cast<long long>(fs::file_size(seabass::pathFromUtf8(path))));
}

std::string currentMtimeSeconds(const std::string &path)
{
    auto mtime = fs::last_write_time(seabass::pathFromUtf8(path));
    return std::to_string(std::chrono::floor<std::chrono::seconds>(
                              seabass::infrastructure::toSystemClock(mtime)).time_since_epoch().count());
}

FileMetadata sample()
{
    FileMetadata m;
    m.title = "Una Hora M\xc3\xa1s";
    m.artist = "The Rocketman";
    m.album = "Prototype EP";
    m.durationSeconds = 266.376;
    m.bitrate = 320;
    m.sampleRate = 44100;
    m.durationIsEstimated = false;
    return m;
}

Mp3LeadIn lameLeadIn()
{
    Mp3LeadIn l;
    l.infoFrame = true;
    l.tag = Mp3LeadIn::Tag::Lame;
    l.lameCrcValid = true;
    l.encoderDelay = 576;
    l.encoderPadding = 1404;
    l.infoFrameModeMatchesAudio = true;
    l.sampleRate = 44100;
    l.samplesPerFrame = 1152;
    return l;
}

bool sameLeadIn(const Mp3LeadIn &a, const Mp3LeadIn &b)
{
    return a.infoFrame == b.infoFrame && a.tag == b.tag && a.lameCrcValid == b.lameCrcValid
        && a.encoderDelay == b.encoderDelay && a.encoderPadding == b.encoderPadding
        && a.infoFrameModeMatchesAudio == b.infoFrameModeMatchesAudio && a.vbri == b.vbri
        && a.sampleRate == b.sampleRate && a.samplesPerFrame == b.samplesPerFrame
        && a.tagFrameFirst == b.tagFrameFirst && a.tagFrameHasCounts == b.tagFrameHasCounts;
}

// Answers what it is told and counts the files it was handed.
class CountingProbe : public seabass::application::TrackMetadataProbe
{
public:
    std::optional<FileMetadata> answer;
    int calls = 0;
    bool saysNoLength = false;
    std::optional<FileMetadata> read(const std::string &) override
    {
        ++calls;
        return answer;
    }
    seabass::application::MetadataLook look(const std::string &file) override
    {
        auto found = read(file);
        return {found, !found && saysNoLength};
    }
    std::string version = "Test 1.0";
    std::string readBy() const override { return version; }
};

void setBack(const std::string &file, std::chrono::seconds by)
{
    const fs::path path = seabass::pathFromUtf8(file);
    fs::last_write_time(path, fs::last_write_time(path) - by);
}

}  // namespace

int main(int argc, char **argv)
{
    // The MP3 lead-in fixtures (tests/fixtures/mp3-lead-in), for cases 8
    // and 9. Required: a missing directory is a failure, not a skip.
    if (argc < 2 || !fs::is_directory(argv[1])) {
        std::cerr << "usage: metadata_cache_test FIXTURE_DIR (tests/fixtures/mp3-lead-in)\n";
        return 2;
    }
    const std::string fixtures = argv[1];
    fs::path root = seabass::testing::scratchRoot() / "seabass_metadata_cache_test";
    fs::remove_all(root);
    fs::create_directories(root);
    const std::string audio = writeFile(root / "Contents" / "a" / "track.mp3", "not really audio, but a real file");

    // Case 1: an empty cache misses, then round-trips every field
    // through save/load. The non-ASCII title is deliberate -- it has to
    // survive the hand-written JSON escaping both ways.
    {
        MetadataCache cache(seabass::pathToUtf8(root));
        assert(!cache.lookup(audio).has_value());
        cache.store(audio, sample());
        assert(cache.dirty());
        assert(cache.save());
        assert(fs::exists(root / "Seabass" / "caches" / "metadata.jsonl"));

        MetadataCache reloaded(seabass::pathToUtf8(root));
        auto got = reloaded.lookup(audio);
        assert(got.has_value());
        assert(got->title == "Una Hora M\xc3\xa1s");
        assert(got->artist == "The Rocketman");
        assert(got->album == "Prototype EP");
        assert(std::abs(got->durationSeconds - 266.376) < 0.001);
        assert(got->bitrate == 320);
        assert(got->sampleRate == 44100);
        assert(!got->durationIsEstimated);
        std::cout << "case 1 (store -> save -> reload -> hit, all fields) OK\n";
    }

    // Case 2: the estimated flag survives too. It is the one field whose
    // loss would be dangerous rather than merely annoying, since a
    // caller that deletes files refuses to act on an estimate.
    {
        fs::remove(root / "Seabass" / "caches" / "metadata.jsonl");
        FileMetadata estimated = sample();
        estimated.durationIsEstimated = true;

        MetadataCache cache(seabass::pathToUtf8(root));
        cache.store(audio, estimated);
        assert(cache.save());

        MetadataCache reloaded(seabass::pathToUtf8(root));
        auto got = reloaded.lookup(audio);
        assert(got.has_value());
        assert(got->durationIsEstimated);
        std::cout << "case 2 (estimated flag round-trips) OK\n";
    }

    // Case 3: a line missing the estimated field reads back as
    // estimated, never as exact. A hand-edited line, or one written by
    // some future version that dropped the field, must not be able to
    // promote a guess into a fact that a caller then deletes a file
    // over. Written with the file's real size/mtime so the lookup
    // actually hits and the flag can be inspected.
    {
        writeFile(root / "Seabass" / "caches" / "metadata.jsonl",
                  "{\"artist\":\"A\",\"duration\":\"120.000000\",\"mtime\":\"" + currentMtimeSeconds(audio)
                      + "\",\"path\":\"Contents/a/track.mp3\",\"size\":\"" + currentSizeBytes(audio)
                      + "\",\"title\":\"T\"}\n");
        MetadataCache cache(seabass::pathToUtf8(root));
        auto got = cache.lookup(audio);
        assert(got.has_value());
        assert(got->title == "T");
        assert(got->durationIsEstimated);
        // An explicit "0" is the only thing that means exact.
        std::cout << "case 3 (missing estimated field loads as estimated) OK\n";
    }

    // Case 4: an entry is only trusted while size AND mtime both still
    // match, same strictness as DurationCache -- a re-tag that preserved
    // one of the two must not return stale artist/title.
    {
        fs::remove(root / "Seabass" / "caches" / "metadata.jsonl");
        MetadataCache cache(seabass::pathToUtf8(root));
        cache.store(audio, sample());
        assert(cache.save());

        writeFile(root / "Contents" / "a" / "track.mp3", "the file changed underneath us, and got longer");
        MetadataCache reloaded(seabass::pathToUtf8(root));
        assert(!reloaded.lookup(audio).has_value());
        std::cout << "case 4 (size/mtime change invalidates the entry) OK\n";
    }

    // Case 5: paths outside the stick root belong to no stick and are
    // never cached, and a zero duration is never stored (it is what an
    // unreadable file yields, and caching it would make the failure
    // permanent).
    {
        fs::remove(root / "Seabass" / "caches" / "metadata.jsonl");
        MetadataCache cache(seabass::pathToUtf8(root));
        cache.store("/somewhere/else/track.mp3", sample());
        assert(!cache.dirty());

        FileMetadata noDuration = sample();
        noDuration.durationSeconds = 0.0;
        cache.store(audio, noDuration);
        assert(!cache.dirty());
        std::cout << "case 5 (foreign path and zero duration are not cached) OK\n";
    }

    // Case 6: an MP3's lead-in (#50) round-trips, and so does "looked,
    // found none". A line written before the field existed reads as not
    // looked, so the file is probed again, not taken to have no lead-in.
    {
        fs::remove(root / "Seabass" / "caches" / "metadata.jsonl");
        const std::string other = writeFile(root / "Contents" / "a" / "other.mp3", "another file");
        FileMetadata withLeadIn = sample();
        withLeadIn.mp3LeadInRead = true;
        withLeadIn.mp3LeadIn = lameLeadIn();
        FileMetadata withNone = sample();
        withNone.mp3LeadInRead = true;

        MetadataCache cache(seabass::pathToUtf8(root));
        cache.store(audio, withLeadIn);
        cache.store(other, withNone);
        assert(cache.save());

        MetadataCache reloaded(seabass::pathToUtf8(root));
        auto got = reloaded.lookup(audio);
        assert(got && got->mp3LeadInRead && got->mp3LeadIn);
        assert(sameLeadIn(*got->mp3LeadIn, lameLeadIn()));
        auto none = reloaded.lookup(other);
        assert(none && none->mp3LeadInRead && !none->mp3LeadIn);

        writeFile(root / "Seabass" / "caches" / "metadata.jsonl",
                  "{\"duration\":\"120.000000\",\"estimated\":\"0\",\"mtime\":\"" + currentMtimeSeconds(audio)
                      + "\",\"path\":\"Contents/a/track.mp3\",\"size\":\"" + currentSizeBytes(audio) + "\"}\n"
                      + "{\"duration\":\"120.000000\",\"mp3leadin\":\"9 garbage\",\"mtime\":\"" + currentMtimeSeconds(other)
                      + "\",\"path\":\"Contents/a/other.mp3\",\"size\":\"" + currentSizeBytes(other) + "\"}\n");
        MetadataCache old(seabass::pathToUtf8(root));
        auto before = old.lookup(audio);
        assert(before && !before->mp3LeadInRead && !before->mp3LeadIn);
        auto unknown = old.lookup(other);
        assert(unknown && !unknown->mp3LeadInRead);
        std::cout << "case 6 (lead-in round-trips; an entry without one is not looked) OK\n";
    }

    // Case 7: lookupByPathOnly takes an entry without the stat, so it
    // still answers for a file that changed; lookup does not.
    {
        fs::remove(root / "Seabass" / "caches" / "metadata.jsonl");
        const std::string changing = writeFile(root / "Contents" / "b" / "changing.mp3", "first");
        MetadataCache cache(seabass::pathToUtf8(root));
        cache.store(changing, sample());
        assert(cache.save());
        writeFile(root / "Contents" / "b" / "changing.mp3", "second, and longer");
        MetadataCache reloaded(seabass::pathToUtf8(root));
        assert(!reloaded.lookup(changing).has_value());
        assert(reloaded.lookupByPathOnly(changing).has_value());
        assert(!reloaded.lookupByPathOnly(seabass::pathToUtf8(root / "nowhere.mp3")).has_value());
        std::cout << "case 7 (lookupByPathOnly skips the stat) OK\n";
    }

    // Case 8: CachedSampleRates::leadInOf probes once and caches; an entry
    // without a lead-in is probed again; a probe with nothing to say (no
    // TagLib) falls back to reading the file's start directly.
    {
        fs::remove(root / "Seabass" / "caches" / "metadata.jsonl");
        const fs::path mp3 = root / "Contents" / "c" / "lame.mp3";
        fs::create_directories(mp3.parent_path());
        fs::copy_file(seabass::pathFromUtf8(fixtures) / "lame-cbr-44100.mp3", mp3,
                      fs::copy_options::overwrite_existing);
        const std::string file = seabass::pathToUtf8(mp3);

        CountingProbe probe;
        FileMetadata probed = sample();
        probed.mp3LeadInRead = true;
        probed.mp3LeadIn = lameLeadIn();
        probed.mp3LeadIn->encoderDelay = 1000;  // not the file's: proves the probe's answer is the one used
        probe.answer = probed;
        {
            CachedSampleRates rates(seabass::pathToUtf8(root), probe);
            auto first = rates.leadInOf(file);
            assert(first && first->encoderDelay == 1000 && probe.calls == 1);
            auto second = rates.leadInOf(file);
            assert(second && second->encoderDelay == 1000 && probe.calls == 1);
            assert(rates.save());
        }
        {
            // A cache entry the probe stored without looking at the lead-in.
            fs::remove(root / "Seabass" / "caches" / "metadata.jsonl");
            CountingProbe old;
            old.answer = sample();
            CachedSampleRates rates(seabass::pathToUtf8(root), old);
            assert(rates.rateOf(file).has_value() && old.calls == 1);
            // No lead-in from the probe: read from the file itself.
            auto direct = rates.leadInOf(file);
            assert(old.calls == 2);
            assert(direct && direct->tag == Mp3LeadIn::Tag::Lame && direct->encoderDelay == 576);
            // And by path, without any probe at all.
            CountingProbe none;
            CachedSampleRates byPath(seabass::pathToUtf8(root), none);
            auto taken = byPath.leadInByPathOf(file);
            assert(taken && taken->encoderDelay == 576 && none.calls == 0);
        }
        std::cout << "case 8 (CachedSampleRates lead-ins: probe once, fall back to the file) OK\n";
    }

    // Case 9: a probe with nothing to say (a build without TagLib, or a
    // file TagLib finds no length in). The lead-in read from the file's
    // start is cached all the same, as an entry with no duration, so the
    // next Cues pass does not read the file again. Such an entry is no
    // answer to a question about the file's tags or length: lookup()
    // misses, and rateOf() probes. Stored over an entry the probe made
    // earlier, the lead-in joins it and the length stays.
    {
        fs::remove(root / "Seabass" / "caches" / "metadata.jsonl");
        const fs::path mp3 = root / "Contents" / "d" / "lame.mp3";
        fs::create_directories(mp3.parent_path());
        fs::copy_file(seabass::pathFromUtf8(fixtures) / "lame-cbr-44100.mp3", mp3,
                      fs::copy_options::overwrite_existing);
        const std::string file = seabass::pathToUtf8(mp3);
        {
            seabass::application::NullTrackMetadataProbe nothing;
            CachedSampleRates rates(seabass::pathToUtf8(root), nothing);
            auto first = rates.leadInOf(file);
            assert(first && first->encoderDelay == 576 && rates.probes() == 1);
            auto second = rates.leadInOf(file);
            assert(second && second->encoderDelay == 576);
            assert(rates.probes() == 1 && "the second ask is answered from the cache, not the file");
            assert(rates.save());
        }
        {
            MetadataCache reloaded(seabass::pathToUtf8(root));
            assert(!reloaded.lookup(file).has_value() && "a lead-in alone is no metadata");
            assert(!reloaded.lookupByPathOnly(file).has_value());
            CountingProbe none;
            CachedSampleRates rates(seabass::pathToUtf8(root), none);
            auto again = rates.leadInOf(file);
            assert(again && again->encoderDelay == 576 && none.calls == 0 && "survives a save");
            auto taken = rates.leadInByPathOf(file);
            assert(taken && taken->encoderDelay == 576 && none.calls == 0);
        }
        {
            fs::remove(root / "Seabass" / "caches" / "metadata.jsonl");
            CountingProbe old;
            old.answer = sample();
            CachedSampleRates rates(seabass::pathToUtf8(root), old);
            assert(rates.rateOf(file).has_value() && old.calls == 1);
            assert(rates.leadInOf(file).has_value() && old.calls == 2);
            assert(rates.leadInOf(file).has_value() && old.calls == 2 && "cached with the probe's entry");
            assert(rates.rateOf(file) == 44100.0 && old.calls == 2 && "and the length and rate stay");
            assert(rates.save());
            MetadataCache reloaded(seabass::pathToUtf8(root));
            const auto entry = reloaded.lookup(file);
            assert(entry && entry->durationSeconds == 266.376 && entry->mp3LeadInRead && entry->mp3LeadIn);
        }
        std::cout << "case 9 (a lead-in read without the probe is cached on its own) OK\n";
    }

    // Case 10: the lead-in token carries the version of the parser that
    // read it (#50). An entry the parser of an earlier build wrote may
    // say what that parser got wrong, so it reads as not looked and the
    // file is read again; one this build wrote reads back.
    {
        fs::remove(root / "Seabass" / "caches" / "metadata.jsonl");
        writeFile(root / "Seabass" / "caches" / "metadata.jsonl",
                  "{\"duration\":\"120.000000\",\"estimated\":\"0\",\"mp3leadin\":\"1 1 L 1 576 1404 1 0 44100 1152\","
                  "\"mtime\":\"" + currentMtimeSeconds(audio)
                      + "\",\"path\":\"Contents/a/track.mp3\",\"size\":\"" + currentSizeBytes(audio) + "\"}\n");
        MetadataCache old(seabass::pathToUtf8(root));
        auto stale = old.lookup(audio);
        assert(stale && !stale->mp3LeadInRead && !stale->mp3LeadIn && "a version 1 token is not this parser's");
        assert(!old.lookupLeadIn(audio).has_value() || !old.lookupLeadIn(audio)->mp3LeadInRead);

        FileMetadata withLeadIn = sample();
        withLeadIn.mp3LeadInRead = true;
        withLeadIn.mp3LeadIn = lameLeadIn();
        old.store(audio, withLeadIn);
        assert(old.save());
        std::ifstream written(root / "Seabass" / "caches" / "metadata.jsonl", std::ios::binary);
        const std::string line((std::istreambuf_iterator<char>(written)), std::istreambuf_iterator<char>());
        const std::string token =
            "\"mp3leadin\":\"" + std::to_string(seabass::infrastructure::audio::Mp3LeadInParserVersion) + " ";
        assert(line.find(token) != std::string::npos && "written with this parser's version");
        MetadataCache reloaded(seabass::pathToUtf8(root));
        auto fresh = reloaded.lookup(audio);
        assert(fresh && fresh->mp3LeadInRead && fresh->mp3LeadIn && sameLeadIn(*fresh->mp3LeadIn, lameLeadIn()));
        std::cout << "case 10 (a lead-in from another parser version is read again) OK\n";
    }

    // Case 11: a lead-in whose numbers no MP3 can have reads as not
    // looked (a hand-edited or damaged line): a delay or padding outside
    // the 12-bit field, a rate that is not one of the nine MPEG rates, a
    // frame that is neither 576 nor 1152 samples. The same line with
    // sound numbers reads back, so the rejections are the numbers.
    {
        const std::string v = std::to_string(seabass::infrastructure::audio::Mp3LeadInParserVersion);
        auto read = [&](const std::string &fields) {
            writeFile(root / "Seabass" / "caches" / "metadata.jsonl",
                      "{\"duration\":\"120.000000\",\"estimated\":\"0\",\"mp3leadin\":\"" + v + " " + fields
                          + "\",\"mtime\":\"" + currentMtimeSeconds(audio) + "\",\"path\":\"Contents/a/track.mp3\","
                          "\"size\":\"" + currentSizeBytes(audio) + "\"}\n");
            MetadataCache cache(seabass::pathToUtf8(root));
            auto got = cache.lookup(audio);
            assert(got.has_value());
            return got->mp3LeadInRead;
        };
        assert(read("1 L 1 576 1404 1 0 44100 1152 1 1"));
        assert(read("1 L 1 0 4095 1 0 8000 576 1 1"));
        assert(!read("1 L 1 4096 1404 1 0 44100 1152 1 1") && "delay beyond 12 bits");
        assert(!read("1 L 1 -1 1404 1 0 44100 1152 1 1") && "negative delay");
        assert(!read("1 L 1 576 4096 1 0 44100 1152 1 1") && "padding beyond 12 bits");
        assert(!read("1 L 1 576 -5 1 0 44100 1152 1 1") && "negative padding");
        assert(!read("1 L 1 576 1404 1 0 44000 1152 1 1") && "not an MPEG rate");
        assert(!read("1 L 1 576 1404 1 0 0 1152 1 1") && "no rate");
        assert(!read("1 L 1 576 1404 1 0 96000 1152 1 1") && "not an MPEG rate");
        assert(!read("1 L 1 576 1404 1 0 44100 1024 1 1") && "not a Layer III frame");
        assert(!read("1 L 1 576 1404 1 0 44100 0 1 1") && "no frame length");
        // Where the tag frame sits, whether it counts, and an "L3.99"
        // tag round-trip too.
        fs::remove(root / "Seabass" / "caches" / "metadata.jsonl");
        FileMetadata moved = sample();
        moved.mp3LeadInRead = true;
        moved.mp3LeadIn = lameLeadIn();
        moved.mp3LeadIn->tagFrameFirst = false;
        moved.mp3LeadIn->tagFrameHasCounts = false;
        moved.mp3LeadIn->tag = Mp3LeadIn::Tag::LameL3;
        {
            MetadataCache cache(seabass::pathToUtf8(root));
            cache.store(audio, moved);
            assert(cache.save());
        }
        MetadataCache reloaded(seabass::pathToUtf8(root));
        const auto back = reloaded.lookup(audio);
        assert(back && back->mp3LeadIn && sameLeadIn(*back->mp3LeadIn, *moved.mp3LeadIn));
        std::cout << "case 11 (a lead-in with impossible numbers is read again) OK\n";
    }

    // Case 12: a stick root not in normal form (#90). The readers' paths
    // are normalized and relativeKey() compares by prefix, so a cache built
    // on "/media//x/STICK" or "STICK/." stored nothing and found nothing.
    {
        const fs::path root12 = root / "case12";
        const std::string track = writeFile(root12 / "Contents" / "track.mp3", "case 12");
        const std::string base = seabass::pathToUtf8(root);
        for (const std::string &spelling : {base + "//case12", base + "/./case12", base + "/case12/.", base + "/case12//"}) {
            fs::remove_all(root12 / "Seabass");
            {
                MetadataCache cache(spelling);
                cache.store(track, sample());
                if (!cache.lookup(track)) {
                    std::cerr << "FAIL: a cache on \"" << spelling << "\" does not find what it stored\n";
                    return 1;
                }
                assert(cache.save());
            }
            MetadataCache clean(seabass::pathToUtf8(root12));
            if (!clean.lookup(track)) {
                std::cerr << "FAIL: a cache saved on \"" << spelling << "\" is not the clean root's\n";
                return 1;
            }
        }
        std::cout << "case 12 (a stick root not in normal form still finds its entries) OK\n";
    }

    // Case 13: a stick at the root of a drive keeps its cache on that
    // drive's root. The trailing separator used to be stripped before the
    // cache path was built: "D:\" became "D:", and "D:" / "Seabass" is
    // drive-RELATIVE on Windows ("D:Seabass\...", wherever the process's
    // current directory on D: is); "/" became "", and the cache went to
    // the working directory. Both spellings are a root with nothing after
    // it, so "/" shows the fault on every platform: a cache planted under
    // the working directory must not be the one a cache on "/" reads.
    {
        const fs::path planted = root / "case13-root";
        const fs::path work = root / "case13-cwd";
        const std::string track = writeFile(planted / "Contents" / "track.mp3", "case 13");
        {
            MetadataCache cache(seabass::pathToUtf8(planted));
            cache.store(track, sample());
            assert(cache.save());
        }
        fs::create_directories(work);
        fs::copy(planted / "Seabass", work / "Seabass", fs::copy_options::recursive);
        const fs::path before = fs::current_path();
        fs::current_path(work);
        const size_t read = MetadataCache("/").size();
        fs::current_path(before);
        if (read != 0) {
            std::cerr << "FAIL: a cache on \"/\" read " << read << " entries from the working directory's Seabass/caches/metadata.jsonl\n";
            return 1;
        }
        std::cout << "case 13 (a stick at a drive root keeps its cache on that root) OK\n";
    }

    // Case 14: the mtime written into the cache file is the Unix second
    // on every platform (#277). The file clock's raw count starts in
    // 2174 with libstdc++ (on Linux as well as MinGW), 1601 with MSVC and
    // 1970 only with libc++ on macOS, so a stick's caches never matched
    // across systems; and a time before 1970 must floor to its own
    // second, where truncating rounds it up to the wrong one. Both are
    // forced here through the real write and read: files set with
    // infrastructure::setLastWriteTime to a known second plus half a
    // second, one of them before 1970 (fs::last_write_time sets whole
    // seconds under MinGW), must each write that second into the file,
    // and a reload must hit on them.
    {
        using namespace std::chrono;
        const fs::path root14 = root / "case14";
        const std::string modern = writeFile(root14 / "Contents" / "modern.mp3", "modern");
        const std::string old = writeFile(root14 / "Contents" / "old.mp3", "old");
        seabass::infrastructure::setLastWriteTime(
            seabass::pathFromUtf8(modern),
            seabass::infrastructure::toFileClock(sys_seconds{seconds{1700000000}} + milliseconds{500}));
        const bool before1970 = !seabass::testing::diskStartsIn1980(root14);
        if (before1970) {
            seabass::infrastructure::setLastWriteTime(
                seabass::pathFromUtf8(old),
                seabass::infrastructure::toFileClock(sys_seconds{seconds{-1}} + milliseconds{500}));
        } else {
            std::cout << "case 14: a time before 1970 NOT CHECKED here: this disk holds none before 1980\n";
        }
        {
            MetadataCache cache(seabass::pathToUtf8(root14));
            cache.store(modern, sample());
            FileMetadata oldMetadata = sample();
            oldMetadata.durationSeconds = 202.0;
            cache.store(old, oldMetadata);
            assert(cache.save());
        }
        std::map<std::string, long long> written;
        std::ifstream in(root14 / "Seabass" / "caches" / "metadata.jsonl", std::ios::binary);
        std::string line;
        while (std::getline(in, line)) {
            auto fields = seabass::infrastructure::local::parseFlatObject(line);
            assert(fields);
            written[(*fields)["path"]] = std::stoll((*fields)["mtime"]);
        }
        assert(written["Contents/modern.mp3"] == 1700000000);
        assert(!before1970 || written["Contents/old.mp3"] == -1);
        MetadataCache reloaded(seabass::pathToUtf8(root14));
        assert(reloaded.lookup(modern).has_value());
        assert(reloaded.lookup(old).has_value() && reloaded.lookup(old)->durationSeconds == 202.0);
        std::cout << "case 14 (a known mtime, fractional and before 1970, is written as the Unix second) OK\n";
    }

    // Case 15 (#402): while a backup or a restore has the stick, save()
    // writes nothing there and stays dirty; after it, the save writes.
    // CachedSampleRates saves through this cache, so it is covered too.
    {
        const fs::path root15 = root / "case15";
        const std::string first = writeFile(root15 / "Contents" / "first.mp3", "first");
        const std::string second = writeFile(root15 / "Contents" / "second.mp3", "second");
        const fs::path file = root15 / "Seabass" / "caches" / "metadata.jsonl";
        const auto bytesOf = [](const fs::path &p) {
            std::ifstream in(p, std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        };
        MetadataCache cache(seabass::pathToUtf8(root15));
        cache.store(first, sample());
        assert(cache.save());
        const std::string before = bytesOf(file);
        assert(!before.empty());
        {
            const auto job = seabass::infrastructure::holdStickForJob(root15, "restore");
            cache.store(second, sample());
            assert(cache.save() && "a held stick is no failure: the save comes later");
            assert(bytesOf(file) == before && "nothing written while the restore has the stick");
            assert(cache.dirty());
        }
        assert(cache.save());
        assert(!cache.dirty());
        MetadataCache reloaded(seabass::pathToUtf8(root15));
        assert(reloaded.lookup(second).has_value());
        std::cout << "case 15 (no save to a stick a restore has; written once it is over) OK\n";
    }

    // Case 16 (#612): a file with an accent in its name is looked at under
    // that name. In a program whose ANSI code page is not UTF-8 it was
    // never found, so it was read again on every scan.
    {
        const fs::path root16 = root / "case16";
        const std::string accented =
            writeFile(root16 / seabass::pathFromUtf8("Contents/Bj\xc3\xb6" "rk.mp3"), "accented");
        MetadataCache cache(seabass::pathToUtf8(root16));
        cache.store(accented, sample());
        assert(cache.lookup(accented).has_value());
        assert(cache.save());
        MetadataCache reloaded(seabass::pathToUtf8(root16));
        assert(reloaded.lookup(accented).has_value());

        // An entry another machine wrote under this name is found too.
        {
            std::ofstream out(root16 / "Seabass" / "caches" / "metadata.jsonl", std::ios::binary | std::ios::trunc);
            out << "{\"path\":\"Contents/Bj\xc3\xb6" "rk.mp3\",\"size\":\"" << currentSizeBytes(accented)
                << "\",\"mtime\":\"" << currentMtimeSeconds(accented) << "\",\"duration\":\"100.000000\"}\n";
        }
        MetadataCache fromElsewhere(seabass::pathToUtf8(root16));
        assert(fromElsewhere.lookup(accented).has_value());
        std::cout << "case 16 (a file with an accent in its name is found again) OK\n";
    }

    // Case 17: a file with no playing length is searched for one once. The
    // rate, the lead-in and the length share that one search, the next pass
    // makes none, and nothing takes the entry for a length of 0.
    {
        using namespace std::chrono_literals;
        const fs::path root17 = root / "case17";
        const std::string stick = seabass::pathToUtf8(root17);
        const std::string file = writeFile(root17 / "Contents" / "damaged.mp3", std::string(4000, '\0'));
        setBack(file, 1h);
        CountingProbe probe;
        probe.saysNoLength = true;
        {
            CachedSampleRates rates(stick, probe);
            assert(!rates.rateOf(file) && !rates.leadInOf(file) && !rates.lengthOf(file));
            assert(probe.calls == 1 && "one search for all three");
            assert(rates.save());
        }
        {
            MetadataCache cache(stick);
            assert(cache.knownNoLength(file, "Test 1.0"));
            assert(!cache.lookup(file) && !cache.lookupByPathOnly(file) && "no length is not a length of 0");
            const auto leadIn = cache.lookupLeadIn(file);
            assert(leadIn && !leadIn->mp3LeadInRead && "nor is it kept that it has no lead-in");
            CachedSampleRates rates(stick, probe);
            assert(!rates.rateOf(file) && !rates.leadInOf(file) && !rates.lengthOf(file));
            assert(probe.calls == 1 && "the next pass asks nothing");
        }
        // The same size at another time: another file, asked again.
        setBack(file, 1h);
        {
            assert(!MetadataCache(stick).knownNoLength(file, "Test 1.0"));
            CountingProbe mended;
            mended.answer = sample();
            CachedSampleRates rates(stick, mended);
            assert(rates.lengthOf(file) == 266.376 && mended.calls == 1);
            assert(rates.rateOf(file) == 44100.0 && mended.calls == 2 && "the entry takes the new answer");
            assert(rates.lengthOf(file) == 266.376 && mended.calls == 2 && "and the length comes from it");
            assert(rates.save());
        }
        assert(!MetadataCache(stick).knownNoLength(file, "Test 1.0") && MetadataCache(stick).lookup(file));

        // A read that failed is no answer: asked again every time.
        const std::string unread = writeFile(root17 / "Contents" / "unread.mp3", "unread");
        setBack(unread, 1h);
        CountingProbe failing;
        CachedSampleRates rates(stick, failing);
        assert(!rates.lengthOf(unread) && !rates.lengthOf(unread) && failing.calls == 2);
        // Nor is it kept of a file written just now, or changed meanwhile.
        const std::string fresh = writeFile(root17 / "Contents" / "fresh.mp3", "fresh");
        MetadataCache cache(stick);
        cache.storeNoLength(fresh, "Test 1.0", MetadataCache::statOf(fresh));
        assert(!cache.knownNoLength(fresh, "Test 1.0"));
        const auto before = MetadataCache::statOf(unread);
        setBack(unread, 1h);
        cache.storeNoLength(unread, "Test 1.0", before);
        assert(!cache.knownNoLength(unread, "Test 1.0") && !cache.dirty());
        // A length the unchanged file once gave stays.
        cache.storeNoLength(file, "Test 1.0", MetadataCache::statOf(file));
        assert(!cache.knownNoLength(file, "Test 1.0") && cache.lookup(file));
        std::cout << "case 17 (a file without a length is searched once, and again when it changed) OK\n";
    }

    // Case 18: "no length" is taken only of the bytes it was said of, at the
    // same size and time too, and only by what said it. A whole song is
    // often copied over a damaged one with its time kept.
    {
        using namespace std::chrono_literals;
        const fs::path root18 = root / "case18";
        const std::string stick = seabass::pathToUtf8(root18);
        for (const std::size_t size : {std::size_t{0}, std::size_t{9000}, std::size_t{50000}}) {
            const std::string damaged(size, '\0');
            const std::string file = writeFile(root18 / "Contents" / ("s" + std::to_string(size) + ".mp3"), damaged);
            setBack(file, 1h);
            const auto time = fs::last_write_time(seabass::pathFromUtf8(file));
            {
                MetadataCache cache(stick);
                cache.storeNoLength(file, "Test 1.0", MetadataCache::statOf(file));
                assert(cache.save());
            }
            const MetadataCache cache(stick);
            assert(cache.knownNoLength(file, "Test 1.0"));
            assert(!cache.knownNoLength(file, "Test 1.01") && !cache.knownNoLength(file, "Test 1") && !cache.knownNoLength(file, ""));
            const std::vector<std::size_t> places =
                size == 0 ? std::vector<std::size_t>{} : std::vector<std::size_t>{0, size / 2, size - 1};
            for (const std::size_t at : places) {
                std::string other = damaged;
                other[at] = 'x';
                writeFile(seabass::pathFromUtf8(file), other);
                fs::last_write_time(seabass::pathFromUtf8(file), time);
                assert(!cache.knownNoLength(file, "Test 1.0") && "other bytes at the same size and time");
            }
        }
        std::cout << "case 18 (no length goes by the bytes, and by what looked for it) OK\n";
    }

    // Case 19: a cached "no lead-in" is not believed. The song was damaged
    // when it was read and is whole now, at the same size and time.
    {
        const fs::path root19 = root / "case19";
        const std::string stick = seabass::pathToUtf8(root19);
        const fs::path mp3 = root19 / "Contents" / "lame.mp3";
        fs::create_directories(mp3.parent_path());
        fs::copy_file(seabass::pathFromUtf8(fixtures) / "lame-cbr-44100.mp3", mp3);
        const std::string file = seabass::pathToUtf8(mp3);
        {
            FileMetadata damaged = sample();
            damaged.mp3LeadInRead = true;
            MetadataCache cache(stick);
            cache.store(file, damaged);
            assert(cache.save());
        }
        CountingProbe none;
        {
            CachedSampleRates rates(stick, none);
            const auto byPath = rates.leadInByPathOf(file);
            assert(byPath && byPath->encoderDelay == 576);
            const auto now = rates.leadInOf(file);
            assert(now && now->encoderDelay == 576 && none.calls == 0 && "from its start, without the probe");
            assert(rates.save());
        }
        const auto entry = MetadataCache(stick).lookup(file);
        assert(entry && entry->mp3LeadIn && entry->durationSeconds == 266.376 && "kept with the rest");
        std::cout << "case 19 (a cached \"no lead-in\" is read again) OK\n";
    }

    // Case 20: only an MP3 is remembered as having no length. An M4A with
    // its index at the end, damaged where the index begins: the start, the
    // middle and the end are those of the whole song.
    {
        using namespace std::chrono_literals;
        const fs::path root20 = root / "case20";
        const std::string stick = seabass::pathToUtf8(root20);
        std::string whole(100000, 'a');
        whole.replace(80000, 20000, std::string(20000, 'i'));
        std::string damaged = whole;
        damaged.replace(80000, 1000, std::string(1000, '\0'));
        const std::string file = writeFile(root20 / "Contents" / "song.m4a", damaged);
        setBack(file, 1h);
        const auto time = fs::last_write_time(seabass::pathFromUtf8(file));
        CountingProbe probe;
        probe.saysNoLength = true;
        {
            CachedSampleRates rates(stick, probe);
            assert(!rates.lengthOf(file) && probe.calls == 1);
            assert(!rates.lengthOf(file) && probe.calls == 2 && "asked again each time");
            assert(rates.save());
        }
        writeFile(seabass::pathFromUtf8(file), whole);
        fs::last_write_time(seabass::pathFromUtf8(file), time);
        probe.answer = sample();
        CachedSampleRates rates(stick, probe);
        assert(rates.lengthOf(file) == 266.376 && probe.calls == 3 && "the whole song has its length");
        std::cout << "case 20 (no length is remembered of an MP3 only) OK\n";
    }

    fs::remove_all(root);
    std::cout << "all metadata_cache_test cases passed\n";
    return 0;
}
