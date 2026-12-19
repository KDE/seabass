// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>

#include <string_view>

#include "domain/product_names.hpp"

namespace seabass::gui
{

// A product name from domain/product_names.hpp as a QString, for C++
// code that writes it into a message. QtCore only: this header is
// included from edit-session sources that do not link QtQml.
inline QString productName(std::string_view name)
{
    return QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size()));
}

}  // namespace seabass::gui
