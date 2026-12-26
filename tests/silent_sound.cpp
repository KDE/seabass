// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Among the sources of every test program that has the player, the game's
// sound or the metronome in it (CMakeLists.txt adds it, at the end): what
// they play is not heard, however the program is started. Before main().

#include "../src/infrastructure/audio/silent_sound.hpp"

namespace
{
[[maybe_unused]] const bool silenced = [] {
    seabass::infrastructure::audio::silenceSoundForTesting();
    return true;
}();
}  // namespace
