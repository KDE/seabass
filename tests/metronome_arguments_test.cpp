// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// `seabass --metronome [file]`: what the command line says. Above all
// that a file whose name starts with a dash can be named, and that a
// start without --metronome, or with options of Qt's, is read as it
// always was.

#include <QCoreApplication>
#include <QStringList>

#include <iostream>

#include "gui/metronome_arguments.hpp"

namespace
{

int failures = 0;

void expect(const QStringList &arguments, bool metronome, const QString &file)
{
    const auto got = seabass::gui::parseMetronomeArguments(arguments);
    if (got.metronome != metronome || got.file != file) {
        ++failures;
        std::cerr << "FAIL: " << arguments.join(QLatin1Char(' ')).toStdString() << "\n  want metronome=" << metronome
                  << " file='" << file.toStdString() << "'\n  got  metronome=" << got.metronome << " file='"
                  << got.file.toStdString() << "'\n";
    }
}

} // namespace

int main()
{
    using L = QStringList;
    expect(L{"seabass"}, false, {});
    expect(L{"seabass", "--metronome"}, true, {});
    expect(L{"seabass", "--metronome", "file.mp3"}, true, "file.mp3");
    expect(L{"seabass", "file.mp3", "--metronome"}, true, "file.mp3");
    expect(L{"seabass", "--metronome", "--", "-name.mp3"}, true, "-name.mp3");
    expect(L{"seabass", "--metronome", "--", "--metronome"}, true, "--metronome");
    // Without --metronome nothing is read, whatever else is there; and
    // after a "--" --metronome is a file's name.
    expect(L{"seabass", "file.mp3"}, false, {});
    expect(L{"seabass", "--", "--metronome"}, false, {});
    // Options of Qt's and unknown ones do not end the parse and are
    // not the file.
    expect(L{"seabass", "-style", "Fusion"}, false, {});
    expect(L{"seabass", "-qmljsdebugger=port:1234", "--whatever"}, false, {});
    expect(L{"seabass", "--metronome", "-qmljsdebugger=port:1234", "file.mp3"}, true, "file.mp3");
    expect(L{"seabass", "-platform=offscreen", "--metronome", "--unknown", "a.mp3", "b.mp3"}, true, "a.mp3");
    // A value of an option that is not known cannot be told from a
    // file. Qt takes its own options and their values out of the
    // arguments before the application sees them, which this test
    // cannot show: it has no QGuiApplication.
    expect(L{"seabass", "--metronome", "--unknown", "value", "file.mp3"}, true, "value");
    // Written with one dash or given a value it does not take, it is
    // still the metronome that was asked for.
    expect(L{"seabass", "-metronome", "file.mp3"}, true, "file.mp3");
    expect(L{"seabass", "--metronome=x", "file.mp3"}, true, "file.mp3");
    return failures == 0 ? 0 : 1;
}
