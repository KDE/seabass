// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The one spelling of each product name (#358), pinned against fixed
// strings: domain/product_names.hpp is where every user-facing text
// takes the name from, so a change here is a change on every screen.
// no_product_name_spelling_test refuses the old spellings in src/; this
// pins what the constants actually say.
#include <iostream>
#include <string>

#include "domain/product_names.hpp"

int main()
{
    using namespace seabass::domain::product_names;
    int failures = 0;
    const auto check = [&](std::string_view actual, std::string_view expected, const char *what) {
        if (actual != expected) {
            std::cerr << "FAIL: " << what << " is \"" << actual << "\", expected \"" << expected << "\"\n";
            ++failures;
        }
    };
    check(kEngineDj, "Engine DJ", "kEngineDj (the product, and the format in a list or combo)");
    check(kEngineDjLibrary, "Engine DJ library", "kEngineDjLibrary (the data on the stick)");
    check(kEngineDjOs, "Engine DJ OS", "kEngineDjOs (the players' system)");
    check(kEngineDjDesktop, "Engine DJ Desktop", "kEngineDjDesktop (the desktop software)");
    check(kRekordbox, "rekordbox", "kRekordbox (lowercase always)");
    if (failures > 0) {
        return 1;
    }
    std::cout << "product names spelled once, as the rule table says\n";
    return 0;
}
