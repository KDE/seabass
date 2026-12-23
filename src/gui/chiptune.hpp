// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// The game's sound: a small three channel synth (square, triangle, noise),
// every tune and effect written here as notes and rendered into memory,
// never loaded from a file. The synth and the mixer are plain code with no
// audio device in them, so they can be tested; GameAudio is the thin QML
// object that hands the mixer to a QAudioSink and stays silent when there
// is no device.

#include <QByteArray>
#include <QIODevice>
#include <QObject>
#include <QString>
#include <QtQml/qqmlregistration.h>

#include <cstdint>
#include <memory>
#include <vector>

class QAudioSink;

namespace seabass::gui::game
{

constexpr int kSampleRate = 22050;

enum class Wave { Square, Triangle, Noise };

// One note of one channel. `midi` 0 is a rest. `beats` is the length in
// beats, `volume` 0..1.
struct Note
{
    int midi = 0;
    double beats = 1.0;
    double volume = 0.5;
};

struct Channel
{
    Wave wave = Wave::Square;
    // Pulse width of a square channel (0.5 is the plain square).
    double duty = 0.5;
    std::vector<Note> notes;
};

struct Tune
{
    double beatsPerMinute = 120.0;
    std::vector<Channel> channels;
};

// Frequency in Hz of a MIDI note number (69 is 440 Hz).
double noteFrequency(int midi);

// Mono 16 bit samples. A note shorter than a few milliseconds is still
// whole: it starts and ends at zero, so there is no click.
std::vector<int16_t> renderNote(Wave wave, double frequency, double seconds, double volume, double duty = 0.5, int sampleRate = kSampleRate);

// The whole tune, all channels mixed; its length is the longest channel.
std::vector<int16_t> renderTune(const Tune &tune, int sampleRate = kSampleRate);

// The built in music: one title tune and one tune per level (index 0..).
// Written for this game; there is no borrowed melody in them.
int tuneCount();
Tune titleTune();
Tune levelTune(int level);

enum class Effect { Pop, Pearl, Powerup, Hit, LevelEnd, Shoot, Select, GameOver, Blub, Tink, Done };
std::vector<int16_t> renderEffect(Effect effect, int sampleRate = kSampleRate);

// The balance between the tune and the effects, applied in the mixer so a
// rendered tune or effect keeps its own level. The music sits back, the
// effects (pops, pearls, hits) come forward.
constexpr double kMusicGain = 0.6;
constexpr double kEffectGain = 1.3;

// The thing a QAudioSink pulls from. The tune loops, effects play once on
// top of it. Muted, it delivers silence and keeps its place, so unmuting
// carries on with the tune. Nothing in here blocks or allocates while
// reading except the vector of running effects.
class ChiptuneMixer : public QIODevice
{
    Q_OBJECT
public:
    explicit ChiptuneMixer(QObject *parent = nullptr);

    void setMuted(bool muted);
    bool muted() const { return m_muted; }
    // Starts the tune from its beginning; an empty tune stops the music.
    void setTune(std::vector<int16_t> samples);
    void stopTune();
    void playEffect(std::vector<int16_t> samples);
    bool tunePlaying() const { return !m_tune.empty(); }
    int effectsPlaying() const { return static_cast<int>(m_effects.size()); }

    // The mixing step itself, without the device: fills `out` with mono
    // 16 bit samples.
    void mix(int16_t *out, qint64 count);

    bool isSequential() const override { return true; }
    qint64 bytesAvailable() const override { return 1 << 20; }

protected:
    qint64 readData(char *data, qint64 maxSize) override;
    qint64 writeData(const char *, qint64) override { return -1; }

private:
    struct Running
    {
        std::vector<int16_t> samples;
        size_t position = 0;
    };
    bool m_muted = false;
    std::vector<int16_t> m_tune;
    size_t m_tunePosition = 0;
    std::vector<Running> m_effects;
};

class GameAudio : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(bool muted READ muted WRITE setMuted NOTIFY mutedChanged)
    // False when there is no audio device: the game then runs silent.
    Q_PROPERTY(bool available READ available NOTIFY availableChanged)

public:
    explicit GameAudio(QObject *parent = nullptr);
    ~GameAudio() override;

    bool muted() const { return m_mixer.muted(); }
    void setMuted(bool muted);
    bool available() const { return m_sink != nullptr; }

    // -1 is the title tune, 0.. the level tunes.
    Q_INVOKABLE void playTune(int level);
    Q_INVOKABLE void stopTune();
    Q_INVOKABLE void playEffect(const QString &name);
    // Pauses and resumes the device, for a hidden game.
    Q_INVOKABLE void suspend();
    Q_INVOKABLE void resume();

signals:
    void mutedChanged();
    void availableChanged();

private:
    void ensureSink();

    ChiptuneMixer m_mixer;
    QAudioSink *m_sink = nullptr;
    bool m_tried = false;
};

} // namespace seabass::gui::game
