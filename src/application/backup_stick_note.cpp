// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/backup_stick_note.hpp"

namespace seabass::application
{

namespace
{

std::string oneSpelling(const std::string &uuid)
{
    std::string out;
    for (const char c : uuid) {
        if (c != '-') {
            out += c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        }
    }
    return out;
}

}  // namespace

bool isNotedStick(const StickIdentity &noted, const StickIdentity &now)
{
    if (!noted.explicitLibraryId.empty() || !now.explicitLibraryId.empty()) {
        return false;  // a folder, not a stick
    }
    const std::string uuid = oneSpelling(noted.filesystemUuid);
    if (uuid != oneSpelling(now.filesystemUuid)) {
        return false;
    }
    if (noted.hardwareSerial.empty() || now.hardwareSerial.empty()) {
        return !uuid.empty();
    }
    return noted.hardwareSerial == now.hardwareSerial;
}

bool noteCounts(const BackupStickNote &note, const StickIdentity &mainStick, const StickIdentity &backup)
{
    return isNotedStick(note.mainStick, mainStick) && isNotedStick(note.backup, backup) && !isNotedStick(mainStick, backup);
}

}  // namespace seabass::application
