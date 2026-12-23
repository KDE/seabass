// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "game_store.hpp"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>
#include <QVariantMap>

#include <algorithm>

namespace seabass::gui::game
{

namespace
{

constexpr int kFormat = 1;
constexpr qint64 kMaxFileBytes = 64 * 1024;
// A suspended game holds every enemy, shot and pickup of a level.
constexpr qint64 kMaxSuspendBytes = 8 * 1024 * 1024;

QString fileIn(const QString &directory, const QString &name)
{
    return QDir(directory).filePath(name);
}

void setError(QString *error, const QString &text)
{
    if (error) {
        *error = text;
    }
}

// The object in the file, or an empty one when the file is missing, too
// big, not JSON or not an object.
bool readObject(const QString &path, QJsonObject *object, qint64 maxBytes = kMaxFileBytes)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return false;
    }
    if (file.size() > maxBytes) {
        return false;
    }
    const QByteArray bytes = file.readAll();
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(bytes, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        return false;
    }
    *object = document.object();
    return true;
}

bool writeObject(const QString &directory, const QString &name, QJsonObject object, QString *error)
{
    if (directory.isEmpty()) {
        setError(error, QStringLiteral("no folder for the game files"));
        return false;
    }
    if (!QDir().mkpath(directory)) {
        setError(error, QStringLiteral("cannot create ") + directory);
        return false;
    }
    object.insert(QStringLiteral("format"), kFormat);
    const QString path = fileIn(directory, name);
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        setError(error, QStringLiteral("cannot open ") + path + QStringLiteral(": ") + file.errorString());
        return false;
    }
    const QByteArray bytes = QJsonDocument(object).toJson(QJsonDocument::Indented);
    if (file.write(bytes) != bytes.size()) {
        file.cancelWriting();
        setError(error, QStringLiteral("cannot write ") + path + QStringLiteral(": ") + file.errorString());
        return false;
    }
    if (!file.commit()) {
        setError(error, QStringLiteral("cannot commit ") + path + QStringLiteral(": ") + file.errorString());
        return false;
    }
    return true;
}

bool isWholeNumber(const QJsonValue &value)
{
    if (!value.isDouble()) {
        return false;
    }
    const double number = value.toDouble();
    return number == static_cast<double>(static_cast<qint64>(number)) && number > -1e9 && number < 1e9;
}

QString cleanName(const QString &name)
{
    QString text = name.simplified();
    text.truncate(kMaxNameLength);
    text = text.trimmed();
    return text.isEmpty() ? QStringLiteral("ANON") : text;
}

} // namespace

QString defaultGameDirectory()
{
    const QString base = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    return base.isEmpty() ? QString() : base + QStringLiteral("/game");
}

SaveGame loadSaveGame(const QString &directory, bool *found)
{
    if (found) {
        *found = false;
    }
    QJsonObject object;
    if (!readObject(fileIn(directory, QStringLiteral("savegame.json")), &object)) {
        return {};
    }
    const QJsonValue level = object.value(QStringLiteral("level"));
    const QJsonValue pearls = object.value(QStringLiteral("pearls"));
    const QJsonValue air = object.value(QStringLiteral("air"));
    const QJsonValue unlocked = object.value(QStringLiteral("unlocked"));
    // One wrong field and the whole file is damaged: a half understood
    // save would be a game that starts somewhere nobody chose.
    if (!isWholeNumber(level) || !isWholeNumber(pearls) || !isWholeNumber(air) || !unlocked.isArray()) {
        return {};
    }
    SaveGame save;
    save.level = std::max(0, static_cast<int>(level.toDouble()));
    save.pearls = std::max(0, static_cast<int>(pearls.toDouble()));
    save.air = std::clamp(static_cast<int>(air.toDouble()), 1, kMaxAir);
    for (const QJsonValue &entry : unlocked.toArray()) {
        if (!entry.isString()) {
            return {};
        }
        const QString id = entry.toString();
        if (!id.isEmpty() && id.size() <= 32 && !save.unlocked.contains(id)) {
            save.unlocked.append(id);
        }
    }
    if (found) {
        *found = true;
    }
    return save;
}

bool writeSaveGame(const QString &directory, const SaveGame &save, QString *error)
{
    QJsonObject object;
    object.insert(QStringLiteral("level"), std::max(0, save.level));
    object.insert(QStringLiteral("pearls"), std::max(0, save.pearls));
    object.insert(QStringLiteral("air"), std::clamp(save.air, 1, kMaxAir));
    object.insert(QStringLiteral("unlocked"), QJsonArray::fromStringList(save.unlocked));
    return writeObject(directory, QStringLiteral("savegame.json"), object, error);
}

bool writeSuspended(const QString &directory, const QJsonObject &game, QString *error)
{
    QJsonObject object;
    object.insert(QStringLiteral("game"), game);
    return writeObject(directory, QStringLiteral("suspended.json"), object, error);
}

QJsonObject loadSuspended(const QString &directory)
{
    QJsonObject object;
    if (!readObject(fileIn(directory, QStringLiteral("suspended.json")), &object, kMaxSuspendBytes)) {
        return {};
    }
    const QJsonValue game = object.value(QStringLiteral("game"));
    return game.isObject() ? game.toObject() : QJsonObject{};
}

bool removeSuspended(const QString &directory)
{
    const QString path = fileIn(directory, QStringLiteral("suspended.json"));
    return !QFile::exists(path) || QFile::remove(path);
}

QList<HighScore> loadHighScores(const QString &directory)
{
    QJsonObject object;
    if (!readObject(fileIn(directory, QStringLiteral("highscores.json")), &object)) {
        return {};
    }
    const QJsonValue scores = object.value(QStringLiteral("scores"));
    if (!scores.isArray()) {
        return {};
    }
    QList<HighScore> result;
    for (const QJsonValue &entry : scores.toArray()) {
        const QJsonObject row = entry.toObject();
        const QJsonValue name = row.value(QStringLiteral("name"));
        const QJsonValue score = row.value(QStringLiteral("score"));
        if (!name.isString() || !isWholeNumber(score) || score.toDouble() < 0) {
            continue;
        }
        const QJsonValue difficulty = row.value(QStringLiteral("difficulty"));
        // Files from before the tag existed read as normal.
        result.append({cleanName(name.toString()), static_cast<int>(score.toDouble()), normalizeDifficulty(difficulty.isString() ? difficulty.toString() : QString())});
    }
    // Sorted again whatever the file said: a hand edited table is
    // still a table in order.
    std::stable_sort(result.begin(), result.end(), [](const HighScore &a, const HighScore &b) { return a.score > b.score; });
    if (result.size() > kMaxHighScores) {
        result.resize(kMaxHighScores);
    }
    return result;
}

bool writeHighScores(const QString &directory, const QList<HighScore> &scores, QString *error)
{
    QJsonArray rows;
    for (const HighScore &entry : scores) {
        QJsonObject row;
        row.insert(QStringLiteral("name"), entry.name);
        row.insert(QStringLiteral("score"), entry.score);
        row.insert(QStringLiteral("difficulty"), normalizeDifficulty(entry.difficulty));
        rows.append(row);
    }
    QJsonObject object;
    object.insert(QStringLiteral("scores"), rows);
    return writeObject(directory, QStringLiteral("highscores.json"), object, error);
}

bool loadMuted(const QString &directory)
{
    QJsonObject object;
    if (!readObject(fileIn(directory, QStringLiteral("settings.json")), &object)) {
        return false;
    }
    const QJsonValue muted = object.value(QStringLiteral("muted"));
    return muted.isBool() && muted.toBool();
}

QString normalizeDifficulty(const QString &difficulty)
{
    if (difficulty == QStringLiteral("easy") || difficulty == QStringLiteral("hard")) {
        return difficulty;
    }
    return QStringLiteral("normal");
}

QString loadDifficulty(const QString &directory)
{
    QJsonObject object;
    if (!readObject(fileIn(directory, QStringLiteral("settings.json")), &object)) {
        return normalizeDifficulty({});
    }
    const QJsonValue difficulty = object.value(QStringLiteral("difficulty"));
    return normalizeDifficulty(difficulty.isString() ? difficulty.toString() : QString());
}

bool writeMuted(const QString &directory, bool muted, QString *error)
{
    QJsonObject object;
    readObject(fileIn(directory, QStringLiteral("settings.json")), &object);
    object.insert(QStringLiteral("muted"), muted);
    return writeObject(directory, QStringLiteral("settings.json"), object, error);
}

bool writeDifficulty(const QString &directory, const QString &difficulty, QString *error)
{
    QJsonObject object;
    readObject(fileIn(directory, QStringLiteral("settings.json")), &object);
    object.insert(QStringLiteral("difficulty"), normalizeDifficulty(difficulty));
    return writeObject(directory, QStringLiteral("settings.json"), object, error);
}

QList<HighScore> insertHighScore(const QList<HighScore> &scores, const QString &name, int score, int *rank, const QString &difficulty)
{
    QList<HighScore> result = scores;
    // After every entry with at least the same score: the earlier one
    // keeps its place.
    int position = 0;
    while (position < result.size() && result.at(position).score >= score) {
        ++position;
    }
    result.insert(position, {cleanName(name), score, normalizeDifficulty(difficulty)});
    if (result.size() > kMaxHighScores) {
        result.resize(kMaxHighScores);
    }
    if (rank) {
        *rank = position < kMaxHighScores ? position + 1 : 0;
    }
    return result;
}

bool qualifiesForHighScores(const QList<HighScore> &scores, int score)
{
    if (score <= 0) {
        return false;
    }
    return scores.size() < kMaxHighScores || score > scores.constLast().score;
}

GameStore::GameStore(QObject *parent)
    : QObject(parent)
    , m_directory(defaultGameDirectory())
{
    reload();
}

void GameStore::setDirectory(const QString &requested)
{
    // An empty folder means the default one: the view passes "" when no
    // caller chose a folder, and losing every save to that is the worst case.
    const QString directory = requested.isEmpty() ? defaultGameDirectory() : requested;
    if (directory == m_directory) {
        return;
    }
    m_directory = directory;
    emit directoryChanged();
    reload();
}

void GameStore::reload()
{
    m_save = loadSaveGame(m_directory, &m_hasSave);
    m_scores = loadHighScores(m_directory);
    const bool muted = loadMuted(m_directory);
    if (muted != m_muted) {
        m_muted = muted;
        emit mutedChanged();
    }
    const QString difficulty = loadDifficulty(m_directory);
    if (difficulty != m_difficulty) {
        m_difficulty = difficulty;
        emit difficultyChanged();
    }
    const bool hadSuspended = m_hasSuspended;
    m_hasSuspended = !loadSuspended(m_directory).isEmpty();
    if (!m_hasSuspended) {
        // A damaged file is no suspended game: it is removed so it
        // cannot be mistaken for one later.
        removeSuspended(m_directory);
    }
    emit saveChanged();
    emit highScoresChanged();
    if (hadSuspended != m_hasSuspended) {
        emit suspendedChanged();
    }
}

void GameStore::setMuted(bool muted)
{
    if (muted == m_muted) {
        return;
    }
    m_muted = muted;
    emit mutedChanged();
    // A setting, written when it is switched: never in the game loop.
    writeMuted(m_directory, m_muted);
}

void GameStore::setDifficulty(const QString &difficulty)
{
    const QString value = normalizeDifficulty(difficulty);
    if (value == m_difficulty) {
        return;
    }
    m_difficulty = value;
    emit difficultyChanged();
    writeDifficulty(m_directory, m_difficulty);
}

QVariantList GameStore::highScores() const
{
    QVariantList list;
    for (const HighScore &entry : m_scores) {
        list.append(QVariantMap{{QStringLiteral("name"), entry.name}, {QStringLiteral("score"), entry.score}, {QStringLiteral("difficulty"), entry.difficulty}});
    }
    return list;
}

bool GameStore::saveProgress(int level, int pearls, int air, const QStringList &unlocked)
{
    SaveGame save;
    save.level = std::max(0, level);
    save.pearls = std::max(0, pearls);
    save.air = std::clamp(air, 1, kMaxAir);
    save.unlocked = unlocked;
    if (!writeSaveGame(m_directory, save)) {
        return false;
    }
    m_save = save;
    m_hasSave = true;
    emit saveChanged();
    return true;
}

bool GameStore::newGame()
{
    if (QFile::exists(fileIn(m_directory, QStringLiteral("savegame.json"))) && !QFile::remove(fileIn(m_directory, QStringLiteral("savegame.json")))) {
        return false;
    }
    m_save = {};
    m_hasSave = false;
    emit saveChanged();
    return true;
}

bool GameStore::suspendGame(const QString &json)
{
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(json.toUtf8(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject() || document.object().isEmpty()) {
        return false;
    }
    if (!writeSuspended(m_directory, document.object())) {
        return false;
    }
    if (!m_hasSuspended) {
        m_hasSuspended = true;
        emit suspendedChanged();
    }
    return true;
}

QString GameStore::takeSuspended()
{
    // Cleared first and whatever happens next: a suspended game that
    // cannot be read must not be offered again.
    const QJsonObject game = loadSuspended(m_directory);
    const bool removed = removeSuspended(m_directory);
    const bool had = m_hasSuspended;
    m_hasSuspended = !removed && QFile::exists(fileIn(m_directory, QStringLiteral("suspended.json")));
    if (had != m_hasSuspended) {
        emit suspendedChanged();
    }
    // Single use: when the file could not be removed it is not handed out.
    if (!removed || game.isEmpty()) {
        return {};
    }
    return QString::fromUtf8(QJsonDocument(game).toJson(QJsonDocument::Compact));
}

bool GameStore::discardSuspended()
{
    if (!m_hasSuspended && !QFile::exists(fileIn(m_directory, QStringLiteral("suspended.json")))) {
        return true;
    }
    if (!removeSuspended(m_directory)) {
        return false;
    }
    if (m_hasSuspended) {
        m_hasSuspended = false;
        emit suspendedChanged();
    }
    return true;
}

bool GameStore::qualifies(int score) const
{
    return qualifiesForHighScores(m_scores, score);
}

int GameStore::submitScore(const QString &name, int score)
{
    if (!qualifiesForHighScores(m_scores, score)) {
        return 0;
    }
    int rank = 0;
    const QList<HighScore> table = insertHighScore(m_scores, name, score, &rank, m_difficulty);
    if (!writeHighScores(m_directory, table)) {
        return 0;
    }
    m_scores = table;
    emit highScoresChanged();
    return rank;
}

} // namespace seabass::gui::game
