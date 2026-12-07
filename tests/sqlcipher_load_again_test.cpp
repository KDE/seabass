// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Every OneLibrary read and write makes a SqlCipherLibrary of its own, one
// after another for as long as Seabass runs. On Windows, MSYS2's library
// did not start any more at the 269th.

#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"

#include <cstdio>
#include <exception>

int main()
{
    constexpr int Loads = 400;
    for (int i = 1; i <= Loads; ++i) {
        try {
            const seabass::infrastructure::onelibrary::SqlCipherLibrary library;
        } catch (const std::exception &e) {
            std::fprintf(stderr, "FAILED: load %d of %d: %s\n", i, Loads, e.what());
            return 1;
        }
    }
    std::printf("sqlcipher_load_again_test: %d loads, one after another: OK\n", Loads);
    return 0;
}
