// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Every read Seabass makes of an audio file through TagLib opens it for
// reading only (ReadOnlyTagLibStream). Handed a name, TagLib opens a file
// for writing too, and on a USB stick mounted with `flush` each close of
// such a file waits for the stick: 104 ms a file, measured on a real one,
// against 0.1 ms read-only.
//
// Told by inotify, which says how each file it watches was closed:
// IN_CLOSE_WRITE for a file that had been opened for writing, written to
// or not, IN_CLOSE_NOWRITE for one opened read-only. No permissions are
// taken away to force it (a test run as root would read straight past
// them), so a writable open shows up as what it is. Linux only, for
// inotify; the streams are the same everywhere.

#include <linux/limits.h>
#include <sys/inotify.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#include "infrastructure/audio/embedded_artwork.hpp"
#include "infrastructure/audio/exact_sample_count.hpp"
#include "infrastructure/audio/taglib_metadata_probe.hpp"
#include "infrastructure/audio/taglib_tag_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;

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

struct Closes
{
    int written = 0;  // closed after an open for writing
    int readOnly = 0;
};

// The closes inotify has queued, per file name, emptying the queue.
std::map<std::string, Closes> drain(int fd)
{
    std::map<std::string, Closes> out;
    alignas(inotify_event) char buffer[64 * (sizeof(inotify_event) + NAME_MAX + 1)];
    for (;;) {
        const ssize_t n = ::read(fd, buffer, sizeof buffer);
        if (n <= 0) {
            break;  // EAGAIN: nothing more queued
        }
        for (ssize_t at = 0; at < n;) {
            const auto *event = reinterpret_cast<const inotify_event *>(buffer + at);
            const std::string name = event->len > 0 ? std::string(event->name) : std::string();
            if ((event->mask & IN_CLOSE_WRITE) != 0) {
                ++out[name].written;
            }
            if ((event->mask & IN_CLOSE_NOWRITE) != 0) {
                ++out[name].readOnly;
            }
            at += static_cast<ssize_t>(sizeof(inotify_event) + event->len);
        }
    }
    return out;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: taglib_read_only_test <tests/fixtures>\n";
        return 2;
    }
    const fs::path fixtures = argv[1];
    const fs::path dir = testing::scratchRoot() / "taglib_read_only_test";
    fs::remove_all(dir);
    fs::create_directories(dir);

    // One of each container a reader below takes apart on its own.
    const std::vector<std::pair<std::string, fs::path>> sources = {
        {"track.mp3", fixtures / "beat-click/beats-D-lame-44100.mp3"},
        {"track.flac", fixtures / "alignment/c-eq-1300.flac"},
        {"track.wav", fixtures / "alignment/a-ref.wav"},
        {"track.aiff", fixtures / "testshark_t73/stick/Contents/UnknownArtist/UnknownAlbum/T73-N2-click-48k-125bpm.aiff"},
        {"track.m4a", fixtures / "alignment/d-intro675.m4a"},
    };
    for (const auto &[name, source] : sources) {
        std::error_code ec;
        fs::copy_file(source, dir / name, ec);
        check(!ec, "copy the fixture " + pathToUtf8(source) + ": " + ec.message());
    }

    const int fd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    check(fd >= 0, "inotify_init1");
    if (fd < 0) {
        return 1;
    }
    check(::inotify_add_watch(fd, dir.c_str(), IN_CLOSE_WRITE | IN_CLOSE_NOWRITE) >= 0, "watch the scratch folder");
    drain(fd);  // the copies' own closes

    infrastructure::audio::TagLibMetadataProbe probe;
    infrastructure::audio::TagLibTagReader tags;
    const std::vector<std::pair<std::string, std::function<void(const std::string &)>>> readers = {
        {"the metadata probe", [&](const std::string &f) { (void)probe.read(f); }},
        {"bitsPerSampleOf", [](const std::string &f) { (void)infrastructure::audio::bitsPerSampleOf(f); }},
        {"the tag reader", [&](const std::string &f) { (void)tags.read(f); }},
        {"readExactSampleCount", [](const std::string &f) { (void)infrastructure::audio::readExactSampleCount(f); }},
        {"readEmbeddedArtwork", [](const std::string &f) { (void)infrastructure::audio::readEmbeddedArtwork(f); }},
    };
    for (const auto &[reader, read] : readers) {
        for (const auto &[name, source] : sources) {
            (void)source;
            read(pathToUtf8(dir / name));
            const auto closes = drain(fd);
            const auto it = closes.find(name);
            const Closes seen = it == closes.end() ? Closes{} : it->second;
            const std::string what = reader + " on " + name;
            check(seen.written == 0, what + " opened the file for writing (" + std::to_string(seen.written)
                                         + " close(s) after a writable open)");
            // That it was opened at all, or the check above proves nothing.
            // The M4A's sample count comes from its own moov reader, not
            // through TagLib, and opens it read-only all the same.
            check(seen.readOnly > 0, what + " never opened the file");
        }
    }

    ::close(fd);
    fs::remove_all(dir);
    if (failures == 0) {
        std::cout << "taglib_read_only_test: all passed\n";
    }
    return failures == 0 ? 0 : 1;
}
