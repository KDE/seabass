// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#include "musicanalyze/key.hpp"

#include "cancel.hpp"
#include "key_weights.hpp"
#include "transform.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <numbers>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace musicanalyze
{

namespace
{

// The rate the picture is made at, about: every Nth sample of the audio
// with N the whole number that comes nearest to it (4 at 44.1 kHz, which
// is 11025 exactly; 4 at 48 kHz, which is 12000). Frequencies are worked
// out from the rate that results, so the notes land where they are.
constexpr double WorkingRateHz = 11025.0;
// A frame and the step to the next, in samples at the working rate: a
// second and a half, 0.37 s apart. The window is what tells two notes a
// semitone apart at C2 (65 Hz, 3.9 Hz to the next): 0.67 Hz a bin.
constexpr std::size_t FrameSamples = 16384;
constexpr std::size_t FrameStep = 4096;
constexpr int Octaves = 5;
// What a picture is read from: fifteenths of a semitone, five octaves of them.
constexpr std::size_t PerSemitone = 15;
constexpr std::size_t Fifteenths = Octaves * 12 * PerSemitone;

// One weight an octave (C2 upwards, five of them) and a note, the tonic first: major, then minor.
constexpr std::array<double, 60> MajorWeights{
    1.6509014232128216, -0.3685065190278356, -0.43078591980711473, -1.0528351935728819, 0.24767249258430193, 0.13080599835354739, -0.22843625934893533, 0.71897245087059591, -0.91329570554950146, -0.3474945196669898, -0.52717792737338387, -0.18538644162339993,
    2.3571661665021377, -0.25841369616695514, -0.51600565442465351, -0.80261851065713263, 1.0353383727074716, -0.10715535500168402, -0.56435876432688858, 0.96461067079047424, -0.99373937283662339, -0.62342175347469153, -0.53191379351277479, 0.22002032981591546,
    1.9867652101630373, -0.90594240109544577, 0.10219112946410633, -1.5143633370217675, 1.6448188316838761, 0.089018385823367088, -0.91424769338283607, 1.6254924965146815, -1.0420321916352506, -0.43955413987755781, -0.65383863559150734, -0.2369328687276504,
    1.5927376579597272, -1.0738723225215898, -0.11957959854634456, -1.3527771907967694, 1.6398149245918106, -0.24660405549368689, -0.62296902115823749, 2.1643817076403322, -1.0312449169382214, -0.20167560652182293, -1.311146423755543, 0.53745872314468679,
    1.3016931671799377, -1.1111253662918632, 0.4696178755640622, -1.2464765206131889, 1.0202958756288709, -0.74690833887634411, -0.48296846670245175, 1.0929889910697674, -0.52823487616268727, 0.28352137614907308, -0.85211295898986483, 0.37267206559871019,
};
constexpr std::array<double, 60> MinorWeights{
    2.127912551690982, -0.073726638595304622, -0.57131223521405694, 0.203216152399913, -0.3233953121550705, -0.639131377824389, 0.31955838082292404, 0.45084605341631162, 0.14138437598716577, -0.10178618818094472, -0.091369018389326151, -0.1366306230094248,
    2.6176496493989401, -0.17082128308304742, -0.44983362457646109, 0.028014374603914358, -0.36322453357881673, -0.87461522328803176, 0.041335113254806162, 1.5912228680990039, -0.50561943764583406, -1.6087880113805111, -0.36006296536740889, -0.12476556585114111,
    2.6634459837667741, -0.63820173660754886, 0.074510245083934848, 1.482243665607857, -0.03284059491540782, -1.0351137582275556, -0.71498151223956219, 1.8367256731576007, -0.77644192529210287, -1.6129426063925139, -0.34477386492923628, -0.64300435532927769,
    2.5167324402434148, -0.69064042319508578, 0.36538658687486791, 1.5080168146882764, -0.94466589415025914, -0.39226130017665534, -0.57393016990031709, 1.576808709462963, -0.87598092508809933, -1.5016226292527726, -0.070604248437498879, -0.89176283867318507,
    1.4274186891571641, -0.30782759825408573, 0.35192613533249029, 0.57444312211726933, -0.46680755441940691, -0.34771080257680897, -0.28844708296599691, 1.1937878041661061, -0.57544571242561449, -1.1085417781379354, 0.92441255998527128, -0.95017060553249255,
};
constexpr double MajorBias = 0.50694057695700812;
constexpr double MinorBias = -0.50694057695700745;

// A second-order low-pass (Audio EQ Cookbook), transposed direct form II.
class LowPass
{
public:
    LowPass(double cornerHz, double rateHz, double q)
    {
        const double w0 = 2.0 * std::numbers::pi * cornerHz / rateHz;
        const double alpha = std::sin(w0) / (2.0 * q);
        const double a0 = 1.0 + alpha;
        m_b0 = (1.0 - std::cos(w0)) / 2.0 / a0;
        m_b1 = (1.0 - std::cos(w0)) / a0;
        m_a1 = -2.0 * std::cos(w0) / a0;
        m_a2 = (1.0 - alpha) / a0;
    }
    double process(double x) { return process(x, m_z1, m_z2); }

    // process() with the state held by the caller: in a loop that keeps
    // it in locals of its own, it stays in registers.
    double process(double x, double &z1, double &z2) const
    {
        const double y = m_b0 * x + z1;
        z1 = m_b1 * x - m_a1 * y + z2;
        z2 = m_b0 * x - m_a2 * y;
        // After the sound stops the state would shrink for ever without
        // reaching zero, and arithmetic on numbers that small is many
        // times slower: digital silence would be the slowest part of a
        // track. Far below anything that counts, it is zero.
        if (std::abs(z1) < Negligible) {
            z1 = 0.0;
        }
        if (std::abs(z2) < Negligible) {
            z2 = 0.0;
        }
        return y;
    }

    double &z1() { return m_z1; }
    double &z2() { return m_z2; }

private:
    static constexpr double Negligible = 1e-30;
    double m_b0 = 0.0, m_b1 = 0.0, m_a1 = 0.0, m_a2 = 0.0;
    double m_z1 = 0.0, m_z2 = 0.0;
};

// The audio thinned: every `step`th sample, after an eighth-order
// Butterworth low-pass at four tenths of the new rate, so that what
// would fold down into the notes (at 11 kHz, everything from 8.9 kHz up)
// is 45 dB down and more.
class Thinner
{
public:
    // `sampleRateHz` is KeyLowestSampleRateHz at the least.
    explicit Thinner(int sampleRateHz)
        : m_step(static_cast<std::size_t>(std::max(1.0, std::round(sampleRateHz / WorkingRateHz)))),
          m_rate(static_cast<double>(sampleRateHz) / static_cast<double>(m_step)),
          // The four sections of an eighth-order Butterworth.
          m_sections{LowPass(0.4 * m_rate, sampleRateHz, Q[0]), LowPass(0.4 * m_rate, sampleRateHz, Q[1]),
                     LowPass(0.4 * m_rate, sampleRateHz, Q[2]), LowPass(0.4 * m_rate, sampleRateHz, Q[3])}
    {
    }

    // The rate of what comes out.
    double rate() const { return m_rate; }

    // The samples kept of `samples`, added to `kept`.
    void thin(std::span<const float> samples, std::vector<double> &kept)
    {
        // The filters' states in the loop's own hands while it runs,
        // each a local of its own so that all eight stay in registers:
        // left in the object, every sample kept would have to be taken
        // for a change to them. And the samples kept are counted down
        // to, not asked for with a division each.
        const std::array<LowPass, 4> &sections = m_sections;
        double z10 = m_sections[0].z1();
        double z20 = m_sections[0].z2();
        double z11 = m_sections[1].z1();
        double z21 = m_sections[1].z2();
        double z12 = m_sections[2].z1();
        double z22 = m_sections[2].z2();
        double z13 = m_sections[3].z1();
        double z23 = m_sections[3].z2();
        std::size_t untilKept = m_untilKept;
        const bool thinned = m_step > 1;
        for (const float sample : samples) {
            // A sample that is no number (a decoder's slip) is silence.
            double x = std::isfinite(sample) ? static_cast<double>(sample) : 0.0;
            if (thinned) {
                x = sections[0].process(x, z10, z20);
                x = sections[1].process(x, z11, z21);
                x = sections[2].process(x, z12, z22);
                x = sections[3].process(x, z13, z23);
            }
            if (untilKept == 0) {
                untilKept = m_step;
                kept.push_back(x);
            }
            --untilKept;
        }
        m_sections[0].z1() = z10;
        m_sections[0].z2() = z20;
        m_sections[1].z1() = z11;
        m_sections[1].z2() = z21;
        m_sections[2].z1() = z12;
        m_sections[2].z2() = z22;
        m_sections[3].z1() = z13;
        m_sections[3].z2() = z23;
        m_untilKept = untilKept;
    }

private:
    static constexpr std::array<double, 4> Q{0.50979557910415917, 0.60134488693504529, 0.89997622313641570, 2.5629154477415055};

    std::size_t m_step;
    double m_rate;
    std::array<LowPass, 4> m_sections;
    // How many samples come before the next one kept.
    std::size_t m_untilKept = 0;
};

// `window` (Span values, in order) with `gone`, one of them, replaced by
// `come`, and still in order: what the window holds is all that counts
// (the value at its middle is read). Each place is worked out on its own
// from the window as it was, the value for it selected, not jumped to:
// the values under the one gone stay, those over it move down a place;
// then the values under the one come stay, those over it move up a
// place, and it goes between. Many times faster than moving the values
// one at a time, where the processor cannot guess when to stop.
//
// Asks for values that are numbers (no NaN, which no comparison orders)
// and `gone` among those in the window.
template<std::size_t Span>
void replaceInOrder(std::array<double, Span> &window, double gone, double come)
{
    std::array<double, Span + 1> rest;
    rest[0] = -std::numeric_limits<double>::infinity();
    for (std::size_t j = 0; j + 1 < Span; ++j) {
        // Selected by index, so the compiler has no jump to keep.
        rest[j + 1] = window[j + static_cast<std::size_t>(!(window[j] < gone))];
    }
    rest[Span] = std::numeric_limits<double>::infinity();
    for (std::size_t j = 0; j < Span; ++j) {
        const double below = rest[j] < come ? come : rest[j];
        window[j] = rest[j + 1] < come ? rest[j + 1] : below;
    }
}

// The harmonic part of the thinned audio: what holds its pitch, with
// what is struck (drums, clicks: there for an instant, over many
// pitches) taken out. Median-filtering separation (Fitzgerald 2010):
// short frames of the spectrum, 93 ms long at 11 kHz and a quarter of
// that apart, below 2.4 kHz (the notes read end at C7, 2.1 kHz). A
// bin's median over 17 frames, its own and eight either side, is what
// holds there; its median over 17 bins of its own frame, what is
// struck. Each bin keeps the harmonic share of itself, H² / (H² + P²),
// and the frames are made audio again, overlapping as they were.
//
// Read as the audio comes, and the same as it would be over the whole
// track at once (scipy's stft and istft with a Hann window, zeros at
// both ends, edges of the medians repeating the frame or bin at the
// edge): a frame's harmonic share is known once the eight frames after
// it are, and a sample is done once every frame over it is. What is held
// meanwhile does not grow with the track: the last 18 frames below
// 2.4 kHz, the samples of one frame and the overlap still being added
// up: some 235 kB at 11 kHz, and 295 kB at 8 kHz, which has the most
// bins below 2.4 kHz.
class Separator
{
public:
    static constexpr std::size_t Length = 1024;
    static constexpr std::size_t Hop = 256;
    static constexpr std::size_t Half = Length / 2;
    // A median over the frame or bin itself and this many either side.
    static constexpr std::size_t Wing = 8;
    static constexpr std::size_t Span = 2 * Wing + 1;
    // The frames held: a window of them, and the one that leaves it as
    // the next comes in.
    static constexpr std::size_t Held = Span + 1;
    static constexpr double HighestHz = 2400.0;

    explicit Separator(double rateHz)
        : m_window(Length), m_in(Length, 0.0), m_re(Half), m_im(Half), m_sum(Length, 0.0), m_norm(Length, 0.0)
    {
        while (static_cast<double>(m_bins) * rateHz / static_cast<double>(Length) < HighestHz) {
            ++m_bins;
        }
        m_bins = std::min(m_bins, Length / 2);
        double windowSum = 0.0;
        for (std::size_t i = 0; i < Length; ++i) {
            // Periodic, as the stft's own window is.
            m_window[i] = 0.5 - 0.5 * std::cos(2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(Length));
            windowSum += m_window[i];
        }
        m_windowSum = windowSum;
        // A real frame transformed as half as many complex values: the
        // even samples the real parts, the odd ones the imaginary.
        internal::prepare(m_forward, Half, false, true);
        internal::prepare(m_inverse, Half, true, true);
        for (std::size_t k = 0; k < Half; ++k) {
            m_turn[k] = std::polar(1.0, -2.0 * std::numbers::pi * static_cast<double>(k) / static_cast<double>(Length));
        }
        m_frameRe.resize(Held * m_bins);
        m_frameIm.resize(Held * m_bins);
        m_magnitude.resize(Held * m_bins);
        m_struck.resize(Held * m_bins);
        m_heldWindows.resize(m_bins);
        // Half a frame of zeros before the audio, as the stft has.
        m_filled = Length / 2;
    }

    // The thinned audio, in order; what is done of the harmonic part
    // is added to `harmonic`.
    void feed(const std::vector<double> &samples, std::vector<double> &harmonic)
    {
        for (const double sample : samples) {
            m_in[m_filled++] = sample;
            ++m_received;
            if (m_filled == Length) {
                analyze(harmonic);
            }
        }
    }

    // The energy of what is struck in each frame made so far, in
    // order: the frame's bins under HighestHz less their harmonic share,
    // squared and added up. The rise of it from one frame to the next is
    // where a beat is struck.
    const std::vector<double> &struckEnergy() const { return m_struckEnergy; }

    // The rest of the harmonic part, the audio having ended.
    void finish(std::vector<double> &harmonic)
    {
        if (m_received == 0) {
            return;
        }
        // The last frame is the one that starts in the last hop of the
        // audio: zeros after it, up to the end of that frame.
        const std::size_t last = (m_received + Hop - 1) / Hop;
        while (m_analyzed <= last) {
            std::fill(m_in.begin() + static_cast<std::ptrdiff_t>(m_filled), m_in.end(), 0.0);
            m_filled = Length;
            analyze(harmonic);
        }
        while (m_made <= last) {
            make(harmonic);
        }
        // What is left of the last frames that is audio.
        emit(Length, harmonic);
    }

private:
    std::size_t slot(std::size_t frame) const { return (frame % Held) * m_bins; }

    // The frame that m_in holds: its spectrum and what is struck in it
    // kept, and the frame eight before it made audio.
    void analyze(std::vector<double> &harmonic)
    {
        const std::uint32_t *const order = m_forward.order.data();
        for (std::size_t i = 0; i < Half; ++i) {
            const std::size_t even = 2 * order[i];
            m_re[i] = m_in[even] * m_window[even];
            m_im[i] = m_in[even + 1] * m_window[even + 1];
        }
        internal::transformRows(m_re.data(), m_im.data(), Half, m_forward);
        const std::size_t at = slot(m_analyzed);
        const double scale = 1.0 / m_windowSum;
        for (std::size_t k = 0; k < m_bins; ++k) {
            // The transforms of the even and of the odd samples, told
            // apart by their symmetry, and put together.
            const std::complex<double> here(m_re[k], m_im[k]);
            const std::complex<double> mirror = std::conj(std::complex<double>(m_re[(Half - k) % Half], m_im[(Half - k) % Half]));
            const std::complex<double> evens = 0.5 * (here + mirror);
            const std::complex<double> odds = std::complex<double>(0.0, -0.5) * (here - mirror);
            const std::complex<double> value = evens + m_turn[k] * odds;
            const double re = value.real() * scale;
            const double im = value.imag() * scale;
            m_frameRe[at + k] = re;
            m_frameIm[at + k] = im;
            // Not std::hypot: as exact here, and much faster.
            m_magnitude[at + k] = std::sqrt(re * re + im * im);
        }
        // What is struck: the median along the bins of this frame.
        const double *const magnitude = m_magnitude.data() + at;
        const auto bin = [&](std::ptrdiff_t k) {
            return magnitude[std::clamp<std::ptrdiff_t>(k, 0, static_cast<std::ptrdiff_t>(m_bins) - 1)];
        };
        std::array<double, Span> window{};
        for (std::size_t j = 0; j < Span; ++j) {
            window[j] = bin(static_cast<std::ptrdiff_t>(j) - static_cast<std::ptrdiff_t>(Wing));
        }
        std::sort(window.begin(), window.end());
        for (std::size_t k = 0; k < m_bins; ++k) {
            if (k > 0) {
                const auto signedK = static_cast<std::ptrdiff_t>(k);
                replaceInOrder(window, bin(signedK - 1 - static_cast<std::ptrdiff_t>(Wing)),
                               bin(signedK + static_cast<std::ptrdiff_t>(Wing)));
            }
            m_struck[at + k] = window[Wing];
        }
        ++m_analyzed;
        std::copy(m_in.begin() + Hop, m_in.end(), m_in.begin());
        m_filled = Length - Hop;
        if (m_analyzed > Wing) {
            make(harmonic);
        }
    }

    // The next frame to be made, made audio: each bin as much as holds
    // in it, added to the overlap.
    void make(std::vector<double> &harmonic)
    {
        const std::size_t frame = m_made;
        const std::size_t last = m_analyzed - 1;
        const auto frameAt = [&](std::ptrdiff_t f) {
            return slot(static_cast<std::size_t>(std::clamp<std::ptrdiff_t>(f, 0, static_cast<std::ptrdiff_t>(last))));
        };
        const auto signedFrame = static_cast<std::ptrdiff_t>(frame);
        const auto wing = static_cast<std::ptrdiff_t>(Wing);
        // What holds: each bin's median over the frames, kept in order
        // from one frame to the next.
        if (frame == 0) {
            for (std::size_t k = 0; k < m_bins; ++k) {
                std::array<double, Span> &window = m_heldWindows[k];
                for (std::size_t j = 0; j < Span; ++j) {
                    window[j] = m_magnitude[frameAt(static_cast<std::ptrdiff_t>(j) - wing) + k];
                }
                std::sort(window.begin(), window.end());
            }
        } else {
            const std::size_t gone = frameAt(signedFrame - 1 - wing);
            const std::size_t come = frameAt(signedFrame + wing);
            for (std::size_t k = 0; k < m_bins; ++k) {
                replaceInOrder(m_heldWindows[k], m_magnitude[gone + k], m_magnitude[come + k]);
            }
        }
        // The harmonic part's spectrum: the bins kept, nothing above.
        const std::size_t at = slot(frame);
        double struckEnergy = 0.0;
        for (std::size_t k = 0; k < m_bins; ++k) {
            const double held = m_heldWindows[k][Wing];
            const double struck = m_struck[at + k];
            // The steady part's share of the two, which no level
            // changes; where neither is there, nothing is kept.
            const double both = held * held + struck * struck;
            const double share = both > 0.0 ? held * held / both : 0.0;
            const double re = m_frameRe[at + k] * share;
            const double im = m_frameIm[at + k] * share;
            m_spectrumRe[k] = re;
            m_spectrumIm[k] = im;
            const double rest = m_magnitude[at + k] * (1.0 - share);
            struckEnergy += rest * rest;
        }
        m_struckEnergy.push_back(struckEnergy);
        // Back to audio the way it came: the transforms of the even and
        // the odd samples made from it, as one, in the order the
        // butterflies want, transformed back half as long.
        const std::uint32_t *const order = m_inverse.order.data();
        for (std::size_t i = 0; i < Half; ++i) {
            const std::size_t k = order[i];
            const std::complex<double> here = k < m_bins ? std::complex<double>(m_spectrumRe[k], k == 0 ? 0.0 : m_spectrumIm[k])
                                                         : std::complex<double>();
            const std::complex<double> mirror = Half - k < m_bins
                ? std::complex<double>(m_spectrumRe[Half - k], -m_spectrumIm[Half - k])
                : std::complex<double>();
            const std::complex<double> evens = 0.5 * (here + mirror);
            const std::complex<double> odds = 0.5 * (here - mirror) * std::conj(m_turn[k]);
            const std::complex<double> both = evens + std::complex<double>(0.0, 1.0) * odds;
            m_re[i] = both.real();
            m_im[i] = both.imag();
        }
        internal::transformRows(m_re.data(), m_im.data(), Half, m_inverse);
        const double scale = m_windowSum / static_cast<double>(Half);
        for (std::size_t n = 0; n < Half; ++n) {
            m_sum[2 * n] += m_re[n] * scale * m_window[2 * n];
            m_sum[2 * n + 1] += m_im[n] * scale * m_window[2 * n + 1];
        }
        for (std::size_t i = 0; i < Length; ++i) {
            m_norm[i] += m_window[i] * m_window[i];
        }
        ++m_made;
        emit(Hop, harmonic);
    }

    // The first `count` samples of the overlap, which no frame still to
    // come reaches into, added to `harmonic` where they are audio (not
    // the zeros before or after it), and the overlap moved on by a hop.
    void emit(std::size_t count, std::vector<double> &harmonic)
    {
        for (std::size_t i = 0; i < count; ++i, ++m_position) {
            // m_position counts from the first of the zeros before the
            // audio.
            if (m_position >= Length / 2 && m_position - Length / 2 < m_received) {
                harmonic.push_back(m_norm[i] > 1e-10 ? m_sum[i] / m_norm[i] : m_sum[i]);
            }
        }
        if (count < Length) {
            std::copy(m_sum.begin() + static_cast<std::ptrdiff_t>(count), m_sum.end(), m_sum.begin());
            std::copy(m_norm.begin() + static_cast<std::ptrdiff_t>(count), m_norm.end(), m_norm.begin());
        }
        std::fill(m_sum.end() - static_cast<std::ptrdiff_t>(count), m_sum.end(), 0.0);
        std::fill(m_norm.end() - static_cast<std::ptrdiff_t>(count), m_norm.end(), 0.0);
    }

    // The bins kept: those under HighestHz.
    std::size_t m_bins = 0;
    std::vector<double> m_window;
    double m_windowSum = 0.0;
    internal::Twiddles m_forward;
    internal::Twiddles m_inverse;
    // The frame being read: zeros, then the audio from its start on.
    std::vector<double> m_in;
    std::size_t m_filled = 0;
    // The samples of audio given.
    std::size_t m_received = 0;
    // The frame being transformed, either way.
    std::vector<double> m_re;
    std::vector<double> m_im;
    // e^(-2 pi i k / Length), for the halves to be put together.
    std::array<std::complex<double>, Half> m_turn{};
    std::array<double, Length / 2> m_spectrumRe{};
    std::array<double, Length / 2> m_spectrumIm{};
    // The last Held frames, each m_bins long, at slot(): the spectrum
    // (as the stft scales it), its magnitude, and what is struck.
    std::vector<double> m_frameRe;
    std::vector<double> m_frameIm;
    std::vector<double> m_magnitude;
    std::vector<double> m_struck;
    // Per bin, the magnitudes of the frames around the one made last,
    // in order.
    std::vector<std::array<double, Span>> m_heldWindows;
    std::size_t m_analyzed = 0;
    std::size_t m_made = 0;
    // The overlap of the frames made, from the first sample still to
    // be given on, and what the windows add up to there.
    std::vector<double> m_sum;
    std::vector<double> m_norm;
    // Where in the audio (zeros before it counted) m_sum begins.
    std::size_t m_position = 0;
    // One number a frame made: 8 bytes every 23 ms at 11 kHz.
    std::vector<double> m_struckEnergy;
};

// Halfway between two whole numbers, the even one (as numpy and Python
// round), the same whatever rounding the caller has set.
double roundHalfEven(double x)
{
    const double under = std::floor(x);
    const double over = x - under;
    if (over > 0.5 || (over == 0.5 && std::fmod(under, 2.0) != 0.0)) {
        return under + 1.0;
    }
    return under;
}

// C2, the lowest note read.
const double C2Hz = 440.0 * std::pow(2.0, -33.0 / 12.0);

// Audio held for frames `frameSamples` long, `frameStep` apart, the
// first at the start of the audio: from the start of the next frame on,
// at m_start up to m_end of a buffer two frames long, moved back to the
// start of it only once it is full, not by a step at every frame.
class FrameAudio
{
public:
    FrameAudio(std::size_t frameSamples, std::size_t frameStep)
        : m_frameSamples(frameSamples), m_frameStep(frameStep), m_audio(2 * frameSamples)
    {
        // A step longer than a frame would skip audio the buffer does
        // not hold.
        assert(frameStep > 0 && frameStep <= frameSamples);
    }

    // The audio, in order: `onFrame(audio)` for every frame complete,
    // with its frameSamples values from `audio` on.
    template<typename OnFrame>
    void feed(const std::vector<double> &samples, OnFrame &&onFrame)
    {
        for (const double sample : samples) {
            m_audio[m_end++] = sample;
            if (m_end - m_start == m_frameSamples) {
                onFrame(static_cast<const double *>(m_audio.data() + m_start));
                m_start += m_frameStep;
            }
            if (m_end == m_audio.size()) {
                std::copy(m_audio.begin() + static_cast<std::ptrdiff_t>(m_start), m_audio.end(), m_audio.begin());
                m_end -= m_start;
                m_start = 0;
            }
        }
    }

private:
    std::size_t m_frameSamples;
    std::size_t m_frameStep;
    std::vector<double> m_audio;
    std::size_t m_start = 0;
    std::size_t m_end = 0;
};

// The peaks of the spectrum of frames of audio, each at its true
// frequency (a parabola through the peak and its neighbors on a log
// scale), gathered into the fifteenths of a semitone from C2 up five
// octaves: frames `frameSamples` long (a Hann window), `frameStep`
// apart, the first at the start of the audio. What is held is two frames
// of the audio (FrameAudio).
class PeakReader
{
public:
    PeakReader(double rateHz, std::size_t frameSamples, std::size_t frameStep)
        : m_frameSamples(frameSamples), m_binHz(rateHz / static_cast<double>(frameSamples)), m_window(frameSamples), m_re(frameSamples),
          m_im(frameSamples), m_audio(frameSamples, frameStep)
    {
        const auto firstBinAt = [&](double hz) { return static_cast<std::size_t>(std::ceil(hz / m_binHz)); };
        m_low = std::max<std::size_t>(firstBinAt(C2Hz * std::pow(2.0, -0.5 / 12.0)), 2);
        m_high = std::min(firstBinAt(C2Hz * 32.0 * std::pow(2.0, 0.5 / 12.0)), frameSamples / 2 - 1);
        for (std::size_t i = 0; i < frameSamples; ++i) {
            m_window[i] = 0.5 - 0.5 * std::cos(2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(frameSamples - 1));
        }
        internal::prepare(m_twiddles, frameSamples, false, true);
        // Kept in the order the transform reads it.
        m_window = internal::inButterflyOrder(m_window, m_twiddles);
        m_magnitude.resize(m_high + 2);
    }

    // False where the rate leaves no notes to read.
    bool reads() const { return m_high > m_low; }

    // The audio, in order: `onFrame(fifteenths, sum)` for every frame
    // done, with the peaks of it in each fifteenth and all of them added up.
    template<typename OnFrame>
    void feed(const std::vector<double> &samples, OnFrame &&onFrame)
    {
        if (!reads()) {
            return;
        }
        m_audio.feed(samples, [&](const double *audio) {
            const double sum = frame(audio);
            onFrame(m_inFrame, sum);
        });
    }

private:
    // The frame of `audio`, into m_inFrame; what it adds up to.
    double frame(const double *audio)
    {
        // Into the order the transform's butterflies want, real parts
        // and imaginary parts (none) in rows of their own.
        internal::transformRealRows(audio, m_window.data(), m_re.data(), m_im.data(), m_frameSamples, m_twiddles, m_low - 2,
                                    m_high + 2);
        for (std::size_t k = m_low - 2; k <= m_high + 1; ++k) {
            m_magnitude[k] = std::abs(std::complex<double>(m_re[k], m_im[k]));
        }
        m_inFrame.fill(0.0);
        double sum = 0.0;
        for (std::size_t k = m_low; k < m_high; ++k) {
            const double below = m_magnitude[k - 1], here = m_magnitude[k], above = m_magnitude[k + 1];
            if (!(here > below && here >= above)) {
                continue;
            }
            const double la = std::log(below + 1e-9), lb = std::log(here + 1e-9), lc = std::log(above + 1e-9);
            const double offset = std::clamp(0.5 * (la - lc) / (la - 2.0 * lb + lc - 1e-12), -0.5, 0.5);
            const double hz = (static_cast<double>(k) + offset) * m_binHz;
            // A note's fifteenths are the seven under it, its own and
            // the seven over it.
            const double fifteenth = std::floor(180.0 * std::log2(hz / C2Hz) + 7.5);
            if (fifteenth >= 0.0 && fifteenth < static_cast<double>(Fifteenths)) {
                m_inFrame[static_cast<std::size_t>(fifteenth)] += here;
                sum += here;
            }
        }
        return sum;
    }

    std::size_t m_frameSamples;
    double m_binHz;
    std::size_t m_low = 0;
    std::size_t m_high = 0;
    std::vector<double> m_window;
    internal::Twiddles m_twiddles;
    // The frame being transformed.
    std::vector<double> m_re;
    std::vector<double> m_im;
    std::vector<double> m_magnitude;
    std::array<double, Fifteenths> m_inFrame{};
    FrameAudio m_audio;
};

// Where a track is tuned, to a fifteenth of a semitone (6.7 cents), from
// how much of each fifteenth it has: the mean of where in its semitone
// each fifteenth lies, as an angle around the semitone, weighed by how
// much it has. Concert pitch is the middle fifteenth of each note's own,
// 0; the fifteenths a note's own start this far from there.
std::ptrdiff_t tuningShift(const std::array<double, Fifteenths> &fifteenths)
{
    std::complex<double> around{};
    for (std::size_t i = 0; i < Fifteenths; ++i) {
        const double inSemitone = static_cast<double>(i % PerSemitone) - 7.0;
        around += fifteenths[i] * std::polar(1.0, 2.0 * std::numbers::pi * inSemitone / static_cast<double>(PerSemitone));
    }
    // Halfway between two, the even one (as the prototype rounds), the
    // same whatever rounding the caller has set. Half a semitone off is
    // as far one way as the other: both ways are the same shift, 7 down
    // and a semitone up.
    double turned = std::atan2(around.imag(), around.real()) / (2.0 * std::numbers::pi) * static_cast<double>(PerSemitone);
    if (turned >= 7.5) {
        turned -= static_cast<double>(PerSemitone);
    }
    auto shift = static_cast<std::ptrdiff_t>(roundHalfEven(turned));
    if (shift == -8) {
        shift = 7;
    }
    return shift;
}

// Fifteenths of a semitone made into notes, five octaves of them, at a
// track's tuning: the semitone around each note, its middle third whole
// and the third on either side half (nothing below C2's or over the top
// note's).
//
// `padded` is the fifteenths with PerSemitone zeros either side: what is
// outside them adds nothing (a zero added to a sum, none of them
// negative, leaves it as it is), and no place has to be asked whether it
// is inside.
std::array<double, 60> notesOfPadded(const double *padded, std::ptrdiff_t shift)
{
    std::array<double, 60> notes{};
    const double *const from = padded + static_cast<std::ptrdiff_t>(PerSemitone) + shift;
    for (std::size_t note = 0; note < 60; ++note) {
        const double *const own = from + note * PerSemitone;
        double value = 0.0;
        for (std::size_t j = 0; j < PerSemitone; ++j) {
            value += (j >= 5 && j < 10 ? 1.0 : 0.5) * own[j];
        }
        notes[note] = value;
    }
    return notes;
}

using PaddedFifteenths = std::array<double, Fifteenths + 2 * PerSemitone>;

PaddedFifteenths padded(const double *fifteenths)
{
    PaddedFifteenths values{};
    std::copy(fifteenths, fifteenths + Fifteenths, values.begin() + PerSemitone);
    return values;
}

std::array<double, 60> notesOf(const double *fifteenths, std::ptrdiff_t shift)
{
    return notesOfPadded(padded(fifteenths).data(), shift);
}

// Each key's score for a picture of the notes (summing to one) by Key 2's
// weights: the twelve major keys from C, then the twelve minor ones.
std::array<double, 24> profileScores(const std::array<double, 60> &picture)
{
    // Each key sees the picture with its own tonic first.
    std::array<double, 24> scores{};
    for (int minor = 0; minor < 2; ++minor) {
        const std::array<double, 60> &weights = minor == 1 ? MinorWeights : MajorWeights;
        for (int tonic = 0; tonic < 12; ++tonic) {
            double score = minor == 1 ? MinorBias : MajorBias;
            for (int octave = 0; octave < Octaves; ++octave) {
                for (int note = 0; note < 12; ++note) {
                    const double amount = picture[static_cast<std::size_t>(octave * 12 + (note + tonic) % 12)];
                    score += std::log1p(60.0 * amount) * weights[static_cast<std::size_t>(octave * 12 + note)];
                }
            }
            scores[static_cast<std::size_t>(minor * 12 + tonic)] = score;
        }
    }
    return scores;
}

// `values` divided by what they add up to (and a little more, so that
// nothing is divided by nothing).
template<std::size_t Size>
std::array<double, Size> shares(std::array<double, Size> values)
{
    double all = 0.0;
    for (const double value : values) {
        all += value;
    }
    for (double &value : values) {
        value /= all + 1e-9;
    }
    return values;
}

// How much of each fifteenth of a semitone a stretch of audio has, from
// C2 up five octaves, frame by frame: each a second and a half long and
// a third of a second after the one before (see PeakReader), and every
// frame counted the same, loud or quiet, down to about a millionth of the
// loudest. And the same of the first and of the last 80 frames that count
// (half a minute), for how a track starts and ends. What is held is one
// frame of the audio, the sums, and the frames that may still turn out
// to be among the first or the last 80: 80 of them, 7.2 kB each, for most
// tracks; at most 80 for each power of two they are under the loudest
// frame.
class FifteenthsReader
{
public:
    // The frames at the start and at the end of a track read on their own.
    static constexpr std::size_t EdgeFrames = 80;

    explicit FifteenthsReader(double rateHz) : m_peaks(rateHz, FrameSamples, FrameStep) { m_byLoudness.reserve(QuietestCounted + 1); }

    void feed(const std::vector<double> &samples)
    {
        m_peaks.feed(samples, [this](const std::array<double, Fifteenths> &inFrame, double sum) { add(inFrame, sum); });
    }

    // Empty where there is nothing to read a key from: not one whole
    // frame of audio.
    std::optional<std::array<double, Fifteenths>> finish() const
    {
        if (m_frames == 0) {
            return std::nullopt;
        }
        // The quietest first, every time in the same order.
        std::vector<const Sums *> order;
        for (const Sums &sums : m_byLoudness) {
            order.push_back(&sums);
        }
        std::sort(order.begin(), order.end(), [](const Sums *a, const Sums *b) { return a->loudness < b->loudness; });
        std::array<double, Fifteenths> total{};
        for (const Sums *sums : order) {
            for (std::size_t i = 0; i < Fifteenths; ++i) {
                total[i] += sums->total[i];
            }
        }
        return total;
    }

    // The notes of the first and of the last frames that count, at the
    // track's tuning, added up (as single-precision numbers, frame by
    // frame, as Key 3 was trained on them).
    std::array<double, 60> startNotes(std::ptrdiff_t shift) const { return edgeNotes(m_first, shift, false); }
    std::array<double, 60> endNotes(std::ptrdiff_t shift) const { return edgeNotes(m_last, shift, true); }

private:
    // A frame that may be one of the first or the last that count: how
    // loud it is, how many frames at least as loud came after it, and
    // its share of each fifteenth.
    struct Listed {
        int loudness = 0;
        std::size_t later = 0;
        std::array<double, Fifteenths> shares{};
    };

    // A frame's peaks, `inFrame`, adding up to `sum`, added to the sums.
    void add(const std::array<double, Fifteenths> &inFrame, double sum)
    {
        ++m_frames;
        // Each frame counts as one, however loud, but not what is under
        // about a millionth of the loudest frame: numbers left over from
        // silence. How loud it is is the power of two its sum is under,
        // and frames are summed by that, so a frame that is too quiet
        // can still be left out when a louder one comes.
        if (!(sum > 0.0)) {
            return;
        }
        int loudness = 0;
        std::frexp(sum, &loudness);
        if (!m_byLoudness.empty() && loudness < m_loudest - QuietestCounted) {
            return;
        }
        if (m_byLoudness.empty() || loudness > m_loudest) {
            m_loudest = loudness;
            const auto tooQuiet = [&](const auto &each) { return each.loudness < m_loudest - QuietestCounted; };
            std::erase_if(m_byLoudness, tooQuiet);
            std::erase_if(m_first, tooQuiet);
            std::erase_if(m_last, tooQuiet);
        }
        auto sums = std::find_if(m_byLoudness.begin(), m_byLoudness.end(), [&](const Sums &each) { return each.loudness == loudness; });
        if (sums == m_byLoudness.end()) {
            m_byLoudness.push_back(Sums{loudness, {}});
            sums = std::prev(m_byLoudness.end());
        }
        for (std::size_t i = 0; i < Fifteenths; ++i) {
            sums->total[i] += inFrame[i] / sum;
        }
        // A frame is among the first that count unless EdgeFrames before
        // it are at least as loud: those count whenever it does. And it
        // stops being among the last once EdgeFrames that loud come after
        // it.
        const bool first = std::count_if(m_first.begin(), m_first.end(), [&](const Listed &each) { return each.loudness >= loudness; })
            < static_cast<std::ptrdiff_t>(EdgeFrames);
        for (Listed &each : m_last) {
            if (each.loudness <= loudness) {
                ++each.later;
            }
        }
        std::erase_if(m_last, [](const Listed &each) { return each.later >= EdgeFrames; });
        Listed frame{loudness, 0, {}};
        for (std::size_t i = 0; i < Fifteenths; ++i) {
            frame.shares[i] = inFrame[i] / sum;
        }
        if (first) {
            m_first.push_back(frame);
        }
        m_last.push_back(std::move(frame));
    }

    std::array<double, 60> edgeNotes(const std::vector<Listed> &listed, std::ptrdiff_t shift, bool fromEnd) const
    {
        // Every frame still listed counts; a frame none of whose peaks
        // falls on a note at this tuning is no frame of music.
        std::vector<std::array<float, 60>> frames;
        for (const Listed &each : listed) {
            const std::array<double, 60> notes = notesOf(each.shares.data(), shift);
            std::array<float, 60> rounded{};
            float all = 0.0f;
            for (std::size_t i = 0; i < 60; ++i) {
                rounded[i] = static_cast<float>(notes[i]);
                all += rounded[i];
            }
            if (all > 0.0f) {
                frames.push_back(rounded);
            }
        }
        const std::size_t count = std::min(frames.size(), EdgeFrames);
        const std::size_t from = fromEnd ? frames.size() - count : 0;
        std::array<double, 60> total{};
        for (std::size_t f = from; f < from + count; ++f) {
            for (std::size_t i = 0; i < 60; ++i) {
                total[i] += static_cast<double>(frames[f][i]);
            }
        }
        return total;
    }

    // The frames as loud as each other, to a power of two, summed.
    struct Sums {
        int loudness = 0;
        std::array<double, Fifteenths> total{};
    };
    // How many powers of two under the loudest frame one still counts.
    static constexpr int QuietestCounted = 20;

    PeakReader m_peaks;
    std::size_t m_frames = 0;
    // At most QuietestCounted + 1 of them.
    std::vector<Sums> m_byLoudness;
    int m_loudest = 0;
    // In order: frames that may be among the first that count, and
    // frames that may be among the last.
    std::vector<Listed> m_first;
    std::vector<Listed> m_last;
};

// The notes of the harmonic part in shorter frames (0.37 s long, 93 ms
// apart at 11 kHz), for the bass and the chords as they go by: per frame
// and per tuning a track can have (it is known only at the end), all the
// notes added up, and each pitch class over the five octaves and over
// the lowest two as a share of that, in single precision (a share, so
// that the level of the audio changes nothing). 1.6 kB a frame: some
// 1 MB a minute of audio.
class ChordReader
{
public:
    static constexpr std::size_t FrameSamples = 4096;
    static constexpr std::size_t FrameStep = 1024;
    // The tunings, -7 to 7 fifteenths, and per tuning a frame's twelve
    // pitch classes in all octaves, then in the lowest two.
    static constexpr std::size_t Tunings = PerSemitone;
    static constexpr std::size_t PerTuning = 24;
    static constexpr std::size_t PerFrame = Tunings * PerTuning;

    explicit ChordReader(double rateHz) : m_peaks(rateHz, FrameSamples, FrameStep) {}

    void feed(const std::vector<double> &samples)
    {
        m_peaks.feed(samples, [this](const std::array<double, Fifteenths> &inFrame, double) {
            const PaddedFifteenths frame = padded(inFrame.data());
            for (std::size_t t = 0; t < Tunings; ++t) {
                const std::array<double, 60> notes = notesOfPadded(frame.data(), static_cast<std::ptrdiff_t>(t) - 7);
                std::array<double, PerTuning> classes{};
                double all = 0.0;
                for (std::size_t pc = 0; pc < 12; ++pc) {
                    for (int octave = 0; octave < Octaves; ++octave) {
                        classes[pc] += notes[static_cast<std::size_t>(octave) * 12 + pc];
                    }
                    classes[12 + pc] = notes[pc] + notes[12 + pc];
                    all += classes[pc];
                }
                for (const double value : classes) {
                    m_values.push_back(all > 0.0 ? static_cast<float>(value / all) : 0.0f);
                }
                m_totals.push_back(all);
            }
        });
    }

    std::size_t frames() const { return m_values.size() / PerFrame; }
    // Frame `frame`'s twelve pitch classes in all octaves at tuning
    // `shift`, then the twelve in the lowest two, as shares of all its
    // notes.
    const float *at(std::size_t frame, std::ptrdiff_t shift) const
    {
        return m_values.data() + frame * PerFrame + static_cast<std::size_t>(shift + 7) * PerTuning;
    }
    // All of frame `frame`'s notes at tuning `shift`, added up.
    double total(std::size_t frame, std::ptrdiff_t shift) const { return m_totals[frame * Tunings + static_cast<std::size_t>(shift + 7)]; }

private:
    PeakReader m_peaks;
    std::vector<float> m_values;
    std::vector<double> m_totals;
};

// What the network hears: the thinned audio's spectrum in frames 0.74 s
// long, five a second, each in 120 bands two to a semitone from C2 to
// C7 (triangles in frequency, each adding up to one): what the bands add
// up to, and each band's share of that in single precision (a share, so
// that the level of the audio changes nothing). 488 bytes a frame, some
// 146 kB a minute of audio.
class BandReader
{
public:
    static constexpr std::size_t FrameSamples = 8192;
    // Of the 144 bands from half an octave under C2 up, the 120 heard.
    static constexpr std::size_t FirstBand = 12;
    static constexpr std::size_t Bands = 120;

    explicit BandReader(double rateHz)
        : m_audio(FrameSamples, static_cast<std::size_t>(roundHalfEven(rateHz / 5.0))), m_window(FrameSamples), m_re(FrameSamples),
          m_im(FrameSamples)
    {
        for (std::size_t i = 0; i < FrameSamples; ++i) {
            m_window[i] = 0.5 - 0.5 * std::cos(2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(FrameSamples - 1));
        }
        internal::prepare(m_twiddles, FrameSamples, false, true);
        // Kept in the order the transform reads it.
        m_window = internal::inButterflyOrder(m_window, m_twiddles);
        // The bins' frequencies as numpy's rfftfreq has them, and band
        // j's edges and middle a quarter tone apart.
        const std::size_t bins = FrameSamples / 2 + 1;
        const double perBin = 1.0 / (static_cast<double>(FrameSamples) * (1.0 / rateHz));
        const auto edge = [](std::size_t j) { return C2Hz * std::pow(2.0, (static_cast<double>(j) / 2.0 - 6.5) / 12.0); };
        m_lowestBin = bins;
        for (std::size_t band = 0; band < Bands; ++band) {
            const std::size_t j = FirstBand + band;
            const double lo = edge(j), mid = edge(j + 1), hi = edge(j + 2);
            std::vector<double> row(bins, 0.0);
            double all = 0.0;
            for (std::size_t k = 0; k < bins; ++k) {
                const double hz = static_cast<double>(k) * perBin;
                row[k] = std::max(0.0, std::min((hz - lo) / (mid - lo), (hi - hz) / (hi - mid)));
                all += row[k];
            }
            if (all == 0.0) {
                // A band narrower than a bin: the bin nearest its middle.
                std::size_t nearest = 0;
                for (std::size_t k = 1; k < bins; ++k) {
                    if (std::abs(static_cast<double>(k) * perBin - mid) < std::abs(static_cast<double>(nearest) * perBin - mid)) {
                        nearest = k;
                    }
                }
                row[nearest] = 1.0;
                all = 1.0;
            }
            std::size_t from = 0;
            while (row[from] == 0.0) {
                ++from;
            }
            std::size_t to = bins;
            while (row[to - 1] == 0.0) {
                --to;
            }
            m_from[band] = from;
            m_weights[band].clear();
            for (std::size_t k = from; k < to; ++k) {
                m_weights[band].push_back(row[k] / all);
            }
            m_lowestBin = std::min(m_lowestBin, from);
            m_highestBin = std::max(m_highestBin, to);
        }
        m_magnitude.resize(m_highestBin);
    }

    void feed(const std::vector<double> &samples)
    {
        m_audio.feed(samples, [&](const double *audio) { frame(audio); });
    }

    std::size_t frames() const { return m_sums.size(); }
    // Each band's share of what a frame's bands add up to.
    const float *bands(std::size_t frame) const { return m_bands.data() + frame * Bands; }
    // What a frame's bands add up to.
    double sum(std::size_t frame) const { return m_sums[frame]; }

private:
    void frame(const double *audio)
    {
        internal::transformRealRows(audio, m_window.data(), m_re.data(), m_im.data(), FrameSamples, m_twiddles, m_lowestBin,
                                    m_highestBin);
        for (std::size_t k = m_lowestBin; k < m_highestBin; ++k) {
            m_magnitude[k] = std::abs(std::complex<double>(m_re[k], m_im[k]));
        }
        std::array<double, Bands> values{};
        double sum = 0.0;
        for (std::size_t band = 0; band < Bands; ++band) {
            const std::vector<double> &weights = m_weights[band];
            for (std::size_t i = 0; i < weights.size(); ++i) {
                values[band] += m_magnitude[m_from[band] + i] * weights[i];
            }
            sum += values[band];
        }
        for (const double value : values) {
            m_bands.push_back(sum > 0.0 ? static_cast<float>(value / sum) : 0.0f);
        }
        m_sums.push_back(sum);
    }

    FrameAudio m_audio;
    std::vector<double> m_window;
    internal::Twiddles m_twiddles;
    std::vector<double> m_re;
    std::vector<double> m_im;
    std::vector<double> m_magnitude;
    // Per band, its first bin and the weights from there on.
    std::array<std::size_t, Bands> m_from{};
    std::array<std::vector<double>, Bands> m_weights;
    std::size_t m_lowestBin = 0;
    std::size_t m_highestBin = 0;
    std::vector<float> m_bands;
    std::vector<double> m_sums;
};

double elu(double x)
{
    return x > 0.0 ? x : std::expm1(x);
}

// One convolution layer of the network: `inChannels` channels in, eight
// out, a `kernel` by `kernel` square of weights in time and frequency.
// Each weight is kept twice over, as a pair (the two bands worked out side
// by side), in the order convolve() reads them: weights[tap * 8 + co],
// tap = (ci * kernel + dt) * kernel + df. Made once a track.
struct ConvolutionLayer
{
    static constexpr std::size_t Channels = 8;

    ConvolutionLayer(std::size_t inChannels, std::size_t kernel, const float *weightsIn, const float *biasIn)
        : inChannels(inChannels), kernel(kernel), weights(inChannels * kernel * kernel * Channels), bias(biasIn)
    {
        const std::size_t taps = inChannels * kernel * kernel;
        for (std::size_t co = 0; co < Channels; ++co) {
            for (std::size_t tap = 0; tap < taps; ++tap) {
                const double weight = static_cast<double>(weightsIn[co * taps + tap]);
                weights[tap * Channels + co] = internal::Pair{weight, weight};
            }
        }
    }

    std::size_t inChannels;
    std::size_t kernel;
    std::vector<internal::Pair> weights;
    const float *bias;
};

// One layer of the network: `in`, `layer.inChannels` channels of rows
// `inWidth` apart (time from `inStart`, frequency padded by
// `layer.kernel / 2` either side) convolved into the eight channels of
// `out` (time from `outStart`, `outRows` rows, rows `outWidth` apart,
// frequency padded by `outPad`). Rows outside the track are zero, as the
// padding of the next layer is.
void convolve(const std::vector<double> &in, std::ptrdiff_t inStart, std::size_t inRows, std::size_t inWidth, const ConvolutionLayer &layer,
              std::vector<double> &out, std::ptrdiff_t outStart, std::size_t outRows, std::size_t outWidth, std::size_t outPad,
              std::ptrdiff_t length)
{
    using internal::Pair;
    constexpr std::size_t Channels = ConvolutionLayer::Channels;
    constexpr std::size_t Width = BandReader::Bands;
    // Worked out four channels and four bands at a time, the sums held
    // in registers while every weight is added in (in the same order for
    // each value as one at a time: the bias, then by input channel, time
    // and band), each weight read once as a pair of doubles.
    constexpr std::size_t Outs = 4;
    constexpr std::size_t Across = 4;
    static_assert(Channels % Outs == 0 && Width % Across == 0);
    const std::size_t inChannels = layer.inChannels;
    const std::size_t kernel = layer.kernel;
    const float *const bias = layer.bias;
    const auto half = static_cast<std::ptrdiff_t>(kernel / 2);
    out.assign(Channels * outRows * outWidth, 0.0);
    for (std::size_t row = 0; row < outRows; ++row) {
        const std::ptrdiff_t t = outStart + static_cast<std::ptrdiff_t>(row);
        if (t < 0 || t >= length) {
            continue;
        }
        const double *const rowsFrom = in.data() + static_cast<std::size_t>(t - half - inStart) * inWidth;
        for (std::size_t co0 = 0; co0 < Channels; co0 += Outs) {
            for (std::size_t f = 0; f < Width; f += Across) {
                // Eight sums, named one by one so that they stay in
                // registers: sumOP is channel co0 + O, bands f + 2P and
                // f + 2P + 1.
                const auto biasPair = [&](std::size_t o) {
                    const double b = static_cast<double>(bias[co0 + o]);
                    return Pair{b, b};
                };
                Pair sum00 = biasPair(0), sum01 = biasPair(0);
                Pair sum10 = biasPair(1), sum11 = biasPair(1);
                Pair sum20 = biasPair(2), sum21 = biasPair(2);
                Pair sum30 = biasPair(3), sum31 = biasPair(3);
                const Pair *w = layer.weights.data() + co0;
                for (std::size_t ci = 0; ci < inChannels; ++ci) {
                    for (std::size_t dt = 0; dt < kernel; ++dt) {
                        const double *const line = rowsFrom + (ci * inRows + dt) * inWidth + f;
                        for (std::size_t df = 0; df < kernel; ++df, w += Channels) {
                            const Pair from0 = internal::pairAt(line + df);
                            const Pair from1 = internal::pairAt(line + df + 2);
                            sum00 = sum00 + w[0] * from0;
                            sum01 = sum01 + w[0] * from1;
                            sum10 = sum10 + w[1] * from0;
                            sum11 = sum11 + w[1] * from1;
                            sum20 = sum20 + w[2] * from0;
                            sum21 = sum21 + w[2] * from1;
                            sum30 = sum30 + w[3] * from0;
                            sum31 = sum31 + w[3] * from1;
                        }
                    }
                }
                const Pair sum[Outs][Across / 2] = {{sum00, sum01}, {sum10, sum11}, {sum20, sum21}, {sum30, sum31}};
                for (std::size_t o = 0; o < Outs; ++o) {
                    double *const to = out.data() + ((co0 + o) * outRows + row) * outWidth + outPad + f;
                    for (std::size_t p = 0; p < Across / 2; ++p) {
                        double values[2];
                        internal::putPair(values, sum[o][p]);
                        to[2 * p] = elu(values[0]);
                        to[2 * p + 1] = elu(values[1]);
                    }
                }
            }
        }
    }
}

// The network's log probability of each key (the twelve major keys from
// C, then the twelve minor ones) for the bands of a whole track: five
// convolutions in time and frequency, two dense layers on each frame, the
// mean over the frames. Worked out a stretch of 64 frames at a time, with
// the six frames either side the convolutions reach, so that what is held
// does not grow with the track.
std::array<double, 24> networkOf(const BandReader &bands)
{
    using namespace internal::keyweights;
    constexpr std::size_t Width = BandReader::Bands;
    constexpr std::size_t Channels = 8;
    constexpr std::size_t Hidden = 48;
    constexpr std::size_t Stretch = 64;
    constexpr std::ptrdiff_t Reach = 6;
    const std::size_t count = bands.frames();
    const auto length = static_cast<std::ptrdiff_t>(count);
    std::array<double, 24> logProbability{};
    if (count == 0) {
        logProbability.fill(-std::log(24.0));
        return logProbability;
    }
    // Every frame heard as loud as the loudest one is loud, and what is
    // under a millionth of it as silence.
    double loudest = 0.0;
    for (std::size_t f = 0; f < count; ++f) {
        loudest = std::max(loudest, bands.sum(f));
    }
    const double scale = loudest > 0.0 ? TrainedLoudest / loudest : 0.0;
    const double floor = std::ldexp(loudest, -20);
    // Dense layer 1 turned around, so that the loop over its outputs is
    // the inner one.
    std::vector<double> dense1(Channels * Width * Hidden);
    for (std::size_t o = 0; o < Hidden; ++o) {
        for (std::size_t i = 0; i < Channels * Width; ++i) {
            dense1[i * Hidden + o] = static_cast<double>(Dense1Weights[o * Channels * Width + i]);
        }
    }
    const ConvolutionLayer conv1(1, 5, Conv1Weights.data(), Conv1Bias.data());
    const ConvolutionLayer conv2(Channels, 3, Conv2Weights.data(), Conv2Bias.data());
    const ConvolutionLayer conv3(Channels, 3, Conv3Weights.data(), Conv3Bias.data());
    const ConvolutionLayer conv4(Channels, 3, Conv4Weights.data(), Conv4Bias.data());
    const ConvolutionLayer conv5(Channels, 3, Conv5Weights.data(), Conv5Bias.data());
    std::array<double, 24> total{};
    std::vector<double> input, first, second;
    for (std::size_t start = 0; start < count; start += Stretch) {
        internal::checkCancelled();
        const auto t0 = static_cast<std::ptrdiff_t>(start);
        const auto t1 = static_cast<std::ptrdiff_t>(std::min(count, start + Stretch));
        const auto rows = [&](std::ptrdiff_t reach) { return static_cast<std::size_t>(t1 - t0 + 2 * reach); };
        // The input, frequency padded by two either side.
        const std::size_t inputWidth = Width + 4;
        input.assign(rows(Reach) * inputWidth, 0.0);
        for (std::size_t row = 0; row < rows(Reach); ++row) {
            const std::ptrdiff_t t = t0 - Reach + static_cast<std::ptrdiff_t>(row);
            if (t < 0 || t >= length) {
                continue;
            }
            const auto f = static_cast<std::size_t>(t);
            const bool heard = bands.sum(f) > 0.0 && !(bands.sum(f) < floor);
            const double frameLevel = bands.sum(f) * scale;
            const float *const from = bands.bands(f);
            for (std::size_t b = 0; b < Width; ++b) {
                const double level = heard ? std::log1p(1000.0 * (static_cast<double>(from[b]) * frameLevel)) : 0.0;
                input[row * inputWidth + 2 + b] = (level - InputMean) / InputSpread;
            }
        }
        convolve(input, t0 - Reach, rows(Reach), inputWidth, conv1, first, t0 - 4, rows(4), Width + 2, 1, length);
        convolve(first, t0 - 4, rows(4), Width + 2, conv2, second, t0 - 3, rows(3), Width + 2, 1, length);
        convolve(second, t0 - 3, rows(3), Width + 2, conv3, first, t0 - 2, rows(2), Width + 2, 1, length);
        convolve(first, t0 - 2, rows(2), Width + 2, conv4, second, t0 - 1, rows(1), Width + 2, 1, length);
        convolve(second, t0 - 1, rows(1), Width + 2, conv5, first, t0, rows(0), Width, 0, length);
        const std::size_t frames = rows(0);
        for (std::size_t row = 0; row < frames; ++row) {
            std::array<double, Hidden> hidden{};
            for (std::size_t o = 0; o < Hidden; ++o) {
                hidden[o] = static_cast<double>(Dense1Bias[o]);
            }
            for (std::size_t c = 0; c < Channels; ++c) {
                const double *const line = first.data() + (c * frames + row) * Width;
                for (std::size_t f = 0; f < Width; ++f) {
                    const double value = line[f];
                    const double *const weights = dense1.data() + (c * Width + f) * Hidden;
                    for (std::size_t o = 0; o < Hidden; ++o) {
                        hidden[o] += weights[o] * value;
                    }
                }
            }
            for (double &value : hidden) {
                value = elu(value);
            }
            for (std::size_t k = 0; k < 24; ++k) {
                double value = static_cast<double>(Dense2Bias[k]);
                for (std::size_t o = 0; o < Hidden; ++o) {
                    value += static_cast<double>(Dense2Weights[k * Hidden + o]) * hidden[o];
                }
                total[k] += value;
            }
        }
    }
    double highest = -std::numeric_limits<double>::infinity();
    for (double &value : total) {
        value /= static_cast<double>(count);
        highest = std::max(highest, value);
    }
    double all = 0.0;
    for (const double value : total) {
        all += std::exp(value - highest);
    }
    const double logAll = highest + std::log(all);
    for (std::size_t k = 0; k < 24; ++k) {
        logProbability[k] = total[k] - logAll;
    }
    return logProbability;
}

// What Key 3 decides with, and what it decided.
struct KeyDecision {
    // Key 2's picture of the notes, summing to one; empty where there is
    // no key to read.
    std::optional<std::array<double, 60>> picture;
    // Per key (the twelve major keys from C, then the twelve minor
    // ones): Key 2's score, the network's log probability, Key 3's score.
    std::array<double, 24> profile{};
    std::array<double, 24> network{};
    std::array<double, 24> scores{};
};

// What is read of a whole track for the keys to be weighed by.
struct TrackFeatures {
    // Key 2's scores of the whole track, and of its first and last frames.
    std::array<double, 24> profile{}, profileStart{}, profileEnd{};
    // Key 2's picture, the octaves added up.
    std::array<double, 12> pitchClasses{};
    // The bass: its pitch classes on the beats, and in every frame.
    std::array<double, 12> bassOnBeats{}, bass{};
    // The share of frames each triad is held in: all, the first, the last.
    std::array<double, 24> triads{}, triadsStart{}, triadsEnd{};
    // How often the track goes from one held triad to another, as a share.
    std::array<std::array<double, 24>, 24> changes{};
};

// The triads, as a pitch class's share of each when it is in it, less
// the mean: the twelve major ones from C, then the twelve minor ones.
double triadWeight(std::size_t triad, std::size_t pitchClass)
{
    const std::size_t tonic = triad % 12;
    const std::size_t third = triad < 12 ? 4 : 3;
    const std::size_t above = (pitchClass + 12 - tonic) % 12;
    return above == 0 || above == third || above == 7 ? 0.75 : -0.25;
}

// The value a share `q` of `sorted` is under, between the two nearest as
// numpy's linear quantile has it.
double quantile(const std::vector<double> &sorted, double q)
{
    if (sorted.empty()) {
        return 0.0;
    }
    const double at = static_cast<double>(sorted.size() - 1) * q;
    const double under = std::floor(at);
    const double part = at - under;
    const auto i = static_cast<std::size_t>(under);
    const double a = sorted[i];
    const double b = sorted[std::min(i + 1, sorted.size() - 1)];
    const double apart = b - a;
    return part >= 0.5 ? b - apart * (1.0 - part) : a + apart * part;
}

// The bass, the triads held and the changes between them, from the
// chord frames at the track's tuning and the energy struck at each
// Separator frame.
void readChords(const ChordReader &chords, std::ptrdiff_t shift, const std::vector<double> &struck, TrackFeatures &features)
{
    const std::size_t count = chords.frames();
    // A frame counts when it has more than a thousandth of the notes the
    // loudest frames have (but for the loudest twentieth).
    std::vector<double> all(count, 0.0);
    for (std::size_t f = 0; f < count; ++f) {
        all[f] = chords.total(f, shift);
    }
    std::vector<double> sorted = all;
    std::sort(sorted.begin(), sorted.end());
    const double counted = 1e-3 * quantile(sorted, 0.95);
    // Where beats are struck: the rise of the energy struck, on a log
    // scale, the largest within two Separator frames of a chord frame's
    // middle. Relative to the loudest, so that the level changes nothing.
    double loudestStruck = 0.0;
    for (const double energy : struck) {
        loudestStruck = std::max(loudestStruck, energy);
    }
    std::vector<double> rise(struck.size(), 0.0);
    if (loudestStruck > 0.0) {
        const double nothing = 1e-9 * loudestStruck / internal::keyweights::TrainedLoudestStruck;
        for (std::size_t j = 1; j < struck.size(); ++j) {
            rise[j] = std::max(0.0, std::log(struck[j] + nothing) - std::log(struck[j - 1] + nothing));
        }
    }
    std::vector<std::array<double, 12>> classes(count);
    std::array<double, 12> bass{}, bassOnBeats{};
    for (std::size_t f = 0; f < count; ++f) {
        const float *const at = chords.at(f, shift);
        const bool on = all[f] > counted;
        classes[f].fill(0.0);
        if (on) {
            for (std::size_t pc = 0; pc < 12; ++pc) {
                classes[f][pc] = static_cast<double>(at[pc]);
            }
        }
        double low = 0.0;
        for (std::size_t pc = 0; pc < 12; ++pc) {
            low += static_cast<double>(at[12 + pc]);
        }
        if (!(on && low > 0.05)) {
            continue;
        }
        const std::size_t middle = 4 * f + 8;
        double beat = 0.0;
        if (middle - 2 < rise.size()) {
            for (std::size_t j = middle - 2; j < std::min(middle + 3, rise.size()); ++j) {
                beat = std::max(beat, rise[j]);
            }
        }
        for (std::size_t pc = 0; pc < 12; ++pc) {
            const double share = static_cast<double>(at[12 + pc]) / low;
            bass[pc] += share;
            bassOnBeats[pc] += share * beat;
        }
    }
    features.bass = shares(bass);
    features.bassOnBeats = shares(bassOnBeats);
    // The triad each frame is nearest to, the frames around it (half a
    // second) taken with it; none where too little is there.
    std::vector<int> triad(count, -1);
    for (std::size_t f = 0; f < count; ++f) {
        std::array<double, 12> smooth{};
        for (std::size_t pc = 0; pc < 12; ++pc) {
            for (std::ptrdiff_t d = -2; d <= 2; ++d) {
                const std::ptrdiff_t g = static_cast<std::ptrdiff_t>(f) + d;
                if (g >= 0 && g < static_cast<std::ptrdiff_t>(count)) {
                    smooth[pc] += classes[static_cast<std::size_t>(g)][pc] * 0.2;
                }
            }
        }
        double there = 0.0;
        for (const double value : smooth) {
            there += value;
        }
        if (there < 0.5) {
            continue;
        }
        double best = -std::numeric_limits<double>::infinity();
        for (std::size_t c = 0; c < 24; ++c) {
            double score = 0.0;
            for (std::size_t pc = 0; pc < 12; ++pc) {
                score += smooth[pc] * triadWeight(c, pc);
            }
            if (score > best) {
                best = score;
                triad[f] = static_cast<int>(c);
            }
        }
    }
    std::vector<std::size_t> held;
    for (std::size_t f = 0; f < count; ++f) {
        if (triad[f] >= 0) {
            held.push_back(f);
        }
    }
    const auto histogram = [&](std::size_t from, std::size_t to) {
        std::array<double, 24> share{};
        for (std::size_t i = from; i < to; ++i) {
            share[static_cast<std::size_t>(triad[held[i]])] += 1.0;
        }
        for (double &value : share) {
            value /= std::max<double>(1.0, static_cast<double>(to - from));
        }
        return share;
    };
    constexpr std::size_t EdgeFrames = 108;
    features.triads = histogram(0, held.size());
    features.triadsStart = histogram(0, std::min(held.size(), EdgeFrames));
    features.triadsEnd = histogram(held.size() - std::min(held.size(), EdgeFrames), held.size());
    // A triad held for three frames or more, then another.
    std::array<std::array<double, 24>, 24> changes{};
    int previous = -1;
    double changed = 0.0;
    for (std::size_t from = 0; from < count;) {
        std::size_t to = from + 1;
        while (to < count && triad[to] == triad[from]) {
            ++to;
        }
        if (triad[from] >= 0 && to - from >= 3) {
            if (previous >= 0 && previous != triad[from]) {
                changes[static_cast<std::size_t>(previous)][static_cast<std::size_t>(triad[from])] += 1.0;
                changed += 1.0;
            }
            previous = triad[from];
        }
        from = to;
    }
    for (auto &row : changes) {
        for (double &value : row) {
            value /= std::max(1.0, changed);
        }
    }
    features.changes = changes;
}

// Key 3's score for each key: a weighing of what was read of the track
// (Key 2's scores, the triads, the bass, how the track starts and ends,
// the changes between chords, the network), z-scored and weighed by what
// was fitted on the tuning halves of the three sets.
std::array<double, 24> keyScores(const TrackFeatures &features, const std::array<double, 24> &network)
{
    using namespace internal::keyweights;
    std::array<double, 24> scores{};
    double pitchClasses = 0.0;
    for (const double value : features.pitchClasses) {
        pitchClasses += value;
    }
    for (std::size_t c = 0; c < 24; ++c) {
        const std::size_t t = c % 12;
        const double minor = c >= 12 ? 1.0 : 0.0;
        const auto pc = [&](std::size_t i) { return features.pitchClasses[(t + i) % 12] / (pitchClasses + 1e-9); };
        const std::size_t dominant = (t + 7) % 12;
        const std::size_t subdominant = (t + 5) % 12 + (c >= 12 ? 12 : 0);
        double into = 0.0, outOf = 0.0;
        for (std::size_t a = 0; a < 24; ++a) {
            into += features.changes[a][c];
        }
        for (std::size_t b = 0; b < 24; ++b) {
            outOf += features.changes[c][b];
        }
        const std::array<double, 19> read{
            features.profile[c],     minor,          features.triads[c],          features.triadsStart[c],     features.triadsEnd[c],
            features.bassOnBeats[t], features.bass[t], features.bassOnBeats[dominant], features.profileStart[c], features.profileEnd[c],
            pc(11),                  pc(10),         pc(0),                       pc(5),                       pc(7),
            features.changes[dominant][c], features.changes[subdominant][c], into, outOf,
        };
        // Every value but the minor bias has a weight for major keys and
        // one for minor keys; the network's last.
        std::array<double, 38> x{};
        std::size_t n = 0;
        for (std::size_t i = 0; i < read.size(); ++i) {
            if (i != 1) {
                x[n++] = read[i] * (1.0 - minor);
            }
        }
        for (const double value : read) {
            x[n++] = value * minor;
        }
        x[n] = network[c];
        double score = 0.0;
        for (std::size_t i = 0; i < x.size(); ++i) {
            score += (x[i] - RerankMean[i]) / RerankSpread[i] * RerankWeights[i];
        }
        scores[c] = score;
    }
    return scores;
}

// What Key 3 hears of a track, read as the track comes: feed() its audio
// in pieces, in order, then finish(). The audio thinned; its spectrum in
// bands for the network; its harmonic part, and the fifteenths and the
// chords of that, a piece at a time. What is held grows with the track:
// some 1.1 MB a minute (the chord frames most of it, see ChordReader and
// BandReader), on top of some 2.5 MB however long the track is (see
// Separator and FifteenthsReader); up to twice the 1.1 MB a minute while
// the stores grow (measured, the whole process at 44.1 kHz: 14 MB for
// four minutes, 179 MB for 73).
class KeyReader
{
public:
    // `sampleRateHz` is KeyLowestSampleRateHz at the least.
    explicit KeyReader(int sampleRateHz)
        : m_thinner(sampleRateHz), m_bands(m_thinner.rate()), m_separator(m_thinner.rate()), m_reader(m_thinner.rate()),
          m_chords(m_thinner.rate())
    {
    }

    void feed(std::span<const float> samples)
    {
        // A piece at a time, so that what is held for a whole track
        // given at once is no more than for one given in pieces.
        for (std::size_t from = 0; from < samples.size(); from += Piece) {
            internal::checkCancelled();
            m_thinned.clear();
            m_harmonic.clear();
            m_thinner.thin(samples.subspan(from, std::min(Piece, samples.size() - from)), m_thinned);
            m_bands.feed(m_thinned);
            m_separator.feed(m_thinned, m_harmonic);
            m_reader.feed(m_harmonic);
            m_chords.feed(m_harmonic);
        }
    }

    KeyDecision finish()
    {
        m_harmonic.clear();
        m_separator.finish(m_harmonic);
        internal::checkCancelled();
        m_reader.feed(m_harmonic);
        m_chords.feed(m_harmonic);
        KeyDecision decision;
        internal::checkCancelled();
        const std::optional<std::array<double, Fifteenths>> fifteenths = m_reader.finish();
        internal::checkCancelled();
        if (!fifteenths) {
            return decision;
        }
        const std::ptrdiff_t shift = tuningShift(*fifteenths);
        const std::array<double, 60> notes = notesOf(fifteenths->data(), shift);
        double all = 0.0;
        for (const double value : notes) {
            all += value;
        }
        if (!(all > 0.0)) {
            return decision;
        }
        const std::array<double, 60> picture = shares(notes);
        decision.picture = picture;
        TrackFeatures features;
        features.profile = profileScores(picture);
        // The first and last frames' notes are taken as shares twice, as
        // they were when the weights were fitted.
        features.profileStart = profileScores(shares(shares(m_reader.startNotes(shift))));
        features.profileEnd = profileScores(shares(shares(m_reader.endNotes(shift))));
        for (std::size_t i = 0; i < 60; ++i) {
            features.pitchClasses[i % 12] += picture[i];
        }
        internal::checkCancelled();
        readChords(m_chords, shift, m_separator.struckEnergy(), features);
        decision.profile = features.profile;
        internal::checkCancelled();
        decision.network = networkOf(m_bands);
        decision.scores = keyScores(features, decision.network);
        return decision;
    }

private:
    static constexpr std::size_t Piece = 16384;
    Thinner m_thinner;
    BandReader m_bands;
    Separator m_separator;
    FifteenthsReader m_reader;
    ChordReader m_chords;
    std::vector<double> m_thinned;
    std::vector<double> m_harmonic;
};

}  // namespace

std::string keyName(MusicalKey key)
{
    static constexpr std::array<const char *, 12> Names{"C", "Db", "D", "Eb", "E", "F", "F#", "G", "Ab", "A", "Bb", "B"};
    const int tonic = ((static_cast<int>(key.tonic) % 12) + 12) % 12;
    return std::string(Names[static_cast<std::size_t>(tonic)]) + (key.mode == Mode::Minor ? "m" : "");
}

namespace
{

// The key Key 3 decided on.
KeyAnalysis keyOf(const KeyDecision &decision)
{
    KeyAnalysis analysis;
    if (!decision.picture) {
        return analysis;
    }
    const std::array<double, 24> &scores = decision.scores;
    // The first of the best, should two tie.
    const auto top = static_cast<std::size_t>(std::max_element(scores.begin(), scores.end()) - scores.begin());
    const double best = scores[top];
    double second = -std::numeric_limits<double>::infinity();
    for (std::size_t i = 0; i < scores.size(); ++i) {
        if (i != top) {
            second = std::max(second, scores[i]);
        }
    }
    analysis.key = MusicalKey{static_cast<PitchClass>(top % 12), top >= 12 ? Mode::Minor : Mode::Major};
    analysis.pitchProfile = *decision.picture;
    analysis.margin = best - second;
    return analysis;
}

}  // namespace

bool KeyAnalysis::isValid() const
{
    return error == AnalysisError::None;
}

bool MusicalKey::operator==(const MusicalKey &other) const = default;

bool isKeySampleRateSupported(int sampleRateHz)
{
    return sampleRateHz >= KeyLowestSampleRateHz;
}

class KeyAnalyzer::State
{
public:
    explicit State(int sampleRateHz) : hasRate(sampleRateHz > 0)
    {
        if (isKeySampleRateSupported(sampleRateHz)) {
            reader.emplace(sampleRateHz);
        }
    }
    // Empty where the sample rate is too low.
    std::optional<KeyReader> reader;
    // False where what was given as the sample rate is none (0, or less).
    bool hasRate;
    bool any = false;
};

KeyAnalyzer::KeyAnalyzer(int sampleRateHz) : m_state(std::make_unique<State>(sampleRateHz)) {}

KeyAnalyzer::~KeyAnalyzer() = default;
KeyAnalyzer::KeyAnalyzer(KeyAnalyzer &&other) noexcept
    : m_state(std::move(other.m_state))
    , m_cancelled(other.m_cancelled.load(std::memory_order_relaxed))
{
}
KeyAnalyzer &KeyAnalyzer::operator=(KeyAnalyzer &&other) noexcept
{
    m_state = std::move(other.m_state);
    m_cancelled.store(other.m_cancelled.load(std::memory_order_relaxed), std::memory_order_relaxed);
    return *this;
}

void KeyAnalyzer::cancel() noexcept
{
    m_cancelled.store(true, std::memory_order_relaxed);
}

void KeyAnalyzer::feed(std::span<const float> samples)
{
    if (m_state && !samples.empty()) {
        m_state->any = true;
        if (m_state->reader) {
            // Cancelled, the reading is let go of at once.
            if (!internal::runUnlessCancelled(m_cancelled, [&] { m_state->reader->feed(samples); })) {
                m_state.reset();
            }
        }
    }
}

KeyAnalysis KeyAnalyzer::finish()
{
    KeyAnalysis analysis;
    if (m_cancelled.load(std::memory_order_relaxed)) {
        analysis.error = AnalysisError::Cancelled;
    } else if (!m_state) {
        analysis.error = AnalysisError::AlreadyFinished;
    } else if (!m_state->hasRate) {
        analysis.error = AnalysisError::NoSampleRate;
    } else if (!m_state->any) {
        analysis.error = AnalysisError::NoSamples;
    } else if (!m_state->reader) {
        analysis.error = AnalysisError::SampleRateTooLow;
    } else if (!internal::runUnlessCancelled(m_cancelled, [&] { analysis = keyOf(m_state->reader->finish()); })) {
        analysis = KeyAnalysis{};
        analysis.error = AnalysisError::Cancelled;
    }
    m_state.reset();
    return analysis;
}

KeyAnalysis analyzeKey(std::span<const float> samples, int sampleRateHz, std::stop_token stop)
{
    KeyAnalyzer analyzer(sampleRateHz);
    // Run at once where the stop was requested already.
    const std::stop_callback cancelOnStop(stop, [&analyzer] { analyzer.cancel(); });
    analyzer.feed(samples);
    return analyzer.finish();
}

}  // namespace musicanalyze
