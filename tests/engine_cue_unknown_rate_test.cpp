// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Engine keeps a cue as a sample, and a row no player has analysed holds
// no sample rate. The cue writer took 44.1 kHz there, so the cues of a
// 48 kHz file landed 8% early (#433). It takes the file's own rate where
// that can be read.

#include <QString>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <djinterop/djinterop.hpp>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/copy_cues_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

using seabass::domain::CuePoint;
using seabass::infrastructure::engine::LibdjinteropEngineCueWriter;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok    " : "WRONG ") << what << "\n";
    failures += ok ? 0 : 1;
}

CuePoint hot(int pad, double ms)
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Hot;
    cue.hotCueNumber = pad;
    cue.positionMs = ms;
    return cue;
}

CuePoint loop(int pad, double ms, double endMs)
{
    CuePoint cue = hot(pad, ms);
    cue.isLoop = true;
    cue.loopEndMs = endMs;
    return cue;
}

CuePoint memory(double ms)
{
    CuePoint cue = hot(0, ms);
    cue.kind = CuePoint::Kind::Memory;
    return cue;
}

// One second of silence.
void writeWav(const fs::path &file, std::uint32_t rate)
{
    std::string bytes = "RIFF";
    const auto number = [&bytes](std::uint32_t value, int size) {
        for (int i = 0; i < size; ++i) {
            bytes.push_back(static_cast<char>((value >> (8 * i)) & 0xff));
        }
    };
    const std::uint32_t size = rate * 4;
    number(36 + size, 4);
    bytes += "WAVEfmt ";
    number(16, 4);
    number(1, 2);  // PCM
    number(2, 2);  // stereo
    number(rate, 4);
    number(rate * 4, 4);
    number(4, 2);
    number(16, 2);
    bytes += "data";
    number(size, 4);
    bytes.append(size, '\0');
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

// A stick with one Engine row that holds no sample rate unless given one.
struct Stick
{
    explicit Stick(const std::string &name, const std::string &file, std::optional<double> rate = std::nullopt)
        : root(seabass::testing::scratchRoot() / "seabass_engine_cue_unknown_rate_test" / seabass::pathFromUtf8(name)),
          audio(root / "Contents" / seabass::pathFromUtf8(file))
    {
        fs::remove_all(root);
        fs::create_directories(root / "Contents");
        auto db = djinterop::engine::create_database(seabass::pathToUtf8(root / "Engine Library"));
        djinterop::track_snapshot snapshot;
        snapshot.title = "Forty-eight";
        snapshot.relative_path = "../Contents/" + file;
        if (rate) {
            snapshot.sample_rate = rate;
            snapshot.sample_count = 1000000;
        }
        id = std::to_string(db.create_track(snapshot).id());
    }

    std::string engine() const { return seabass::pathToUtf8(root / "Engine Library"); }

    // Every sample the row holds: pads 1 to 8 as cues, then as loops (start
    // and end), then the main cue; -1 where it has none.
    std::vector<double> samples() const
    {
        auto db = djinterop::engine::load_database(engine());
        auto track = db.track_by_id(std::stoll(id));
        std::vector<double> all;
        for (const auto &cue : track->hot_cues()) {
            all.push_back(cue ? cue->sample_offset : -1.0);
        }
        for (const auto &l : track->loops()) {
            all.push_back(l ? l->start_sample_offset : -1.0);
            all.push_back(l ? l->end_sample_offset : -1.0);
        }
        all.push_back(track->main_cue().value_or(-1.0));
        return all;
    }
    double pad(int n) const { return samples().at(static_cast<std::size_t>(n - 1)); }

    fs::path root;
    fs::path audio;
    std::string id;
};

bool near(double a, double b) { return std::abs(a - b) < 1.0; }

}  // namespace

int main()
{
    {
        Stick stick("source", "a.flac");
        LibdjinteropEngineCueWriter writer(stick.engine());
        std::string asked;
        writer.setSampleRateSource([&](const std::string &file) {
            asked = file;
            return std::optional<double>(48000.0);
        });
        writer.writeHotCues(stick.id, {hot(1, 10000.0), loop(2, 20000.0, 21000.0), memory(5000.0)});
        const auto at = stick.samples();
        check(near(at[0], 480000.0), "a cue lands at the rate of the file, not at 44.1 kHz");
        check(near(at[10], 960000.0) && near(at[11], 1008000.0), "a loop too, both ends");
        check(near(at[24], 240000.0), "and the main cue");
        check(asked == seabass::pathToUtf8(stick.audio.lexically_normal()), "it asked for the row's file, " + asked);
    }
    {
        Stick stick("audio-root", "a.flac");
        LibdjinteropEngineCueWriter writer(stick.engine());
        writer.setAudioRoot("/elsewhere/Engine Library");
        std::string asked;
        writer.setSampleRateSource([&](const std::string &file) {
            asked = file;
            return std::optional<double>(48000.0);
        });
        writer.writeHotCues(stick.id, {hot(1, 10000.0)});
        // With this system's own separators, as for a real stick.
        check(asked == seabass::pathToUtf8(std::filesystem::path("/elsewhere/Contents/a.flac").lexically_normal()),
              "a scratch copy's writer looks for the file on the stick, " + asked);
    }
    {
        Stick stick("row", "a.flac", 96000.0);
        LibdjinteropEngineCueWriter writer(stick.engine());
        writer.setSampleRateSource([](const std::string &) { return std::optional<double>(48000.0); });
        writer.writeHotCues(stick.id, {hot(1, 10000.0)});
        check(near(stick.pad(1), 960000.0), "a row that holds a rate keeps to it");
    }
    {
        // Nobody knows: no file, and a source that has no answer, answers
        // zero, or throws.
        const std::vector<LibdjinteropEngineCueWriter::SampleRateSource> sources = {
            {},
            [](const std::string &) { return std::optional<double>(); },
            [](const std::string &) { return std::optional<double>(0.0); },
            [](const std::string &) -> std::optional<double> { throw std::runtime_error("unreadable"); },
        };
        for (std::size_t i = 0; i < sources.size(); ++i) {
            Stick stick("unknown-" + std::to_string(i), "a.flac");
            LibdjinteropEngineCueWriter writer(stick.engine());
            writer.setSampleRateSource(sources[i]);
            writer.writeHotCues(stick.id, {hot(1, 10000.0)});
            check(near(stick.pad(1), 441000.0), "source " + std::to_string(i) + ": 44.1 kHz, as the reader takes it");
        }
    }
    {
        // Stray Cues, Clean Up: the row's own cues go back to their
        // samples, whether the file told both sides its rate or neither.
        for (const bool told : {false, true}) {
            Stick stick(told ? "strays-told" : "strays", "a.flac");
            LibdjinteropEngineCueWriter(stick.engine())
                .writeHotCuesAtSampleRate(stick.id, {hot(1, 400.0), hot(3, 10000.0), loop(2, 20000.0, 21000.0), memory(5000.0)},
                                          48000.0);
            const auto before = stick.samples();
            const auto rate = [](const std::string &) { return std::optional<double>(48000.0); };
            seabass::infrastructure::engine::LibdjinteropEngineReader reader(stick.engine());
            if (told) {
                reader.setSampleRateSource(rate);
            }
            std::vector<CuePoint> cues = reader.readAll().at(0).cues;
            check(cues.size() == 4, "precondition: four cues read");
            std::erase_if(cues, [](const CuePoint &cue) { return cue.hotCueNumber == 1; });
            LibdjinteropEngineCueWriter writer(stick.engine());
            if (told) {
                writer.setSampleRateSource(rate);
            }
            writer.writeHotCues(stick.id, cues);
            auto expected = before;
            expected[0] = -1.0;
            const auto after = stick.samples();
            bool same = after.size() == expected.size();
            for (std::size_t i = 0; same && i < after.size(); ++i) {
                same = near(after[i], expected[i]);
            }
            check(same, "and the cues that stay do not move");
        }
    }
    {
        // What an earlier Seabass put at 44.1 kHz is put right by the next
        // write of the same cue.
        Stick stick("again", "a.flac");
        LibdjinteropEngineCueWriter writer(stick.engine());
        writer.writeHotCues(stick.id, {hot(1, 10000.0)});
        check(near(stick.pad(1), 441000.0), "precondition: at the guess");
        writer.setSampleRateSource([](const std::string &) { return std::optional<double>(48000.0); });
        writer.writeHotCues(stick.id, {hot(1, 10000.0)});
        check(near(stick.pad(1), 480000.0), "a cue put in at the guess before moves to where it belongs");
    }
#ifdef SEABASS_HAVE_TAGLIB
    {
        // Through a save, where the stick's cache and TagLib answer.
        Stick stick("save", "a.wav");
        writeWav(stick.audio, 48000);
        using namespace seabass::gui;
        DuplicatesCopyOp op;
        op.source.format = "engine";
        op.source.sourceId = "999";
        op.source.cues = {hot(1, 500.0)};
        seabass::infrastructure::engine::LibdjinteropEngineReader reader(stick.engine());
        op.targets = {reader.readAll().at(0)};
        seabass::application::CancellationToken token;
        const QString root = pathToQString(stick.root / "Engine Library");
        SaveContext ctx(token, seabass::application::NullProgressReporter::instance(), {}, {}, root);
        CopyCuesChange change(QStringLiteral("engine"), root, QStringLiteral("group"), op);
        const auto outcome = change.apply(ctx);
        check(outcome.ok, "the save writes the cue");
        check(!ctx.runFinishHooks(true).error, "and finishes");
        check(near(stick.pad(1), 24000.0), "at the file's rate, sample " + std::to_string(stick.pad(1)));
    }
#endif
    std::cout << (failures == 0 ? "all ok\n" : std::to_string(failures) + " wrong\n");
    return failures == 0 ? 0 : 1;
}
