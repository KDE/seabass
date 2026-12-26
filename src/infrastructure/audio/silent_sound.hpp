// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <atomic>

namespace seabass::infrastructure::audio
{

namespace detail
{
inline std::atomic<bool> soundSilenced{false};
}

// Whether what this program plays is to stay unheard. Never in the
// application: only the test programs say so, by having
// tests/silent_sound.cpp among their sources, and it is no setting and no
// environment variable. Everything runs as it would (the player's clock,
// its signals, the samples a QAudioBufferOutput hands out, the volume it
// tells); only the output is muted.
//
// Whoever makes a sound output asks this. no_loud_tests_test holds them to it.
inline bool soundSilenced()
{
    return detail::soundSilenced.load();
}

inline void silenceSoundForTesting()
{
    detail::soundSilenced.store(true);
}

}  // namespace seabass::infrastructure::audio
