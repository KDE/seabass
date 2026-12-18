// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

/// \file
/// \brief The musical key of a track: PitchClass, Mode, MusicalKey, PitchProfile, KeyAnalysis, analyzeKey(), KeyAnalyzer.

#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>

#include "musicanalyze/error.hpp"
#include "musicanalyze/export.hpp"
#include "musicanalyze/version.hpp"

namespace musicanalyze
{

/// A pitch class: a note whatever its octave, C to B in semitones, spelled
/// as keyName() spells keys (flats, but Gb is spelled F#). The values are
/// 0 to 11 in order, so a caller may count with them. The twelve are all
/// there are: this one never grows.
/// \since 0.9 (explicitly int since 0.12)
enum class PitchClass : int {
    C, ///< C
    Db, ///< D flat, C sharp
    D, ///< D
    Eb, ///< E flat, D sharp
    E, ///< E
    F, ///< F
    Gb, ///< G flat, F sharp
    G, ///< G
    Ab, ///< A flat, G sharp
    A, ///< A
    Bb, ///< B flat, A sharp
    B, ///< B
};

/// The mode of a key.
/// May grow: a later version may add a value at the end, which is no
/// break of the binary interface, so a caller handles a value it does not
/// know (a default branch in a switch over it).
/// \since 0.9 (explicitly int since 0.12)
enum class Mode : int {
    Major, ///< Major
    Minor, ///< Minor
};

/// A musical key: its tonic and its mode. Set the fields by name:
/// `MusicalKey{.tonic = PitchClass::A, .mode = Mode::Minor}`.
struct MUSICANALYZE_EXPORT MusicalKey
{
    /// The tonic.
    /// \since 0.9 (an int 0 to 11 before)
    PitchClass tonic = PitchClass::C;
    /// Major or minor.
    /// \since 0.9 (the bool minor before)
    Mode mode = Mode::Major;
    /// \brief Whether two keys are the same.
    /// \param other The key to compare with.
    /// \return True where tonic and mode are equal.
    /// \since 0.12 (defaulted in the header before)
    bool operator==(const MusicalKey &other) const;
};

/// \brief The key as rekordbox spells it.
/// \param key The key to spell.
/// \return "C", "Db", "F#m", "Bbm": flats but for F sharp, as in the
/// libraries the references were read from. A tonic outside the twelve (a
/// value cast from a number) is counted around them.
/// \since 0.1
MUSICANALYZE_EXPORT std::string keyName(MusicalKey key);

/// The lowest sample rate a key is read at: under it the top of the five
/// octaves would be missing or folded. No file a DJ plays is sampled that
/// low.
inline constexpr int KeyLowestSampleRateHz = 8000;

/// \brief Whether a key is read from audio at this rate.
/// \param sampleRateHz The rate to ask about, in Hz.
/// \return True from KeyLowestSampleRateHz up; a caller can ask before it
/// decodes a whole file for AnalysisError::SampleRateTooLow.
/// \since 0.9
MUSICANALYZE_EXPORT bool isKeySampleRateSupported(int sampleRateHz);

/// The octaves a pitch profile holds, from C2.
inline constexpr int PitchProfileOctaves = 5;
/// How much of each note there is in each of PitchProfileOctaves octaves
/// from C2: entry octave * 12 + note, C first, all of them adding up to 1.
/// The notes the key is decided from in the first place (a pitch class
/// profile, or chromagram), kept on KeyAnalysis for a test or a comparison
/// to look at; since KeyRevision 3 one of several things read of the
/// track (see analyzeKey()).
/// \since 0.9 (pitchPicture() gave it as std::array<double, 60> before)
using PitchProfile = std::array<double, 12 * PitchProfileOctaves>;

/// What the key analyzer read of a track: the key, how sure of it, and
/// why there is none.
struct MUSICANALYZE_EXPORT KeyAnalysis
{
    /// Empty when no key could be read: audio shorter than one frame (a
    /// second to a second and a half, by the sample rate), or nothing
    /// with a pitch in it.
    std::optional<MusicalKey> key;
    /// 0 or more, how far the best key's score is above the second best's:
    /// larger is surer. Not a probability; for telling a clear case from a
    /// close one.
    double margin = 0.0;
    /// The notes the key was decided from in the first place: present
    /// wherever `key` is.
    /// \since 0.9
    std::optional<PitchProfile> pitchProfile;
    /// The KeyRevision that made the result.
    /// \since 0.9
    int revision = KeyRevision;
    /// Why there is no key, where that is not the music's doing:
    /// NoSamples, NoSampleRate, SampleRateTooLow (under
    /// KeyLowestSampleRateHz), or AlreadyFinished from a spent
    /// KeyAnalyzer.
    AnalysisError error = AnalysisError::None;

    /// \brief Whether the key was looked for.
    /// \return True where `error` is AnalysisError::None; `key` may still
    /// be empty.
    /// \since 0.8
    bool isValid() const;
};

/// \brief The musical key of a track.
/// \param samples Mono audio, full scale 1.0; read once and not kept. No
/// samples is an error.
/// \param sampleRateHz The rate of `samples`, in Hz; under
/// KeyLowestSampleRateHz is an error.
/// \param stop A stop to ask for from another thread (std::stop_source,
/// std::jthread): once it is requested the call returns as soon as it
/// can, with AnalysisError::Cancelled and no result, as cancel() does
/// for the streaming class. The default is never requested. Since 0.11.
/// \return The key read; `error` says so where there are no samples, no
/// sample rate, or one under KeyLowestSampleRateHz. Audio too short to
/// fill one frame, or with no pitch in it, is no error: `key` is empty.
/// \since 0.1 (named keyFromSamples() until 0.9)
/// \details
/// What it listens to: the track at about 11 kHz, with the drums taken
/// out first. Below 2.4 kHz, in short frames (1024 samples, 256 apart),
/// what holds still in time (a median over 17 frames) is told from what
/// holds still across frequency (a median over 17 bins); each bin keeps
/// the held share of itself, and the audio is put back together from
/// that. This harmonic part is then read a second and a half at a time, a
/// third of a second apart. In each such frame the peaks of the spectrum
/// between C2 and C7 are found, each put at its true frequency (a parabola
/// through the peak and its neighbors) and gathered into fifteenths of a
/// semitone. Every frame counts the same, loud or quiet, down to about a
/// millionth of the loudest frame (some 120 dB below it); quieter frames
/// are taken for silence. Over the track
/// that gives how much of each fifteenth there is in each of five octaves.
/// The track's tuning is where in the semitone that weight sits, on
/// average around the circle of fifteen; each note takes the five
/// fifteenths at its tuned center whole and the five on either side by
/// half.
///
/// The first reading of the key: for each of the 24 keys the pitch profile is turned so that
/// the key's tonic comes first, and scored with one weight per octave and
/// note for major and one set for minor. The weights are learned: fitted
/// to rekordbox's keys on the tuning halves of four private collections
/// (1,300 tracks), for the first version of the key (KeyRevision 1),
/// which read the whole audio in thirds of a semitone. On the other
/// halves, which the fit never saw, that version had rekordbox's key on
/// 68 percent of 1,245 tracks, where Mixxx's detector has it on 54 and
/// Engine DJ on 64 to 69 percent of the same tracks. This version keeps
/// those weights. Against keys set by people, on the held-back halves of
/// two public sets of electronic music (the GiantSteps key set, 302
/// clips, and the sure keys of the GiantSteps MTG key set, 575 clips), it
/// had the key on 65.2 and 64.7 percent (KeyRevision 2), where the first
/// version had it on 63.9 and 57.2, rekordbox 7 on 60.6 and 59.0 and
/// Engine DJ on 60.3 and 53.4 percent of the same clips.
///
/// How it decides (KeyRevision 3): the 24 keys are scored again from what
/// is read of the whole track. The first reading's scores, of the whole
/// track and of its first and last frames; the notes in the two lowest
/// octaves, on the beats and throughout; the triad held in each frame
/// (93 ms apart), how often each is held at the start, at the end and
/// overall, and how often one follows another; and a small network's reading of
/// the spectrum (five a second, 120 bands two to a semitone from C2 to
/// C7, all frames heard as if as loud as the loudest: five convolutions,
/// two dense layers, some 50,000 weights). The network and the weighing
/// were fitted on the tuning halves of three sets with keys set by people:
/// the two above and FMAK (songs of 17 genres). On the held-back halves
/// (302, 575 and 2,745 clips) it has the key on 67.2, 65.0 and 68.6
/// percent, where KeyRevision 2 has it on 65.2, 64.7 and 62.9. The gain is
/// clear on FMAK only (5.8 points, 95 percent range 4.3 to 7.2); on the
/// two GiantSteps sets it is within what chance allows, and so is the
/// drop on their major keys. `margin` is the distance between the two
/// best of these scores, on another scale than KeyRevision 2's.
///
/// `samples` are mono, full scale 1.0, read once and not kept. The
/// weights were fitted at 11025 Hz, which is what 44.1 kHz comes down to
/// exactly; other rates come down to between 8 and 16.5 kHz and are read
/// with the frequencies of that rate (measured: the seven tracks of the
/// test music that exist at 44.1 and at 48 kHz).
MUSICANALYZE_EXPORT KeyAnalysis analyzeKey(std::span<const float> samples, int sampleRateHz, std::stop_token stop = {});

/// \brief The key of audio that comes in pieces.
///
/// feed() the pieces in order, of any length, then finish(). The key is the
/// one analyzeKey() reads from the pieces joined (which is this, fed
/// once). What is held meanwhile grows with the track, as the chords and
/// the spectrum of every frame are kept until the tuning is known: some
/// 2.5 MB and 1.1 MB a minute, up to twice that while the stores grow
/// (measured: 14 MB for a four-minute track, 179 MB for 73 minutes, the
/// whole process). A second finish(),
/// or one of an analyzer moved from, gives AnalysisError::AlreadyFinished
/// (AnalysisError::Cancelled after cancel()); a feed() after finish() is ignored.
///
/// It is not thread safe: use one instance from one thread at a time (it may
/// move between threads between calls); separate instances are
/// independent.
///
/// One instance per track, made on the thread that feeds and finishes it
/// (examples/analyze_many_threaded.cpp shows a collection on several):
/// \code
/// // decoder: your own; read() fills a vector with mono float samples
/// // at sampleRateHz and says false at the end.
/// musicanalyze::KeyAnalysis result;
/// std::jthread worker([&] {
///     musicanalyze::KeyAnalyzer analyzer(sampleRateHz);
///     std::vector<float> piece;
///     while (decoder.read(piece)) {
///         analyzer.feed(piece);
///     }
///     result = analyzer.finish();
/// });
/// worker.join();  // orders the threads: result is read only after it
/// use(result);     // a plain value, readable on this thread now
/// \endcode
/// Never share one instance between threads; cancel() is the one call
/// that may come from another.
/// \since 0.2 (named KeyAnalyser until 0.3)
class MUSICANALYZE_EXPORT KeyAnalyzer
{
public:
    /// \brief The key analyzer for audio at `sampleRateHz`.
    /// \param sampleRateHz The rate of the audio fed, in Hz; under
    /// KeyLowestSampleRateHz, finish() reports an error.
    /// \since 0.2
    explicit KeyAnalyzer(int sampleRateHz);
    /// Destroys the analyzer.
    ~KeyAnalyzer();
    /// Moves the analyzer; the one moved from gives
    /// no result: finish() gives AnalysisError::AlreadyFinished, or AnalysisError::Cancelled after cancel().
    KeyAnalyzer(KeyAnalyzer &&) noexcept;
    /// Moves the analyzer; the one moved from gives
    /// no result: finish() gives AnalysisError::AlreadyFinished, or AnalysisError::Cancelled after cancel().
    /// \return This analyzer.
    KeyAnalyzer &operator=(KeyAnalyzer &&) noexcept;

    /// \brief The next piece of audio, in order, of any length.
    /// \param samples Mono audio, full scale 1.0; copied, so the buffer may
    /// be reused as soon as the call returns.
    /// \since 0.2
    void feed(std::span<const float> samples);
    /// \brief The key of everything fed; the analyzer is spent after it.
    /// \return The key analysis; `error` says so where no sample rate was
    /// given, or it was too low, or nothing was fed, or the analyzer was
    /// spent already (AnalysisError::AlreadyFinished).
    /// \since 0.2
    KeyAnalysis finish();
    /// \brief Stops the work as soon as it can; the one call that may come
    /// from another thread.
    ///
    /// It may be called from any thread at any time, also while feed() or
    /// finish() runs on another: a feed() under way returns within a block
    /// of audio, a finish() under way within a step of its longest loops,
    /// and every finish() from then on gives AnalysisError::Cancelled and
    /// no result. Every feed() from then on is ignored. The analyzer is spent
    /// after it. It must not run while the analyzer is moved or destroyed.
    /// \since 0.11
    void cancel() noexcept;

private:
    class State;
    std::unique_ptr<State> m_state;
    // Set by cancel(), from any thread; outside the state, which finish()
    // lets go of while cancel() may still be called.
    std::atomic<bool> m_cancelled{false};
};

}  // namespace musicanalyze
