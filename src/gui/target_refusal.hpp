// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>

#include "application/stick_identity.hpp"

namespace seabass::gui
{

// Where the person picks the target: a copy's in the stick list, a restore's
// in the page's own list of drives.
enum class TargetPickedIn {
    StickList,
    DriveList,
};

// Why nothing may be written to the stick that is at the target's place now:
// a copy or a restore with nothing left over deletes what its source does not
// have, so not onto a stick that was put there after the target was picked
// (#626), nor onto one that can't be told to be the one that was. Empty when
// it may.
inline QString targetRefusal(const application::StickIdentity &picked, const application::StickIdentity &there,
                             const QString &label, TargetPickedIn in)
{
    const QString name = label.isEmpty() ? QStringLiteral("the USB stick you picked") : QStringLiteral("USB stick ") + label;
    if (picked.isAnotherThan(there)) {
        return QStringLiteral("Another stick is where %1 was. The target was not touched. Put %1 back in and start "
                              "again, or %2.")
            .arg(name, in == TargetPickedIn::StickList
                           ? QStringLiteral("go back to the stick list and pick the stick that is there")
                           : QStringLiteral("pick the stick that is there in the list of drives"));
    }
    if (picked.isInDoubtAgainst(there)) {
        return QStringLiteral("Seabass could not make sure that the stick that is there now is %1. The target was not "
                              "touched. %2")
            .arg(name, in == TargetPickedIn::StickList
                           ? QStringLiteral("Go back to the stick list, plug the stick in again if it is not listed, and "
                                            "start from there.")
                           : QStringLiteral("Plug the stick in again, pick it in the list of drives and start again."));
    }
    return {};
}

}  // namespace seabass::gui
