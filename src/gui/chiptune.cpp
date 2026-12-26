// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "chiptune.hpp"

#include "infrastructure/audio/silent_sound.hpp"

#include <QAudioFormat>
#include <QAudioSink>
#include <QMediaDevices>

#include <algorithm>
#include <cmath>

namespace seabass::gui::game
{

namespace
{

constexpr double kPi = 3.14159265358979323846;
constexpr double kPeak = 9000.0; // headroom for four voices

int16_t clip(double value)
{
    return static_cast<int16_t>(std::clamp(value, -32767.0, 32767.0));
}

// A small deterministic generator for the noise channel, so a rendered
// buffer is the same every time.
struct Lfsr
{
    uint32_t state = 0x1234ABCDu;
    double next()
    {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return (state & 0xFFFFu) / 32768.0 - 1.0;
    }
};

Note n(int midi, double beats, double volume = 0.5)
{
    return {midi, beats, volume};
}

// Notes: C4 = 60.
constexpr int C3 = 48, D3 = 50, E3 = 52, F3 = 53, G3 = 55, A3 = 57, B3 = 59;
constexpr int C4 = 60, D4 = 62, E4 = 64, F4 = 65, G4 = 67, A4 = 69, B4 = 71;
constexpr int C5 = 72, D5 = 74, E5 = 76, G5 = 79;

} // namespace

double noteFrequency(int midi)
{
    return 440.0 * std::pow(2.0, (midi - 69) / 12.0);
}

std::vector<int16_t> renderNote(Wave wave, double frequency, double seconds, double volume, double duty, int sampleRate)
{
    const size_t count = static_cast<size_t>(std::max(0.0, seconds) * sampleRate + 0.5);
    std::vector<int16_t> out(count, 0);
    if (count == 0 || frequency <= 0.0) {
        return out;
    }
    const double amplitude = std::clamp(volume, 0.0, 1.0) * kPeak;
    // Fade of 2 ms or a tenth of the note, so every note starts and ends
    // at zero.
    const size_t fade = std::max<size_t>(1, std::min<size_t>(static_cast<size_t>(0.002 * sampleRate), count / 10 + 1));
    Lfsr lfsr;
    double phase = 0.0;
    double held = 0.0;
    for (size_t i = 0; i < count; ++i) {
        double value = 0.0;
        switch (wave) {
        case Wave::Square:
            value = phase < duty ? 1.0 : -1.0;
            break;
        case Wave::Triangle:
            value = phase < 0.5 ? 4.0 * phase - 1.0 : 3.0 - 4.0 * phase;
            break;
        case Wave::Noise: {
            // A new random value every period of `frequency`.
            const double before = phase;
            if (i == 0 || before + frequency / sampleRate >= 1.0) {
                held = lfsr.next();
            }
            value = held;
            break;
        }
        }
        double envelope = 1.0;
        if (i < fade) {
            envelope = static_cast<double>(i) / fade;
        } else if (count - 1 - i < fade) {
            envelope = static_cast<double>(count - 1 - i) / fade;
        }
        out[i] = clip(value * amplitude * envelope);
        phase += frequency / sampleRate;
        phase -= std::floor(phase);
    }
    return out;
}

std::vector<int16_t> renderTune(const Tune &tune, int sampleRate)
{
    const double secondsPerBeat = 60.0 / std::max(20.0, tune.beatsPerMinute);
    std::vector<int16_t> mixed;
    std::vector<int> sum;
    for (const Channel &channel : tune.channels) {
        size_t position = 0;
        for (const Note &note : channel.notes) {
            const size_t length = static_cast<size_t>(note.beats * secondsPerBeat * sampleRate + 0.5);
            if (note.midi > 0) {
                // A note sounds for 90 % of its slot, so repeated notes
                // are heard apart.
                const std::vector<int16_t> samples = renderNote(channel.wave,
                                                                channel.wave == Wave::Noise ? 2000.0 + 300.0 * (note.midi % 12) : noteFrequency(note.midi),
                                                                note.beats * secondsPerBeat * 0.9, note.volume, channel.duty, sampleRate);
                if (sum.size() < position + samples.size()) {
                    sum.resize(position + samples.size(), 0);
                }
                for (size_t i = 0; i < samples.size(); ++i) {
                    sum[position + i] += samples[i];
                }
            }
            position += length;
            if (sum.size() < position) {
                sum.resize(position, 0);
            }
        }
    }
    mixed.reserve(sum.size());
    for (const int value : sum) {
        mixed.push_back(clip(value));
    }
    return mixed;
}

int tuneCount()
{
    return 4;
}

Tune titleTune()
{
    Tune tune;
    tune.beatsPerMinute = 104;
    Channel lead{Wave::Square, 0.25, {}};
    lead.notes = {n(E4, 1), n(G4, 1), n(A4, 2), n(G4, 1), n(E4, 1), n(D4, 2), n(E4, 1), n(G4, 1), n(B4, 1.5), n(A4, 0.5), n(G4, 2), n(E4, 1), n(D4, 1), n(C4, 2), n(D4, 2)};
    Channel bass{Wave::Triangle, 0.5, {}};
    bass.notes = {n(A3 - 12, 2, 0.7), n(E3 - 12, 2, 0.7), n(F3 - 12, 2, 0.7), n(C3 - 12, 2, 0.7), n(A3 - 12, 2, 0.7), n(E3 - 12, 2, 0.7), n(G3 - 12, 2, 0.7), n(G3 - 12, 2, 0.7)};
    Channel hat{Wave::Noise, 0.5, {}};
    for (int i = 0; i < 16; ++i) {
        hat.notes.push_back(n(i % 2 ? 7 : 3, 1, i % 4 == 0 ? 0.25 : 0.12));
    }
    tune.channels = {lead, bass, hat};
    return tune;
}

Tune levelTune(int level)
{
    Tune tune;
    Channel lead{Wave::Square, 0.5, {}};
    Channel bass{Wave::Triangle, 0.5, {}};
    Channel drums{Wave::Noise, 0.5, {}};
    switch (((level % 3) + 3) % 3) {
    case 0: // shallows: bright, rolling
        tune.beatsPerMinute = 132;
        lead.duty = 0.25;
        lead.notes = {n(C5, 0.5), n(G4, 0.5), n(E4, 0.5), n(G4, 0.5), n(C5, 0.5), n(E5, 0.5), n(D5, 1), n(B4, 0.5), n(G4, 0.5), n(D4, 0.5), n(G4, 0.5), n(B4, 0.5), n(D5, 0.5), n(C5, 1), n(0, 1),
                      n(A4, 0.5), n(E4, 0.5), n(C4, 0.5), n(E4, 0.5), n(A4, 0.5), n(C5, 0.5), n(B4, 1), n(G4, 0.5), n(B4, 0.5), n(D5, 0.5), n(G5, 0.5), n(E5, 1), n(C5, 1)};
        bass.notes = {n(C3, 1, 0.7), n(G3, 1, 0.7), n(C3, 1, 0.7), n(G3, 1, 0.7), n(G3 - 12, 1, 0.7), n(D3, 1, 0.7), n(G3 - 12, 1, 0.7), n(D3, 1, 0.7),
                      n(A3 - 12, 1, 0.7), n(E3, 1, 0.7), n(A3 - 12, 1, 0.7), n(E3, 1, 0.7), n(G3 - 12, 1, 0.7), n(C3, 1, 0.7), n(G3 - 12, 1, 0.7), n(C3, 1, 0.7)};
        break;
    case 1: // the reef: darker, a little march
        tune.beatsPerMinute = 118;
        lead.duty = 0.125;
        lead.notes = {n(A4, 1), n(0, 0.5), n(A4, 0.5), n(C5, 1), n(B4, 1), n(A4, 1), n(E4, 1), n(F4, 2), n(0, 1),
                      n(D4, 1), n(F4, 1), n(A4, 1), n(G4, 0.5), n(F4, 0.5), n(E4, 2), n(0, 1), n(E4, 1), n(A4, 2), n(0, 1)};
        bass.notes = {n(A3 - 12, 1, 0.7), n(A3 - 12, 1, 0.7), n(E3 - 12, 1, 0.7), n(E3 - 12, 1, 0.7), n(F3 - 12, 1, 0.7), n(F3 - 12, 1, 0.7), n(E3 - 12, 1, 0.7), n(E3 - 12, 1, 0.7),
                      n(D3 - 12, 1, 0.7), n(D3 - 12, 1, 0.7), n(A3 - 12, 1, 0.7), n(A3 - 12, 1, 0.7), n(E3 - 12, 1, 0.7), n(E3 - 12, 1, 0.7), n(A3 - 12, 1, 0.7), n(A3 - 12, 1, 0.7)};
        break;
    default: // the trench: slow, tense, with a fast pulse
        tune.beatsPerMinute = 100;
        lead.duty = 0.5;
        lead.notes = {n(E4, 0.5), n(F4, 0.5), n(E4, 0.5), n(F4, 0.5), n(E4, 0.5), n(F4, 0.5), n(B3, 1), n(0, 1), n(C4, 0.5), n(D4, 0.5), n(C4, 0.5), n(D4, 0.5), n(C4, 0.5), n(D4, 0.5), n(A3, 1), n(0, 1),
                      n(G4, 1), n(F4, 1), n(E4, 1), n(D4, 1), n(E4, 4)};
        bass.notes = {n(E3 - 12, 2, 0.8), n(E3 - 12, 2, 0.8), n(A3 - 12, 2, 0.8), n(A3 - 12, 2, 0.8), n(F3 - 12, 2, 0.8), n(G3 - 12, 2, 0.8), n(E3 - 12, 4, 0.8)};
        break;
    }
    // A quiet tick on every beat of the whole length.
    double beats = 0;
    for (const Note &note : bass.notes) {
        beats += note.beats;
    }
    for (int i = 0; i < static_cast<int>(beats); ++i) {
        drums.notes.push_back(n(i % 2 ? 9 : 2, 1, i % 2 ? 0.1 : 0.2));
    }
    tune.channels = {lead, bass, drums};
    return tune;
}

std::vector<int16_t> renderEffect(Effect effect, int sampleRate)
{
    Tune tune;
    tune.beatsPerMinute = 60; // one beat is one second: lengths below are seconds
    std::vector<int16_t> out;
    auto append = [&out](const std::vector<int16_t> &part) { out.insert(out.end(), part.begin(), part.end()); };
    auto sweep = [&](Wave wave, double from, double to, double seconds, double volume) {
        // A rising or falling slide in steps of 5 ms.
        const int steps = std::max(1, static_cast<int>(seconds / 0.005));
        for (int i = 0; i < steps; ++i) {
            append(renderNote(wave, from + (to - from) * i / steps, 0.005, volume, 0.5, sampleRate));
        }
    };
    switch (effect) {
    case Effect::Pop:
        sweep(Wave::Square, 900, 1800, 0.05, 0.4);
        append(renderNote(Wave::Noise, 3000, 0.04, 0.3, 0.5, sampleRate));
        break;
    case Effect::Shoot:
        sweep(Wave::Square, 500, 900, 0.07, 0.3);
        break;
    case Effect::Pearl:
        append(renderNote(Wave::Square, noteFrequency(E5), 0.06, 0.4, 0.25, sampleRate));
        append(renderNote(Wave::Square, noteFrequency(G5 + 5), 0.12, 0.4, 0.25, sampleRate));
        break;
    case Effect::Powerup:
        for (const int midi : {C4, E4, G4, C5, E5, G5}) {
            append(renderNote(Wave::Square, noteFrequency(midi), 0.06, 0.4, 0.5, sampleRate));
        }
        break;
    case Effect::Hit:
        sweep(Wave::Noise, 2500, 600, 0.18, 0.5);
        sweep(Wave::Triangle, 220, 90, 0.18, 0.6);
        break;
    case Effect::LevelEnd:
        for (const int midi : {C4, E4, G4, C5}) {
            append(renderNote(Wave::Square, noteFrequency(midi), 0.11, 0.4, 0.25, sampleRate));
        }
        append(renderNote(Wave::Square, noteFrequency(E5), 0.35, 0.4, 0.25, sampleRate));
        break;
    case Effect::Select:
        append(renderNote(Wave::Square, noteFrequency(A4), 0.04, 0.3, 0.5, sampleRate));
        break;
    case Effect::GameOver: {
        // The blow, then a slow line falling by half steps, and a last low
        // note that wavers and fades: about 2.7 s, under the death on screen.
        sweep(Wave::Noise, 1800, 150, 0.2, 0.6);
        sweep(Wave::Triangle, 330, 70, 0.2, 0.7);
        for (const int midi : {G4, G4 - 1, F4, E4, E4 - 1}) {
            append(renderNote(Wave::Triangle, noteFrequency(midi), 0.3, 0.7, 0.5, sampleRate));
        }
        const double low = noteFrequency(C4);
        const int steps = static_cast<int>(1.0 / 0.005);
        for (int i = 0; i < steps; ++i) {
            const double t = i * 0.005;
            const double wobble = 1.0 + 0.02 * std::sin(2.0 * M_PI * 6.0 * t);
            append(renderNote(Wave::Triangle, low * wobble, 0.005, 0.7 * (1.0 - t), 0.5, sampleRate));
        }
        break;
    }
    case Effect::Done:
        // The job is finished: a bright rising arpeggio with a held top note.
        for (const int midi : {G4, C5, E5}) {
            append(renderNote(Wave::Square, noteFrequency(midi), 0.09, 0.4, 0.5, sampleRate));
        }
        append(renderNote(Wave::Square, noteFrequency(G5), 0.3, 0.4, 0.25, sampleRate));
        break;
    case Effect::Tink:
        // A bubble bouncing off a shell: two short high pings.
        sweep(Wave::Square, 1900, 1700, 0.03, 0.35);
        sweep(Wave::Square, 2600, 2300, 0.03, 0.25);
        break;
    case Effect::Blub:
        // A big bubble leaving the fish: two rising gulps.
        sweep(Wave::Triangle, 180, 420, 0.09, 0.7);
        sweep(Wave::Triangle, 260, 700, 0.07, 0.6);
        break;
    }
    return out;
}

ChiptuneMixer::ChiptuneMixer(QObject *parent)
    : QIODevice(parent)
{
    open(QIODevice::ReadOnly);
}

void ChiptuneMixer::setMuted(bool muted)
{
    m_muted = muted;
}

void ChiptuneMixer::setTune(std::vector<int16_t> samples)
{
    m_tune = std::move(samples);
    m_tunePosition = 0;
}

void ChiptuneMixer::stopTune()
{
    m_tune.clear();
    m_tunePosition = 0;
}

void ChiptuneMixer::playEffect(std::vector<int16_t> samples)
{
    if (samples.empty()) {
        return;
    }
    // A runaway pile of effects is cut off at the oldest.
    if (m_effects.size() >= 8) {
        m_effects.erase(m_effects.begin());
    }
    m_effects.push_back({std::move(samples), 0});
}

void ChiptuneMixer::mix(int16_t *out, qint64 count)
{
    // Everything keeps running while muted, so unmuting joins in time.
    for (qint64 i = 0; i < count; ++i) {
        // Summed as doubles and clipped once: eight loud effects over a
        // tune cannot wrap an int16.
        double value = 0.0;
        if (!m_tune.empty()) {
            value += kMusicGain * m_tune[m_tunePosition];
            if (++m_tunePosition >= m_tune.size()) {
                m_tunePosition = 0;
            }
        }
        for (Running &effect : m_effects) {
            if (effect.position < effect.samples.size()) {
                value += kEffectGain * effect.samples[effect.position++];
            }
        }
        out[i] = m_muted ? int16_t(0) : clip(value);
    }
    m_effects.erase(std::remove_if(m_effects.begin(), m_effects.end(), [](const Running &r) { return r.position >= r.samples.size(); }), m_effects.end());
}

qint64 ChiptuneMixer::readData(char *data, qint64 maxSize)
{
    const qint64 count = maxSize / 2;
    mix(reinterpret_cast<int16_t *>(data), count);
    return count * 2;
}

GameAudio::GameAudio(QObject *parent)
    : QObject(parent)
{
}

GameAudio::~GameAudio()
{
    if (m_sink) {
        m_sink->stop();
    }
}

void GameAudio::ensureSink()
{
    if (m_tried) {
        return;
    }
    m_tried = true;
    const QAudioDevice device = QMediaDevices::defaultAudioOutput();
    if (device.isNull()) {
        return;
    }
    QAudioFormat format;
    format.setSampleRate(kSampleRate);
    format.setChannelCount(1);
    format.setSampleFormat(QAudioFormat::Int16);
    if (!device.isFormatSupported(format)) {
        return;
    }
    m_sink = new QAudioSink(device, format, this);
    // A short buffer: sound effects must not lag behind the game.
    m_sink->setBufferSize(kSampleRate / 10 * 2);
    if (infrastructure::audio::soundSilenced()) {
        m_sink->setVolume(0);
    }
    // Pull mode: the sink asks the mixer for samples on its own thread of
    // work, so the game loop only ever hands over small vectors.
    m_sink->start(&m_mixer);
    emit availableChanged();
}

void GameAudio::setMuted(bool muted)
{
    if (muted == m_mixer.muted()) {
        return;
    }
    m_mixer.setMuted(muted);
    emit mutedChanged();
}

void GameAudio::playTune(int level)
{
    ensureSink();
    m_mixer.setTune(renderTune(level < 0 ? titleTune() : levelTune(level)));
}

void GameAudio::stopTune()
{
    m_mixer.stopTune();
}

void GameAudio::playEffect(const QString &name)
{
    static const struct
    {
        const char *name;
        Effect effect;
    } kEffects[] = {{"pop", Effect::Pop},       {"pearl", Effect::Pearl},       {"powerup", Effect::Powerup}, {"hit", Effect::Hit},
                    {"levelend", Effect::LevelEnd}, {"shoot", Effect::Shoot}, {"select", Effect::Select},   {"gameover", Effect::GameOver}, {"blub", Effect::Blub}, {"tink", Effect::Tink}, {"jobdone", Effect::Done}};
    ensureSink();
    if (m_mixer.muted()) {
        return;
    }
    for (const auto &entry : kEffects) {
        if (name == QLatin1String(entry.name)) {
            m_mixer.playEffect(renderEffect(entry.effect));
            return;
        }
    }
}

void GameAudio::suspend()
{
    if (m_sink) {
        m_sink->suspend();
    }
}

void GameAudio::resume()
{
    if (m_sink) {
        m_sink->resume();
    }
}

} // namespace seabass::gui::game
