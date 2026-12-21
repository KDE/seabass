// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <string>

namespace seabass::application
{

// Port for a persistent, append-only record of mutating operations
// Seabass performs (writes, backups) -- distinct from the terminal
// report, which is ephemeral. Every write should log what it did here, in
// enough detail to reconstruct it later without Seabass running.
class OperationLog
{
public:
    virtual ~OperationLog() = default;
    virtual void record(const std::string &message) = 0;
    // Between two steps of a work: a log that keeps a file open may let go of it (a stick's, on Windows, so
    // the stick can be pulled). The next record() opens it again. Most logs have nothing to let go of.
    virtual void release() {}
};

}  // namespace seabass::application
