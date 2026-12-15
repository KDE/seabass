// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#include "musicanalyze/key.hpp"

#include "transform.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <numbers>
#include <optional>
#include <span>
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
    double process(double x)
    {
        const double y = m_b0 * x + m_z1;
        m_z1 = m_b1 * x - m_a1 * y + m_z2;
        m_z2 = m_b0 * x - m_a2 * y;
        // After the sound stops the state would shrink for ever without
        // reaching zero, and arithmetic on numbers that small is many
        // times slower: digital silence would be the slowest part of a
        // track. Far below anything that counts, it is zero.
        if (std::abs(m_z1) < Negligible) {
            m_z1 = 0.0;
        }
        if (std::abs(m_z2) < Negligible) {
            m_z2 = 0.0;
        }
        return y;
    }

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
        // The filters in the loop's own hands while it runs: left in
        // the object, every sample kept would have to be taken for a
        // change to them. And the samples kept are counted down to, not
        // asked for with a division each.
        std::array<LowPass, 4> sections = m_sections;
        std::size_t untilKept = m_untilKept;
        const bool thinned = m_step > 1;
        for (const float sample : samples) {
            // A sample that is no number (a decoder's slip) is silence.
            double x = std::isfinite(sample) ? static_cast<double>(sample) : 0.0;
            if (thinned) {
                for (LowPass &section : sections) {
                    x = section.process(x);
                }
            }
            if (untilKept == 0) {
                untilKept = m_step;
                kept.push_back(x);
            }
            --untilKept;
        }
        m_sections = sections;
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

// The value at the middle of `window` (Span values, in order) once
// `gone` has been replaced by `come`: the window kept in order by
// moving the new value to its place, where sorting the window again
// would take many more steps.
template<std::size_t Span>
void replaceInOrder(std::array<double, Span> &window, double gone, double come)
{
    std::size_t i = 0;
    while (i + 1 < Span && window[i] != gone) {
        ++i;
    }
    while (i + 1 < Span && window[i + 1] < come) {
        window[i] = window[i + 1];
        ++i;
    }
    while (i > 0 && window[i - 1] > come) {
        window[i] = window[i - 1];
        --i;
    }
    window[i] = come;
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
        }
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
};

// How much of each fifteenth of a semitone a stretch of audio has, from
// C2 up five octaves, frame by frame: each a second and a half long and
// a third of a second after the one before, the peaks of its spectrum,
// each at its true frequency (a parabola through the peak and its
// neighbors on a log scale), gathered into fifteenths, and every frame
// counted the same, loud or quiet, down to about a millionth of the
// loudest. What is held is one frame of the audio and the sums.
class FifteenthsReader
{
public:
    explicit FifteenthsReader(double rateHz)
        : m_binHz(rateHz / static_cast<double>(FrameSamples)), m_window(FrameSamples), m_re(FrameSamples), m_im(FrameSamples)
    {
        const auto firstBinAt = [&](double hz) { return static_cast<std::size_t>(std::ceil(hz / m_binHz)); };
        m_low = std::max<std::size_t>(firstBinAt(m_c2 * std::pow(2.0, -0.5 / 12.0)), 2);
        m_high = std::min(firstBinAt(m_c2 * 32.0 * std::pow(2.0, 0.5 / 12.0)), FrameSamples / 2 - 1);
        for (std::size_t i = 0; i < FrameSamples; ++i) {
            m_window[i] = 0.5 - 0.5 * std::cos(2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(FrameSamples - 1));
        }
        internal::prepare(m_twiddles, FrameSamples, false, true);
        m_magnitude.resize(m_high + 2);
        m_audio.reserve(FrameSamples);
        m_byLoudness.reserve(QuietestCounted + 1);
    }

    void feed(const std::vector<double> &samples)
    {
        if (m_high <= m_low) {
            return;
        }
        for (const double sample : samples) {
            m_audio.push_back(sample);
            if (m_audio.size() == FrameSamples) {
                frame();
                m_audio.erase(m_audio.begin(), m_audio.begin() + FrameStep);
            }
        }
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

private:
    // The frame that m_audio holds, added to the sums.
    void frame()
    {
        // Into the order the transform's butterflies want, real parts
        // and imaginary parts (none) in rows of their own.
        const std::uint32_t *const order = m_twiddles.order.data();
        for (std::size_t i = 0; i < FrameSamples; ++i) {
            m_re[i] = m_audio[order[i]] * m_window[order[i]];
        }
        std::fill(m_im.begin(), m_im.end(), 0.0);
        internal::transformRows(m_re.data(), m_im.data(), FrameSamples, m_twiddles);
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
            const double fifteenth = std::floor(180.0 * std::log2(hz / m_c2) + 7.5);
            if (fifteenth >= 0.0 && fifteenth < static_cast<double>(Fifteenths)) {
                m_inFrame[static_cast<std::size_t>(fifteenth)] += here;
                sum += here;
            }
        }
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
            std::erase_if(m_byLoudness, [&](const Sums &sums) { return sums.loudness < m_loudest - QuietestCounted; });
        }
        auto sums = std::find_if(m_byLoudness.begin(), m_byLoudness.end(), [&](const Sums &each) { return each.loudness == loudness; });
        if (sums == m_byLoudness.end()) {
            m_byLoudness.push_back(Sums{loudness, {}});
            sums = std::prev(m_byLoudness.end());
        }
        for (std::size_t i = 0; i < Fifteenths; ++i) {
            sums->total[i] += m_inFrame[i] / sum;
        }
    }

    // The frames as loud as each other, to a power of two, summed.
    struct Sums {
        int loudness = 0;
        std::array<double, Fifteenths> total{};
    };
    // How many powers of two under the loudest frame one still counts.
    static constexpr int QuietestCounted = 20;

    double m_binHz;
    // C2, the lowest note read.
    double m_c2 = 440.0 * std::pow(2.0, -33.0 / 12.0);
    std::size_t m_low = 0;
    std::size_t m_high = 0;
    std::vector<double> m_window;
    internal::Twiddles m_twiddles;
    // The frame being transformed.
    std::vector<double> m_re;
    std::vector<double> m_im;
    std::vector<double> m_magnitude;
    std::array<double, Fifteenths> m_inFrame{};
    // The audio from the start of the next frame on.
    std::vector<double> m_audio;
    std::size_t m_frames = 0;
    // At most QuietestCounted + 1 of them.
    std::vector<Sums> m_byLoudness;
    int m_loudest = 0;
};

// How much of each fifteenth of a semitone a track has, read as the
// track comes: feed() its audio in pieces, in order, then finish(). The
// audio thinned, its harmonic part, and the fifteenths of that, a piece
// at a time; what is held meanwhile does not grow with the track (see
// Separator and FifteenthsReader): some 1.3 MB, 1.4 MB at 8 kHz, the
// same for an hour of audio as for a minute.
class KeyReader
{
public:
    // `sampleRateHz` is KeyLowestSampleRateHz at the least.
    explicit KeyReader(int sampleRateHz) : m_thinner(sampleRateHz), m_separator(m_thinner.rate()), m_reader(m_thinner.rate())
    {
    }

    void feed(std::span<const float> samples)
    {
        // A piece at a time, so that what is held for a whole track
        // given at once is no more than for one given in pieces.
        for (std::size_t from = 0; from < samples.size(); from += Piece) {
            m_thinned.clear();
            m_harmonic.clear();
            m_thinner.thin(samples.subspan(from, std::min(Piece, samples.size() - from)), m_thinned);
            m_separator.feed(m_thinned, m_harmonic);
            m_reader.feed(m_harmonic);
        }
    }

    std::optional<std::array<double, Fifteenths>> finish()
    {
        m_harmonic.clear();
        m_separator.finish(m_harmonic);
        m_reader.feed(m_harmonic);
        return m_reader.finish();
    }

private:
    static constexpr std::size_t Piece = 16384;
    Thinner m_thinner;
    Separator m_separator;
    FifteenthsReader m_reader;
    std::vector<double> m_thinned;
    std::vector<double> m_harmonic;
};

}  // namespace

std::string keyName(MusicalKey key)
{
    static constexpr std::array<const char *, 12> Names{"C", "Db", "D", "Eb", "E", "F", "F#", "G", "Ab", "A", "Bb", "B"};
    const int tonic = ((key.tonic % 12) + 12) % 12;
    return std::string(Names[static_cast<std::size_t>(tonic)]) + (key.minor ? "m" : "");
}

namespace
{

// The fifteenths of a semitone made into notes: how much of each note
// there is in each of five octaves.
std::optional<std::array<double, 60>> pictureOf(const std::optional<std::array<double, Fifteenths>> &fifteenths)
{
    if (!fifteenths) {
        return std::nullopt;
    }
    // Where the track is tuned, to a fifteenth of a semitone (6.7 cents):
    // the mean of where in its semitone each fifteenth lies, as an angle
    // around the semitone, weighed by how much it has. Concert pitch is
    // the middle fifteenth of each note's own.
    std::complex<double> around{};
    for (std::size_t i = 0; i < Fifteenths; ++i) {
        const double inSemitone = static_cast<double>(i % PerSemitone) - 7.0;
        around += (*fifteenths)[i] * std::polar(1.0, 2.0 * std::numbers::pi * inSemitone / static_cast<double>(PerSemitone));
    }
    // Halfway between two, the even one (as the prototype rounds), the
    // same whatever rounding the caller has set. Half a semitone off is
    // as far one way as the other: both ways are the same shift, 7 down
    // and a semitone up.
    double turned = std::atan2(around.imag(), around.real()) / (2.0 * std::numbers::pi) * static_cast<double>(PerSemitone);
    if (turned >= 7.5) {
        turned -= static_cast<double>(PerSemitone);
    }
    const double under = std::floor(turned);
    const double over = turned - under;
    auto shift = static_cast<std::ptrdiff_t>(under);
    if (over > 0.5 || (over == 0.5 && shift % 2 != 0)) {
        ++shift;
    }
    if (shift == -8) {
        shift = 7;
    }
    // A note: the semitone around it as the track is tuned, its middle
    // third whole and the third on either side half (nothing below C2's
    // or over the top note's).
    const auto at = [&](std::ptrdiff_t i) {
        return i >= 0 && i < static_cast<std::ptrdiff_t>(Fifteenths) ? (*fifteenths)[static_cast<std::size_t>(i)] : 0.0;
    };
    std::array<double, 60> picture{};
    double all = 0.0;
    for (std::size_t note = 0; note < 60; ++note) {
        const std::ptrdiff_t from = static_cast<std::ptrdiff_t>(note * PerSemitone) + shift;
        double value = 0.0;
        for (std::ptrdiff_t j = 0; j < static_cast<std::ptrdiff_t>(PerSemitone); ++j) {
            value += (j >= 5 && j < 10 ? 1.0 : 0.5) * at(from + j);
        }
        picture[note] = value;
        all += value;
    }
    if (!(all > 0.0)) {
        return std::nullopt;
    }
    for (double &value : picture) {
        value /= all + 1e-9;
    }
    return picture;
}

// The key a picture of the notes is in.
KeyAnalysis keyOf(const std::optional<std::array<double, 60>> &picture)
{
    KeyAnalysis analysis;
    if (!picture) {
        return analysis;
    }
    // Each key sees the picture with its own tonic first: the twelve
    // major keys, then the twelve minor ones.
    std::array<double, 24> scores{};
    for (int minor = 0; minor < 2; ++minor) {
        const std::array<double, 60> &weights = minor == 1 ? MinorWeights : MajorWeights;
        for (int tonic = 0; tonic < 12; ++tonic) {
            double score = minor == 1 ? MinorBias : MajorBias;
            for (int octave = 0; octave < Octaves; ++octave) {
                for (int note = 0; note < 12; ++note) {
                    const double amount = (*picture)[static_cast<std::size_t>(octave * 12 + (note + tonic) % 12)];
                    score += std::log1p(60.0 * amount) * weights[static_cast<std::size_t>(octave * 12 + note)];
                }
            }
            scores[static_cast<std::size_t>(minor * 12 + tonic)] = score;
        }
    }
    // The first of the best, should two tie.
    const auto top = static_cast<std::size_t>(std::max_element(scores.begin(), scores.end()) - scores.begin());
    const double best = scores[top];
    double second = -std::numeric_limits<double>::infinity();
    for (std::size_t i = 0; i < scores.size(); ++i) {
        if (i != top) {
            second = std::max(second, scores[i]);
        }
    }
    analysis.key = MusicalKey{static_cast<int>(top % 12), top >= 12};
    analysis.margin = best - second;
    return analysis;
}

}  // namespace

std::optional<std::array<double, 60>> pitchPicture(std::span<const float> samples, int sampleRateHz)
{
    if (sampleRateHz < KeyLowestSampleRateHz) {
        return std::nullopt;
    }
    KeyReader reader(sampleRateHz);
    reader.feed(samples);
    return pictureOf(reader.finish());
}

class KeyAnalyzer::State
{
public:
    explicit State(int sampleRateHz) : hasRate(sampleRateHz > 0)
    {
        if (sampleRateHz >= KeyLowestSampleRateHz) {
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
KeyAnalyzer::KeyAnalyzer(KeyAnalyzer &&) noexcept = default;
KeyAnalyzer &KeyAnalyzer::operator=(KeyAnalyzer &&) noexcept = default;

void KeyAnalyzer::feed(std::span<const float> samples)
{
    if (m_state && !samples.empty()) {
        m_state->any = true;
        if (m_state->reader) {
            m_state->reader->feed(samples);
        }
    }
}

KeyAnalysis KeyAnalyzer::finish()
{
    KeyAnalysis analysis;
    if (!m_state) {
        analysis.error = AnalysisError::AlreadyFinished;
    } else if (!m_state->hasRate) {
        analysis.error = AnalysisError::NoSampleRate;
    } else if (!m_state->any) {
        analysis.error = AnalysisError::NoSamples;
    } else if (!m_state->reader) {
        analysis.error = AnalysisError::SampleRateTooLow;
    } else {
        analysis = keyOf(pictureOf(m_state->reader->finish()));
    }
    m_state.reset();
    return analysis;
}

KeyAnalysis keyFromSamples(std::span<const float> samples, int sampleRateHz)
{
    KeyAnalyzer analyzer(sampleRateHz);
    analyzer.feed(samples);
    return analyzer.finish();
}

}  // namespace musicanalyze
