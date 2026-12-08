// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// While one lives, the databases libdjinterop opens on this thread are
// opened read-only (djinterop_open_hook.hpp). Only around the open itself:
// see engine_open_for_reading.hpp.
class DjinteropOpensReadOnly
{
public:
    explicit DjinteropOpensReadOnly(bool readOnly) : m_before(active()) { active() = readOnly; }
    ~DjinteropOpensReadOnly() { active() = m_before; }
    DjinteropOpensReadOnly(const DjinteropOpensReadOnly &) = delete;
    DjinteropOpensReadOnly &operator=(const DjinteropOpensReadOnly &) = delete;

    static bool &active()
    {
        static thread_local bool readOnly = false;
        return readOnly;
    }

private:
    bool m_before;
};
