// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// seabass-cli's own source, whole, with its main() under a name a test can
// call. So a test runs a command in its own process, with the made-up full
// stick and failing writes the library offers tests, and the program that
// ships needs no switch for them.

#define main seabassCliMain
#include "../src/cli/main.cpp"
