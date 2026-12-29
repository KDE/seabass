// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <system_error>

#include "application/bounded_look.hpp"
#include "application/ports/cancellation_token.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/seabass_paths.hpp"

namespace seabass::application
{

// What is at the target's place at a look before the first write or before the
// extras go. A target that went is not another stick: asked for its number it
// tells none, and one that comes at that very moment is not looked at.
enum class TargetLook {
    TheOnePicked,
    Gone,
    Another,
    // No answer in time (#637): nobody knows, so nothing is written.
    Silent,
    Cancelled,
};

struct TargetToLookAt
{
    // RestoreOptions::targetRefusal. Unset: no look at all.
    std::function<std::string()> refusal;
    std::filesystem::path root;
    bool isStick = false;
    CancellationToken cancel = CancellationToken::none();
};

inline TargetLook lookAtTarget(const TargetToLookAt &target, std::string &refusal)
{
    refusal.clear();
    if (!target.refusal) {
        return TargetLook::TheOnePicked;
    }
    struct Seen
    {
        std::string refusal;
        bool gone = false;
    };
    const auto look = lookWithin(driveAnswersWithin(), target.cancel, [ask = target.refusal, root = target.root, isStick = target.isStick] {
        Seen seen;
        seen.refusal = ask();
        std::error_code ec;
        seen.gone = !std::filesystem::is_directory(infrastructure::longPathSafe(root), ec)
            // A mount point that stayed after its stick went.
            || (!seen.refusal.empty() && isStick && !infrastructure::paths::isStickRoot(root, ec));
        return seen;
    });
    if (!look.answer) {
        return look.cancelled ? TargetLook::Cancelled : TargetLook::Silent;
    }
    refusal = look.answer->refusal;
    if (look.answer->gone) {
        return TargetLook::Gone;
    }
    return refusal.empty() ? TargetLook::TheOnePicked : TargetLook::Another;
}

// The start of what is said of a target that is Silent, and its end. Never to
// unplug first: another program may be writing to it, and then it is busy.
inline std::string targetIsSilent(const std::string &label, bool isStick)
{
    if (!isStick) {
        return "The folder you picked doesn't answer. ";
    }
    return (label.empty() ? std::string("The USB stick you picked") : "USB stick " + label) + " doesn't answer. ";
}
inline std::string whatToDoWithASilentTarget(bool isStick)
{
    return isStick ? "Try again in a moment. If it still doesn't answer and nothing is being copied to it, unplug it, plug it "
                     "back in and start again."
                   : "Try again in a moment. If it still doesn't answer, check the drive it is on.";
}

}  // namespace seabass::application
