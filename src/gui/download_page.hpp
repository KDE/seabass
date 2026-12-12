// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>

namespace seabass::gui
{

// Where the website offers the newest Seabass. One place: the update check
// (UpdateChecker::downloadPage) and the dialogs that point there.
inline QString seabassDownloadPage()
{
    return QStringLiteral("https://vizzzion.org/seabass/get-it.html");
}

}  // namespace seabass::gui
