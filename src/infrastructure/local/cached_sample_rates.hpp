// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

#include "application/ports/track_metadata_probe.hpp"
#include "domain/mp3_lead_in.hpp"
#include "infrastructure/audio/mp3_lead_in_reader.hpp"
#include "infrastructure/audio/playback_timeline.hpp"
#ifdef SEABASS_HAVE_TAGLIB
#include "infrastructure/audio/exact_sample_count.hpp"
#endif
#include "infrastructure/local/metadata_cache.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure::local
{

// The sample rate of an audio file on a stick, as
// LibdjinteropEngineReader asks for it for a row that has cues and
// records no rate: from the stick's MetadataCache when it holds the file
// at its current size and mtime with a rate, otherwise from the probe,
// once, with the answer stored in the cache. save() writes the cache
// back; a caller calls it at the end of its pass, also when the pass
// ends early, since what was probed stays true.
//
// A file the probe finds no length in (a damaged or cut-off song) is
// searched to its end for one, so that is remembered too, and the probe is
// not asked about it again until the file changes.
//
// The cache is loaded on the first question, so a pass that asks nothing
// does not read it. An entry with no rate (a missing "samplerate" field
// reads as 0) is probed again rather than trusted.
//
// One thread per object: MetadataCache is not synchronised. A pass makes
// its own and drops it at the end.
class CachedSampleRates
{
public:
    CachedSampleRates(std::string stickRoot, application::TrackMetadataProbe &probe)
        : m_stickRoot(std::move(stickRoot)), m_probe(probe)
    {
    }

    std::optional<double> rateOf(const std::string &absoluteFilePath)
    {
        const std::optional<double> rate = uncheckedRateOf(absoluteFilePath);
#ifdef SEABASS_HAVE_TAGLIB
        // An M4A states its rate twice, and one place cannot hold more than
        // 65535 Hz (96 kHz reads as 30464 there, or 0). So the rate its row
        // gets with an analysis is taken, and none when TagLib read another
        // that is not that one cut off (#433).
        const std::filesystem::path path = pathFromUtf8(absoluteFilePath);
        std::string extension = pathToUtf8(path.extension());
        std::transform(extension.begin(), extension.end(), extension.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        std::error_code ec;
        if ((extension == ".m4a" || extension == ".mp4") && std::filesystem::exists(path, ec)) {
            const auto exact = audio::readExactSampleCount(absoluteFilePath);
            if (!exact || (rate && *rate != exact->sampleRateHz && *rate != std::fmod(exact->sampleRateHz, 65536.0))) {
                return std::nullopt;
            }
            return exact->sampleRateHz;
        }
#endif
        return rate;
    }

    // The playing length in seconds, from what the questions above and
    // below had cached for the unchanged file, or from the probe. A length
    // is not stored here: the caller has DurationCache for it. That there
    // is none is, and is no answer here either.
    std::optional<double> lengthOf(const std::string &absoluteFilePath)
    {
        loadCache();
        if (const auto cached = m_cache->lookup(absoluteFilePath)) {
            return cached->durationSeconds;
        }
        const auto read = ask(absoluteFilePath);
        return read && read->durationSeconds > 0.0 ? std::optional<double>(read->durationSeconds) : std::nullopt;
    }

    // rateOf(), then the start of the file itself, as the Engine cue writer
    // asks: what a reader whose cues are written back asks with, so both
    // take one rate (#433).
    std::optional<double> rateOrStartOf(const std::string &absoluteFilePath)
    {
        if (const auto rate = rateOf(absoluteFilePath)) {
            return rate;
        }
        const auto start = audio::sampleRateOfTrack(absoluteFilePath);
        return start ? std::optional<double>(*start) : std::nullopt;
    }

    // The lead-in of an MP3 (#50), the same way: from the cache when it
    // holds the unchanged file with its lead-in read, otherwise from the
    // probe, which reads it with the rest and has it cached. When the
    // probe gives no lead-in (no TagLib in this build, or no playing
    // length TagLib could find) the file's start is read directly, the
    // way the Engine cue writer reads it, so a cue read through here and
    // written back lands where it was; that answer is cached too, with
    // whatever the probe or the cache already held for the file, or on
    // its own (MetadataCache: an entry with a lead-in and no length), so
    // the next pass does not read the file again. A read that finds no
    // lead-in is not cached, as it may be a read that failed, except for a
    // file known to have no length, where the two are told apart.
    //
    // Nor is a cached "none" believed: the file's start is read once more,
    // at most 16 KB. It may have been damaged when it was read and be whole
    // now, at the same size and time (copied onto the stick again by a
    // program that keeps the time), and without its lead-in the cues of a
    // whole MP3 are read and written beside their place.
    std::optional<domain::Mp3LeadIn> leadInOf(const std::string &absoluteFilePath)
    {
        loadCache();
        const auto cached = m_cache->lookupLeadIn(absoluteFilePath);
        if (cached && cached->mp3LeadIn) {
            return cached->mp3LeadIn;
        }
        std::optional<application::FileMetadata> read;
        if (!cached || !cached->mp3LeadInRead) {
            read = ask(absoluteFilePath);
            if (read && read->mp3LeadInRead) {
                m_cache->store(absoluteFilePath, *read);
                return read->mp3LeadIn;
            }
        }
        audio::Mp3LeadInLook start;
        if (!read && m_cache->knownNoLength(absoluteFilePath)) {
            start = audio::lookForMp3LeadIn(absoluteFilePath);
        } else {
            start.leadIn = audio::leadInOfTrack(absoluteFilePath);
            start.looked = start.leadIn.has_value();
        }
        if (start.looked) {
            application::FileMetadata entry;
            if (read && read->durationSeconds > 0.0) {
                entry = *read;
            } else if (const auto known = m_cache->lookup(absoluteFilePath)) {
                entry = *known;
            }
            entry.mp3LeadInRead = true;
            entry.mp3LeadIn = start.leadIn;
            m_cache->store(absoluteFilePath, entry);
        }
        return start.leadIn;
    }

    // The same for a pass that must not stat every file: the cached
    // lead-in taken by path, unchecked, or the file's start read directly
    // when the cache has none. No probe and nothing stored; a later
    // leadInOf() pass checks what was taken here.
    std::optional<domain::Mp3LeadIn> leadInByPathOf(const std::string &absoluteFilePath)
    {
        loadCache();
        if (const auto cached = m_cache->lookupLeadIn(absoluteFilePath, false); cached && cached->mp3LeadIn) {
            return cached->mp3LeadIn;
        }
        return audio::leadInOfTrack(absoluteFilePath);
    }

    // False when the cache could not be written (a read-only or full
    // stick): that costs a probe next time, never the pass.
    bool save() { return !m_cache || m_cache->save(); }

    // Files handed to the probe so far.
    std::size_t probes() const { return m_probes; }

private:
    // The probe's answer, without the probe for a file known to have no
    // length. Only with the cache loaded.
    std::optional<application::FileMetadata> ask(const std::string &absoluteFilePath)
    {
        if (m_cache->knownNoLength(absoluteFilePath)) {
            return std::nullopt;
        }
        ++m_probes;
        const MetadataCache::FileStat before = MetadataCache::statOf(absoluteFilePath);
        application::MetadataLook found = m_probe.look(absoluteFilePath);
        if (found.noLength) {
            m_cache->storeNoLength(absoluteFilePath, before);
        }
        return std::move(found.metadata);
    }

    std::optional<double> uncheckedRateOf(const std::string &absoluteFilePath)
    {
        loadCache();
        if (const auto cached = m_cache->lookup(absoluteFilePath); cached && cached->sampleRate > 0) {
            return static_cast<double>(cached->sampleRate);
        }
        const auto read = ask(absoluteFilePath);
        if (!read) {
            return std::nullopt;
        }
        m_cache->store(absoluteFilePath, *read);
        if (read->sampleRate <= 0) {
            return std::nullopt;
        }
        return static_cast<double>(read->sampleRate);
    }

    void loadCache()
    {
        if (!m_cache) {
            m_cache.emplace(m_stickRoot);
        }
    }

    std::string m_stickRoot;
    application::TrackMetadataProbe &m_probe;
    std::optional<MetadataCache> m_cache;
    std::size_t m_probes = 0;
};

}  // namespace seabass::infrastructure::local
