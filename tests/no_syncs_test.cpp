// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// That ctest's switch for the syncs works (tests/no_syncs.c), both ways:
// registered once as a test like any other and once as one that keeps its
// syncs. A descriptor that is not open tells the two apart: a real sync
// refuses it, one that does nothing does not look at it.

#include <fcntl.h>
#include <unistd.h>

#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>

namespace
{

constexpr int NotOpen = 1000000;

template<typename Sync>
bool isReal(Sync sync)
{
    errno = 0;
    return sync() == -1 && errno == EBADF;
}

int realSyncs()
{
    return isReal([] { return ::fsync(NotOpen); }) + isReal([] { return ::fdatasync(NotOpen); })
        + isReal([] { return ::syncfs(NotOpen); }) + isReal([] { return ::sync_file_range(NotOpen, 0, 0, 0); });
}

}  // namespace

int main(int argc, char **argv)
{
    const char *all = std::getenv("SEABASS_TESTS_REAL_SYNCS");
    const bool wantsReal = (argc > 1 && std::string(argv[1]) == "real") || (all && *all && std::string(all) != "0");
    const int expected = wantsReal ? 4 : 0;
    assert(realSyncs() == expected);
    std::thread([&] { assert(realSyncs() == expected); }).join();
    // Nothing else changed: another call still says what is wrong.
    errno = 0;
    assert(::fcntl(NotOpen, F_GETFD) == -1 && errno == EBADF);
    std::cout << (wantsReal ? "syncs are real\n" : "syncs do nothing\n");
    return 0;
}
