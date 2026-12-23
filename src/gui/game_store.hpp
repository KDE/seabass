// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// What the game keeps on disk: the saved game, the local top ten and the
// settings (sound off, difficulty). Three small JSON files under
// <AppDataLocation>/game/, written only when a level ends, on pause and
// on quit (never inside the game loop), each through a QSaveFile so a
// crash leaves the old file or the new one and never half of either.
// A missing, empty or damaged file is a fresh start, never an error the
// player sees. Nothing here touches the network.

#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QtQml/qqmlregistration.h>

namespace seabass::gui::game
{

constexpr int kMaxHighScores = 10;
constexpr int kMaxNameLength = 12;
constexpr int kMaxAir = 9;
constexpr int kStartAir = 5;

struct SaveGame
{
    // Index of the level the player has reached (0 based).
    int level = 0;
    int pearls = 0;
    int air = kStartAir;
    // Ids of the levels opened so far.
    QStringList unlocked;

    bool operator==(const SaveGame &other) const = default;
};

struct HighScore
{
    QString name;
    int score = 0;
    // "easy", "normal" or "hard": the setting the score was made on.
    QString difficulty = QStringLiteral("normal");

    bool operator==(const HighScore &other) const = default;
};

// <AppDataLocation>/game
QString defaultGameDirectory();

// Each returns the defaults when the file is missing or damaged. `found`
// (optional) says whether a usable file was read.
SaveGame loadSaveGame(const QString &directory, bool *found = nullptr);
QList<HighScore> loadHighScores(const QString &directory);
bool loadMuted(const QString &directory);
// "easy", "normal" or "hard"; "normal" when missing or not understood.
QString loadDifficulty(const QString &directory);
// The given name when it is one of the three, "normal" for anything else.
QString normalizeDifficulty(const QString &difficulty);

// False, with `error` set, when the file could not be written.
bool writeSaveGame(const QString &directory, const SaveGame &save, QString *error = nullptr);
bool writeHighScores(const QString &directory, const QList<HighScore> &scores, QString *error = nullptr);
bool writeMuted(const QString &directory, bool muted, QString *error = nullptr);
// Both settings share settings.json; each write keeps the other's value.
bool writeDifficulty(const QString &directory, const QString &difficulty, QString *error = nullptr);

// The suspended game (leaving mid level): one JSON object in suspended.json,
// separate from the saved game. Empty object / false when missing or damaged.
QJsonObject loadSuspended(const QString &directory);
bool writeSuspended(const QString &directory, const QJsonObject &game, QString *error = nullptr);
bool removeSuspended(const QString &directory);

// The table with one more entry: best first, an earlier equal score above
// a later one, no more than ten. The name is trimmed, cut to twelve
// characters and "ANON" when empty. `rank` (optional) is the 1 based place
// of the new entry, 0 when it did not make the table.
QList<HighScore> insertHighScore(const QList<HighScore> &scores, const QString &name, int score, int *rank = nullptr, const QString &difficulty = QStringLiteral("normal"));
bool qualifiesForHighScores(const QList<HighScore> &scores, int score);

// The QML side: one object per game, reading on creation and writing only
// when asked.
class GameStore : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QString directory READ directory WRITE setDirectory NOTIFY directoryChanged)
    Q_PROPERTY(bool muted READ muted WRITE setMuted NOTIFY mutedChanged)
    Q_PROPERTY(QString difficulty READ difficulty WRITE setDifficulty NOTIFY difficultyChanged)
    Q_PROPERTY(bool hasSave READ hasSave NOTIFY saveChanged)
    Q_PROPERTY(bool hasSuspended READ hasSuspended NOTIFY suspendedChanged)
    Q_PROPERTY(int level READ level NOTIFY saveChanged)
    Q_PROPERTY(int pearls READ pearls NOTIFY saveChanged)
    Q_PROPERTY(int air READ air NOTIFY saveChanged)
    Q_PROPERTY(QStringList unlocked READ unlocked NOTIFY saveChanged)
    Q_PROPERTY(QVariantList highScores READ highScores NOTIFY highScoresChanged)

public:
    explicit GameStore(QObject *parent = nullptr);

    QString directory() const { return m_directory; }
    void setDirectory(const QString &directory);
    bool muted() const { return m_muted; }
    void setMuted(bool muted);
    QString difficulty() const { return m_difficulty; }
    void setDifficulty(const QString &difficulty);
    bool hasSave() const { return m_hasSave; }
    bool hasSuspended() const { return m_hasSuspended; }
    int level() const { return m_save.level; }
    int pearls() const { return m_save.pearls; }
    int air() const { return m_save.air; }
    QStringList unlocked() const { return m_save.unlocked; }
    QVariantList highScores() const;

    // Reads all three files again.
    Q_INVOKABLE void reload();
    // Writes the saved game; false when that failed (the game goes on).
    Q_INVOKABLE bool saveProgress(int level, int pearls, int air, const QStringList &unlocked);
    // Forgets the saved game, on disk too. The top ten and the sound
    // setting stay.
    Q_INVOKABLE bool newGame();
    // Keeps a game left mid level, as the JSON text the game made. False
    // when it is not a JSON object or could not be written.
    Q_INVOKABLE bool suspendGame(const QString &json);
    // The suspended game as JSON text, and gone from disk: it is handed out
    // once. Empty when there is none, it was damaged, or it could not be
    // removed.
    Q_INVOKABLE QString takeSuspended();
    Q_INVOKABLE bool discardSuspended();
    Q_INVOKABLE bool qualifies(int score) const;
    // Adds the score, writes the table and returns the 1 based place, 0
    // when it did not make the table or could not be written.
    Q_INVOKABLE int submitScore(const QString &name, int score);

signals:
    void directoryChanged();
    void mutedChanged();
    void difficultyChanged();
    void saveChanged();
    void suspendedChanged();
    void highScoresChanged();

private:
    QString m_directory;
    SaveGame m_save;
    bool m_hasSave = false;
    bool m_hasSuspended = false;
    bool m_muted = false;
    QString m_difficulty = QStringLiteral("normal");
    QList<HighScore> m_scores;
};

} // namespace seabass::gui::game
