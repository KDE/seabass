// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <string>

namespace seabass::application
{

// Who a stick *is*, as opposed to where it currently sits (devicePath and
// mountPoint are reassigned on every replug). Two uses:
//
//  - libraryId(): the key for a library's edit-lock cookie and for "is this
//    the same library" questions. Same rule as StickHardwareInfo::
//    stickIdentifier (filesystem UUID, else label + capacity), so the
//    backup archive's manifest identifier and the lock cookie agree.
//  - isSameStick(): "the exact same physical stick is back", for the
//    stick-removed-while-editing dialog. A content fingerprint is
//    deliberately NOT part of this: the point is to notice a *different*
//    stick that happens to carry the same library.
//
// Every field is best-effort and may be empty; strength() says how much
// the answer can be trusted, so the UI can say "verified by serial number"
// vs "matched by label and size only".
struct StickIdentity
{
    std::string hardwareSerial;   // USB device serial (udev ID_SERIAL_SHORT, STORAGE_DEVICE_DESCRIPTOR); "" if unknown
    std::string filesystemUuid;   // ID_FS_UUID / Windows volume serial as 8 hex digits; "" if none
    std::string label;
    // Set instead of every hardware field when the library is an ordinary
    // directory the user opened rather than a stick that was detected
    // (see MediaController::openFolder). Its absolute path is the only
    // stable identity such a library has, so the caller derives an id
    // from that and puts it here; libraryId() then returns it verbatim.
    // Deliberately not stuffed into filesystemUuid: that would report an
    // identity strength this library has not earned.
    std::string explicitLibraryId;
    std::uint64_t capacityBytes = 0;
    // The label as libraryId() spells it, where that is not `label`: on
    // Linux an id made of label and size has "_" for a space, and staged
    // edits, locks and history are kept under it (#660). Empty: `label`.
    std::string labelInId = {};

    enum class Strength {
        Hardware,    // a hardware serial is known
        Filesystem,  // only the filesystem UUID is known
        Weak,        // label + capacity only
        Folder,      // an ordinary directory, identified by its path
        None,        // nothing at all (no label either)
    };

    Strength strength() const
    {
        // Checked before the hardware fields because a folder library has
        // none of them, and because "which directory" is the whole of its
        // identity -- there is no physical thing to be more sure about.
        if (!explicitLibraryId.empty()) {
            return Strength::Folder;
        }
        if (!hardwareSerial.empty()) {
            return Strength::Hardware;
        }
        if (!filesystemUuid.empty()) {
            return Strength::Filesystem;
        }
        if (!label.empty()) {
            return Strength::Weak;
        }
        return Strength::None;
    }

    // The id that tells this stick apart from every other one, or empty
    // when it has none (weak or nothing): a folder's path, else the
    // filesystem UUID, else the hardware serial. The spelling
    // EditSessionRegistry::strongStickIdentityAt() compares.
    std::string strongId() const
    {
        switch (strength()) {
        case Strength::Folder:
            return explicitLibraryId;
        case Strength::Hardware:
            return filesystemUuid.empty() ? "serial:" + hardwareSerial : filesystemUuid;
        case Strength::Filesystem:
            return filesystemUuid;
        default:
            return {};
        }
    }

    static const char *strengthName(Strength strength)
    {
        switch (strength) {
        case Strength::Hardware:
            return "hardware";
        case Strength::Filesystem:
            return "filesystem";
        case Strength::Weak:
            return "weak";
        case Strength::Folder:
            return "folder";
        case Strength::None:
            return "none";
        }
        return "none";
    }

    // Never empty for a stick that has at least a label; empty only when
    // there is genuinely nothing to key on (a blank, unlabelled drive).
    std::string libraryId() const
    {
        if (!explicitLibraryId.empty()) {
            return explicitLibraryId;
        }
        if (!filesystemUuid.empty()) {
            return filesystemUuid;
        }
        if (!label.empty()) {
            return idLabel() + "-" + std::to_string(capacityBytes);
        }
        return {};
    }

    // The "exact same stick" rule, strongest evidence first:
    //  1. both sides know a hardware serial: the serials must match, and
    //     if both also know a filesystem UUID those must match too (a
    //     reformatted stick is not "the same stick" for editing purposes:
    //     whatever was on it is gone).
    //  2. otherwise both sides know a filesystem UUID: those must match.
    //  3. otherwise label and capacity must match (weak; the caller should
    //     say so).
    bool isSameStick(const StickIdentity &other) const
    {
        // A folder library is the same library only when it is the same
        // folder. Checked first and on its own: without this, two browsed
        // backups of one stick share a label and a capacity of zero, and
        // the label rule below would call them the same stick.
        if (!explicitLibraryId.empty() || !other.explicitLibraryId.empty()) {
            return explicitLibraryId == other.explicitLibraryId;
        }
        if (!hardwareSerial.empty() && !other.hardwareSerial.empty()) {
            if (hardwareSerial != other.hardwareSerial) {
                return false;
            }
            if (!filesystemUuid.empty() && !other.filesystemUuid.empty()) {
                return filesystemUuid == other.filesystemUuid;
            }
            return true;
        }
        if (!filesystemUuid.empty() && !other.filesystemUuid.empty()) {
            return filesystemUuid == other.filesystemUuid;
        }
        if (label.empty() || other.label.empty()) {
            return false;
        }
        // Or as the id has it: one written down before #660 has only that.
        return (label == other.label || idLabel() == other.idLabel()) && capacityBytes == other.capacityBytes;
    }

    const std::string &idLabel() const { return labelInId.empty() ? label : labelInId; }

    // Whether the numbers of the two say that they are two sticks. Not the
    // opposite of isSameStick(): a number only one of them has, a label or
    // a size says nothing here, and neither does a folder, whose id is its
    // path. Exact copies of a stick have the same volume number, so the USB
    // serials are compared too. Sticks without any number stay a known
    // limit (#626).
    bool isAnotherThan(const StickIdentity &other) const
    {
        if (!explicitLibraryId.empty() || !other.explicitLibraryId.empty()) {
            return false;
        }
        if (!hardwareSerial.empty() && !other.hardwareSerial.empty() && hardwareSerial != other.hardwareSerial) {
            return true;
        }
        return !filesystemUuid.empty() && !other.filesystemUuid.empty() && filesystemUuid != other.filesystemUuid;
    }

    // Whether it has a number to be told apart by: a volume number, a USB
    // serial, or a folder's path.
    bool hasNumber() const
    {
        return !explicitLibraryId.empty() || !filesystemUuid.empty() || !hardwareSerial.empty();
    }

    // Whether the two can't be told to be one stick or two: a number is
    // known, but none that both have. Before something is deleted, that is
    // no better than another stick. Two without any number are not in
    // doubt here: there is nothing to compare, at any time.
    bool isInDoubtAgainst(const StickIdentity &other) const
    {
        if (!explicitLibraryId.empty() || !other.explicitLibraryId.empty()) {
            return false;
        }
        const bool comparable = (!hardwareSerial.empty() && !other.hardwareSerial.empty())
                                || (!filesystemUuid.empty() && !other.filesystemUuid.empty());
        return !comparable && (hasNumber() || other.hasNumber());
    }

    // A library id as a safe file name: letters, digits, '-', '_' and '.'
    // survive; everything else becomes '_'. Never empty for a non-empty
    // input.
    static std::string sanitizeForFileName(const std::string &id)
    {
        std::string out;
        out.reserve(id.size());
        for (unsigned char c : id) {
            bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-'
                || c == '_' || c == '.';
            out.push_back(keep ? static_cast<char>(c) : '_');
        }
        if (out == "." || out == "..") {
            out = "_" + out;
        }
        return out;
    }
};

}  // namespace seabass::application
