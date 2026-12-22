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

    if (failures == 0) {
        std::cout << "game_store_test: all good\n";
    }
    return failures == 0 ? 0 : 1;
}
