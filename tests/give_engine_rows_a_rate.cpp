// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// giveRowsASampleRate() (engine_rates_fixture.hpp) for the tests CMake
// scripts run.
//
// usage: give_engine_rows_a_rate <copied Engine library>

#include "engine_rates_fixture.hpp"

int main(int argc, char **argv)
{
    if (argc != 2) {
        return 2;
    }
    seabass::testing::giveRowsASampleRate(seabass::pathFromUtf8(argv[1]));
    return 0;
}
