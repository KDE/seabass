// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <string>

namespace seabass::infrastructure
{

// For tests: a file that cannot be opened to read it, as Windows refuses
// one another program holds with no sharing (#271). Asked by readWhileOpen()
// and by the stamps of a stick's databases. Set before any thread reads.
inline std::function<bool(const std::string &path)> &fileIsUnreadableForTesting()
{
    static std::function<bool(const std::string &)> hook;
    return hook;
}

inline bool unreadableForTesting(const std::string &path)
{
    const auto &hook = fileIsUnreadableForTesting();
    return hook && hook(path);
}

}  // namespace seabass::infrastructure
