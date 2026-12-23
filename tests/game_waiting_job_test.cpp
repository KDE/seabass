// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// WaitingJob: the state a long operation shows the game.

#include "gui/waiting_job.hpp"

#include <QCoreApplication>
#include <QStringList>

#include <iostream>

using seabass::gui::WaitingJob;

static int failures = 0;

static void check(bool ok, const char *what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        ++failures;
    }
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);

    WaitingJob job;
    QStringList seen;
    QObject::connect(&job, &WaitingJob::stateChanged, [&] { seen << QStringLiteral("state"); });
    QObject::connect(&job, &WaitingJob::progressChanged, [&] { seen << QStringLiteral("progress"); });
    QObject::connect(&job, &WaitingJob::messageChanged, [&] { seen << QStringLiteral("message"); });
    QObject::connect(&job, &WaitingJob::titleChanged, [&] { seen << QStringLiteral("title"); });

    // A fresh job is running and does not know how far along it is.
    check(job.state() == WaitingJob::Running, "fresh job is running");
    check(job.progress() == -1.0, "fresh job is indeterminate");

    job.begin(QStringLiteral("Backup"));
    check(job.title() == QStringLiteral("Backup"), "begin sets the title");
    check(seen == QStringList{QStringLiteral("title")}, "begin signals only what changed");

    // Progress is clamped; anything below zero means unknown.
    seen.clear();
    job.setProgress(0.25);
    check(job.progress() == 0.25, "progress is stored");
    check(seen == QStringList{QStringLiteral("progress")}, "progress signals once");
    seen.clear();
    job.setProgress(0.25);
    check(seen.isEmpty(), "same progress does not signal");
    job.setProgress(7.0);
    check(job.progress() == 1.0, "progress above 1 is clamped");
    job.setProgress(-0.3);
    check(job.progress() == -1.0, "negative progress means unknown");

    // Done: complete, message set, and it sticks.
    job.setProgress(0.5);
    seen.clear();
    job.finish(QStringLiteral("Backup done"));
    check(job.state() == WaitingJob::Done, "finish gives Done");
    check(job.progress() == 1.0, "Done is complete");
    check(job.message() == QStringLiteral("Backup done"), "Done keeps its message");
    check(seen.contains(QStringLiteral("state")) && seen.contains(QStringLiteral("message")), "finish signals state and message");
    job.fail(QStringLiteral("late failure"));
    check(job.state() == WaitingJob::Done, "a finished job cannot fail afterwards");
    job.setProgress(0.1);
    check(job.progress() == 1.0, "a finished job ignores progress");

    // Restarting resets everything.
    job.begin(QStringLiteral("Backup"));
    check(job.state() == WaitingJob::Running && job.progress() == -1.0 && job.message().isEmpty(), "begin resets");

    // Failed: message kept, sticky.
    job.setProgress(0.4);
    job.fail(QStringLiteral("Stick removed"));
    check(job.state() == WaitingJob::Failed, "fail gives Failed");
    check(job.message() == QStringLiteral("Stick removed"), "Failed keeps its message");
    check(job.progress() == 0.4, "Failed keeps where it got to");
    job.finish(QStringLiteral("nope"));
    check(job.state() == WaitingJob::Failed, "a failed job cannot finish afterwards");

    if (failures == 0) {
        std::cout << "game_waiting_job_test: all passed\n";
    }
    return failures == 0 ? 0 : 1;
}
