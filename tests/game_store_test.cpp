// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The game's files: saved game round trip, damaged files start fresh, the
// top ten is ordered and cut at ten, a write that cannot happen reports it.

#include "gui/game_store.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QVariantMap>

#include <iostream>

using namespace seabass::gui::game;

namespace
{
int failures = 0;

void check(bool ok, const char *what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

void writeRaw(const QString &path, const QByteArray &bytes)
{
    QFile f(path);
    if (f.open(QIODevice::WriteOnly)) {
        f.write(bytes);
    }
}

void saveGameTests(const QString &dir)
{
    bool found = true;
    SaveGame fresh = loadSaveGame(dir, &found);
    check(!found && fresh == SaveGame{}, "no file is a fresh game");

    SaveGame save;
    save.level = 2;
    save.pearls = 41;
    save.air = 7;
    save.unlocked = {QStringLiteral("shallows"), QStringLiteral("reef"), QStringLiteral("trench")};
    QString error;
    check(writeSaveGame(dir, save, &error), "write save");
    found = false;
    check(loadSaveGame(dir, &found) == save && found, "save round trip");

    const QString path = dir + QStringLiteral("/savegame.json");
    for (const QByteArray &bad : {QByteArray(), QByteArray("{not json"), QByteArray("[1,2,3]"), QByteArray("\"text\""),
                                  QByteArray("{\"level\":\"x\",\"pearls\":[],\"air\":null}"), QByteArray(70000, '{')}) {
        writeRaw(path, bad);
        found = true;
        check(loadSaveGame(dir, &found) == SaveGame{} && !found, "damaged save is a fresh game");
    }

    writeRaw(path, QByteArray("{\"format\":1,\"level\":1,\"pearls\":5,\"air\":99,\"unlocked\":[\"a\"]}"));
    check(loadSaveGame(dir).air == kMaxAir, "air is clamped");
}

void failureTests(const QString &base)
{
    // A folder where the file should go: the write must fail and say so.
    const QString dir = base + QStringLiteral("/blocked");
    QDir().mkpath(dir + QStringLiteral("/savegame.json"));
    QString error;
    check(!writeSaveGame(dir, SaveGame{}, &error) && !error.isEmpty(), "write fails with a folder in the way");
    check(loadSaveGame(dir) == SaveGame{}, "folder in the way reads as fresh game");
}

void highScoreTests(const QString &dir)
{
    check(loadHighScores(dir).isEmpty(), "no scores yet");

    QList<HighScore> table;
    int rank = -1;
    for (int i = 1; i <= 12; ++i) {
        table = insertHighScore(table, QStringLiteral("P%1").arg(i), i * 10, &rank);
    }
    check(table.size() == kMaxHighScores, "table is cut to ten");
    check(table.first().score == 120 && table.last().score == 30, "table is best first");
    check(rank == 1, "last entry was the best");

    table = insertHighScore(table, QStringLiteral("low"), 5, &rank);
    check(rank == 0 && table.size() == kMaxHighScores, "too low does not place");
    check(!qualifiesForHighScores(table, 30), "equal to the last does not qualify");
    check(qualifiesForHighScores(table, 31), "above the last qualifies");

    table = insertHighScore(table, QStringLiteral("tie"), 120, &rank);
    check(rank == 2 && table.at(0).name == QStringLiteral("P12"), "a tie goes below the earlier entry");

    table = insertHighScore(table, QStringLiteral("   "), 500, &rank);
    check(table.first().name == QStringLiteral("ANON"), "empty name is ANON");
    table = insertHighScore(table, QStringLiteral("  averyveryverylongname "), 600, &rank);
    check(table.first().name.size() == kMaxNameLength, "name is cut to twelve");

    QString error;
    check(writeHighScores(dir, table, &error), "write scores");
    check(loadHighScores(dir) == table, "scores round trip");

    writeRaw(dir + QStringLiteral("/highscores.json"), QByteArray("{broken"));
    check(loadHighScores(dir).isEmpty(), "damaged table is empty");

    // A hand-edited file is sorted and cut when read.
    QByteArray many = "{\"format\":1,\"scores\":[";
    for (int i = 0; i < 15; ++i) {
        many += QByteArray(i ? "," : "") + "{\"name\":\"n" + QByteArray::number(i) + "\",\"score\":" + QByteArray::number(i) + "}";
    }
    many += "]}";
    writeRaw(dir + QStringLiteral("/highscores.json"), many);
    const QList<HighScore> loaded = loadHighScores(dir);
    check(loaded.size() == kMaxHighScores && loaded.first().score == 14, "loaded table is sorted and cut");
}

void mutedAndStoreTests(const QString &dir)
{
    check(!loadMuted(dir), "sound is on by default");
    check(writeMuted(dir, true), "write muted");
    check(loadMuted(dir), "muted round trip");

    GameStore store;
    store.setDirectory(dir);
    check(store.muted(), "store reads muted");
    check(!store.hasSave(), "store has no save");
    check(store.saveProgress(1, 9, 4, {QStringLiteral("shallows")}), "store saves");
    check(store.hasSave() && store.level() == 1 && store.pearls() == 9 && store.air() == 4, "store shows the save");

    GameStore again;
    again.setDirectory(dir);
    check(again.hasSave() && again.pearls() == 9, "a second store reads it back");
    check(again.newGame() && !again.hasSave(), "new game forgets the save");
    check(!QFile::exists(dir + QStringLiteral("/savegame.json")), "new game removes the file");
    check(again.submitScore(QStringLiteral("ann"), 10) == 1, "submitScore returns the place");
    again.setMuted(false);
    check(!loadMuted(dir), "unmuting is stored");

    GameStore unset;
    unset.setDirectory(dir);
    unset.setDirectory(QString());
    check(!unset.directory().isEmpty() && unset.directory() == defaultGameDirectory(),
          "an empty folder falls back to the default one, so the game still saves");
}

void difficultyTests(const QString &dir)
{
    check(loadDifficulty(dir) == QStringLiteral("normal"), "difficulty is normal by default");
    check(normalizeDifficulty(QStringLiteral("hard")) == QStringLiteral("hard"), "hard is known");
    check(normalizeDifficulty(QStringLiteral("HARD")) == QStringLiteral("normal"), "unknown spelling is normal");

    check(writeDifficulty(dir, QStringLiteral("hard")), "write difficulty");
    check(loadDifficulty(dir) == QStringLiteral("hard"), "difficulty round trip");
    // The two settings share a file: one write must not drop the other.
    check(writeMuted(dir, true), "write muted next to difficulty");
    check(loadDifficulty(dir) == QStringLiteral("hard") && loadMuted(dir), "muted write keeps the difficulty");
    check(writeDifficulty(dir, QStringLiteral("easy")), "write easy");
    check(loadMuted(dir) && loadDifficulty(dir) == QStringLiteral("easy"), "difficulty write keeps muted");

    const QString path = dir + QStringLiteral("/settings.json");
    for (const QByteArray &bad : {QByteArray("{\"difficulty\":\"brutal\"}"), QByteArray("{\"difficulty\":3}"), QByteArray("{broken"), QByteArray()}) {
        writeRaw(path, bad);
        check(loadDifficulty(dir) == QStringLiteral("normal"), "junk difficulty falls back to normal");
    }
    check(writeDifficulty(dir, QStringLiteral("nonsense")) && loadDifficulty(dir) == QStringLiteral("normal"), "writing junk stores normal");

    GameStore store;
    store.setDirectory(dir);
    check(store.difficulty() == QStringLiteral("normal"), "store starts on normal");
    int changes = 0;
    QObject::connect(&store, &GameStore::difficultyChanged, [&] { ++changes; });
    store.setDifficulty(QStringLiteral("hard"));
    check(store.difficulty() == QStringLiteral("hard") && changes == 1, "store changes difficulty and says so");
    store.setDifficulty(QStringLiteral("hard"));
    check(changes == 1, "same difficulty is no change");
    store.setDifficulty(QStringLiteral("junk"));
    check(store.difficulty() == QStringLiteral("normal"), "store maps junk to normal");
    store.setDifficulty(QStringLiteral("easy"));
    GameStore again;
    again.setDirectory(dir);
    check(again.difficulty() == QStringLiteral("easy"), "a second store reads the difficulty");

    // High scores carry the difficulty they were made on.
    QList<HighScore> table;
    int rank = 0;
    table = insertHighScore(table, QStringLiteral("a"), 10, &rank, QStringLiteral("hard"));
    table = insertHighScore(table, QStringLiteral("b"), 5, &rank, QStringLiteral("bogus"));
    check(table.at(0).difficulty == QStringLiteral("hard") && table.at(1).difficulty == QStringLiteral("normal"), "insert tags the score");
    check(writeHighScores(dir, table) && loadHighScores(dir) == table, "score tag round trip");
    writeRaw(dir + QStringLiteral("/highscores.json"), QByteArray("{\"format\":1,\"scores\":[{\"name\":\"old\",\"score\":7}]}"));
    const QList<HighScore> old = loadHighScores(dir);
    check(old.size() == 1 && old.first().difficulty == QStringLiteral("normal"), "old score file without tag reads normal");

    again.setDifficulty(QStringLiteral("hard"));
    check(again.submitScore(QStringLiteral("zed"), 99) >= 1, "submit on hard");
    const QVariantList shown = again.highScores();
    check(!shown.isEmpty() && shown.first().toMap().value(QStringLiteral("difficulty")).toString() == QStringLiteral("hard"), "store shows the tag");
    check(loadHighScores(dir).first().difficulty == QStringLiteral("hard"), "stored tag is hard");
}

void suspendedTests(const QString &dir)
{
    const QString path = dir + QStringLiteral("/suspended.json");
    GameStore store;
    store.setDirectory(dir);
    check(!store.hasSuspended(), "no suspended game at first");
    check(store.takeSuspended().isEmpty(), "taking nothing gives nothing");
    int changes = 0;
    QObject::connect(&store, &GameStore::suspendedChanged, [&] { ++changes; });

    check(!store.suspendGame(QStringLiteral("not json")) && !store.suspendGame(QStringLiteral("[1,2]")) && !store.suspendGame(QStringLiteral("{}")), "junk is not suspended");
    check(!store.hasSuspended() && !QFile::exists(path), "junk leaves nothing behind");

    // The level checkpoint is a different file and stays as it is.
    check(store.saveProgress(2, 9, 4, {QStringLiteral("shallows")}), "checkpoint saved");
    check(store.suspendGame(QStringLiteral("{\"version\":1,\"state\":{\"score\":12}}")), "suspend");
    check(store.hasSuspended() && changes == 1 && QFile::exists(path), "suspended game exists and is announced");
    check(store.hasSave() && store.level() == 2, "checkpoint untouched by a suspend");

    GameStore other;
    other.setDirectory(dir);
    check(other.hasSuspended(), "a second store sees the suspended game");
    const QString text = store.takeSuspended();
    check(text.contains(QStringLiteral("\"score\":12")), "take returns the game");
    check(!store.hasSuspended() && changes == 2 && !QFile::exists(path), "take deletes it");
    check(store.takeSuspended().isEmpty(), "single use");
    check(store.hasSave() && store.level() == 2, "checkpoint survives take");

    check(store.suspendGame(QStringLiteral("{\"a\":1}")) && store.discardSuspended() && !store.hasSuspended() && !QFile::exists(path), "discard");
    check(store.discardSuspended(), "discard of nothing is fine");

    // A damaged file is no suspended game, and is removed.
    for (const QByteArray &bad : {QByteArray("{broken"), QByteArray(), QByteArray("[1]"), QByteArray("{\"game\":3}"), QByteArray("{\"game\":{}}")}) {
        writeRaw(path, bad);
        GameStore damaged;
        damaged.setDirectory(dir);
        check(!damaged.hasSuspended(), "damaged suspended file is ignored");
        check(!QFile::exists(path), "damaged suspended file is removed");
        writeRaw(path, bad);
        GameStore taker;
        taker.setDirectory(dir + QStringLiteral("/"));
        check(taker.takeSuspended().isEmpty(), "damaged file gives nothing on take");
    }
}
} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QTemporaryDir tmp;
    if (!tmp.isValid()) {
        std::cerr << "no temp dir\n";
        return 2;
    }
    const auto fresh = [&](const char *name) {
        const QString d = tmp.path() + QLatin1Char('/') + QLatin1String(name);
        QDir().mkpath(d);
        return d;
    };
    saveGameTests(fresh("save"));
    failureTests(tmp.path());
    highScoreTests(fresh("scores"));
    mutedAndStoreTests(fresh("store"));
    difficultyTests(fresh("difficulty"));
    suspendedTests(fresh("suspended"));

    if (failures == 0) {
        std::cout << "game_store_test: all good\n";
    }
    return failures == 0 ? 0 : 1;
}
