// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <string_view>

// The one spelling of each product name in user-facing text (#358).
// Every string that names a product takes it from here, so the name is
// defined once: the GUI's FormatLabels.qml hands the same constants to
// QML (through gui/ProductNames), and all C++ code reads them from this
// header. The domain layer must not depend on the GUI, so these are
// plain string_views; the GUI converts with gui::productName().
//
// Which constant is which:
// - kEngineDj: the product, and the format in a list or combo.
// - kEngineDjLibrary: the data on the stick.
// - kEngineDjOs: the players' system, only when that is meant (a
//   firmware version).
// - kEngineDjDesktop: the desktop software, only when that is meant.
// - kRekordbox: AlphaTheta's software and format, lowercase always, also
//   at the start of a sentence and in titles.
//
// Bare "Engine" stays allowed inside a sentence once the full name has
// appeared in the same text. Internal format strings ("engine",
// "rekordbox", "onelibrary"), property names, file names and log keys
// that other code parses are not product names and stay as they are.
//
// Official names: enginedj.com (Engine DJ Desktop, Engine DJ OS),
// alphatheta.com/en/company/trademarks (rekordbox).
namespace seabass::domain::product_names
{

inline constexpr std::string_view kEngineDj = "Engine DJ";
inline constexpr std::string_view kEngineDjLibrary = "Engine DJ library";
inline constexpr std::string_view kEngineDjOs = "Engine DJ OS";
inline constexpr std::string_view kEngineDjDesktop = "Engine DJ Desktop";
inline constexpr std::string_view kRekordbox = "rekordbox";

}  // namespace seabass::domain::product_names
