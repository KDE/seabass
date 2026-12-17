// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: BSD-2-Clause

// Decoding on one thread, analyzing on another as the samples arrive: the
// decoder hands its pieces over through a queue of this program's own,
// and the thread that made the Analyzer is the one that feeds it and
// finishes it. The queue needs a lock; the analyzer does not, as only one
// thread ever touches it. Whatever the decoder buffers is all the memory
// the audio takes: the analyzer never holds the whole track.

#include <musicanalyze/analysis.hpp>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "demo_audio.hpp"

namespace
{

// What the decoder thread hands to the analyzing thread.
class PieceQueue
{
public:
    void push(std::vector<float> piece)
    {
        {
            const std::lock_guard lock(m_mutex);
            m_pieces.push_back(std::move(piece));
        }
        m_changed.notify_one();
    }
    void close()
    {
        {
            const std::lock_guard lock(m_mutex);
            m_closed = true;
        }
        m_changed.notify_one();
    }
    // The next piece; false once the decoder is done and all were taken.
    bool pop(std::vector<float> &piece)
    {
        std::unique_lock lock(m_mutex);
        m_changed.wait(lock, [this] { return !m_pieces.empty() || m_closed; });
        if (m_pieces.empty()) {
            return false;
        }
        piece = std::move(m_pieces.front());
        m_pieces.pop_front();
        return true;
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_changed;
    std::deque<std::vector<float>> m_pieces;
    bool m_closed = false;
};

}  // namespace

int main()
{
    PieceQueue queue;

    // The decoder: here it cuts made-up audio into pieces of 4410 samples
    // (a tenth of a second), as a real one gives its buffers.
    std::jthread decoder([&queue] {
        const std::vector<float> audio = demo::track(124.0, 30.0);
        for (std::size_t at = 0; at < audio.size(); at += 4410) {
            const auto end = audio.begin() + std::ptrdiff_t(std::min(audio.size(), at + 4410));
            queue.push(std::vector<float>(audio.begin() + std::ptrdiff_t(at), end));
        }
        queue.close();
    });

    // This thread made the analyzer; it alone feeds and finishes it.
    musicanalyze::Analyzer analyzer(demo::SampleRateHz);
    std::vector<float> piece;
    std::size_t pieces = 0;
    while (queue.pop(piece)) {
        analyzer.feed(piece);
        ++pieces;
    }
    const musicanalyze::Analysis found = analyzer.finish();

    if (!found.grid.isValid() || found.grid.beats.empty()) {
        std::fprintf(stderr, "no grid: %s\n", musicanalyze::errorString(found.grid.error));
        return 1;
    }
    std::printf("%zu pieces fed as they came: %.2f BPM, first beat at %.1f ms\n", pieces, found.grid.usualBpm, found.grid.beats.front().timeMs);
    return std::abs(found.grid.usualBpm - 124.0) < 0.5 ? 0 : 1;
}
