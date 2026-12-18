// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

// musicanalyze::Flags and MUSICANALYZE_DECLARE_FLAG_OPERATORS(): what the
// compiler can say at compile time (static_assert), and the same once
// more at run time with values it cannot see through, on an enum of the
// test's own (in another namespace, as a caller's would be) and on the
// library's flag enum, experimental::GridRefusal.

#include <cstdint>
#include <cstdio>
#include <type_traits>

#include "musicanalyze/experimental/mix.hpp"
#include "musicanalyze/flags.hpp"

namespace caller
{

enum class Part : std::uint8_t {
    None = 0,
    Grid = 1,
    Key = 2,
    Waveform = 4,
};
MUSICANALYZE_DECLARE_FLAG_OPERATORS(Part);
using Parts = musicanalyze::Flags<Part>;

}  // namespace caller

namespace
{

using caller::Part;
using caller::Parts;
using musicanalyze::experimental::GridRefusal;
using musicanalyze::experimental::GridRefusals;

// What each test takes: testFlag(), testAnyFlag() and setFlag() one flag,
// testFlags() and testAnyFlags() a set, such as flags combined with `|`.
template<typename Set, typename Arg>
concept TestFlagTakes = requires(Set set, Arg arg) { set.testFlag(arg); };
template<typename Set, typename Arg>
concept TestAnyFlagTakes = requires(Set set, Arg arg) { set.testAnyFlag(arg); };
template<typename Set, typename Arg>
concept SetFlagTakes = requires(Set set, Arg arg) { set.setFlag(arg); };
template<typename Set, typename Arg>
concept TestFlagsTakes = requires(Set set, Arg arg) { set.testFlags(arg); set.testAnyFlags(arg); };
using Combined = decltype(Part::Grid | Part::Key);
static_assert(TestFlagTakes<Parts, Part> && TestAnyFlagTakes<Parts, Part> && SetFlagTakes<Parts, Part>);
static_assert(!TestFlagTakes<Parts, Combined> && !TestAnyFlagTakes<Parts, Combined> && !SetFlagTakes<Parts, Combined>,
              "a flag test that takes one flag does not take several: testFlags() does");
static_assert(TestFlagsTakes<Parts, Combined> && TestFlagsTakes<Parts, Part>);

// The layout: a set is its enum, nothing more.
static_assert(sizeof(Parts) == sizeof(Part) && sizeof(GridRefusals) == sizeof(GridRefusal));
static_assert(std::is_trivially_copyable_v<Parts> && std::is_standard_layout_v<GridRefusals>);
static_assert(std::is_same_v<Parts::IntType, std::uint8_t> && std::is_same_v<GridRefusals::IntType, unsigned>);

// The operators, on two values and on a set and a value.
static_assert(std::is_same_v<decltype(Part::Grid | Part::Key), Parts>);
static_assert((Part::Grid | Part::Key).toInt() == 3);
static_assert(((Part::Grid | Part::Key) & Part::Key) == Part::Key);
static_assert((Part::Grid & Part::Key) == Part::None);
static_assert(((Part::Grid | Part::Key) ^ Part::Key) == Part::Grid);
static_assert((Part::Grid ^ Part::Grid) == Parts{});
static_assert((~Part::Grid).toInt() == 0xFE);
static_assert((Part::Waveform | Parts(Part::Grid)).toInt() == 5);
static_assert(Parts(Part::Key) != Part::Grid);
static_assert([] {
    Parts parts;
    parts |= Part::Grid;
    parts |= Part::Waveform;
    parts &= ~Parts(Part::Grid);
    parts ^= Part::Key;
    return parts == (Part::Key | Part::Waveform);
}());

// The tests, as QFlags has them.
static_assert((Part::Grid | Part::Key).testFlag(Part::Key) && !(Part::Grid | Part::Key).testFlag(Part::Waveform));
static_assert((Part::Grid | Part::Key).testFlags(Part::Grid | Part::Key) && !Parts(Part::Grid).testFlags(Part::Grid | Part::Key));
static_assert(Parts(Part::Grid).testAnyFlags(Part::Grid | Part::Key) && !Parts(Part::Grid).testAnyFlag(Part::Key));
static_assert(Parts().testFlag(Part::None) && !Parts(Part::Grid).testFlag(Part::None) && !Parts(Part::Grid).testAnyFlag(Part::None));
static_assert(!Parts() && static_cast<bool>(Parts(Part::Key)) && !Parts(Part::None));
static_assert(Parts().setFlag(Part::Key).setFlag(Part::Grid).setFlag(Part::Key, false) == Part::Grid);
static_assert(Parts::fromInt(0x81).testFlag(Part::Grid) && Parts::fromInt(0x81).toInt() == 0x81);

// The library's own.
static_assert((GridRefusal::AtReachEdge | GridRefusal::OnBeatRatio).toInt() == 9);
static_assert(GridRefusals() == GridRefusal::None);

int failures = 0;

void check(bool ok, const char *what)
{
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

}  // namespace

int main(int argc, char **)
{
    // A value the compiler cannot know: argc is 1 when run as the test is.
    const auto one = static_cast<unsigned>(argc);
    const Part grid = static_cast<Part>(one);
    const Part key = static_cast<Part>(one * 2);
    Parts parts = grid | key;
    check(parts.toInt() == 3 && parts.testFlag(Part::Grid) && parts.testFlag(Part::Key), "| gives both flags");
    check(!parts.testFlag(Part::Waveform) && !parts.testAnyFlag(Part::Waveform), "a flag not set is not there");
    parts.setFlag(Part::Waveform);
    parts &= ~Parts(grid);
    check(parts == (Part::Key | Part::Waveform), "setFlag() and &= ~ take a flag out");
    parts ^= key;
    check(parts == Part::Waveform && static_cast<bool>(parts), "^= turns a flag over");
    parts.setFlag(Part::Waveform, false);
    check(!parts && parts.testFlag(Part::None) && parts.toInt() == 0, "the empty set");

    GridRefusals refusals;
    refusals |= static_cast<GridRefusal>(one);
    refusals |= GridRefusal::OnBeatRatio;
    check(refusals.testFlag(GridRefusal::AtReachEdge) && refusals.testFlag(GridRefusal::OnBeatRatio)
              && !refusals.testFlag(GridRefusal::KicksFurtherOut) && !refusals.testAnyFlag(GridRefusal::LowEndHalfBeatOut),
          "GridRefusals holds what was put in");
    check((refusals & GridRefusal::KicksFurtherOut) == GridRefusal::None && refusals != GridRefusal::None,
          "& and != with GridRefusal::None");
    // A flag a later version adds is kept and does not disturb the others.
    const GridRefusals later = GridRefusals::fromInt(refusals.toInt() | (one << 20));
    check(later.testFlag(GridRefusal::OnBeatRatio) && later.toInt() == (refusals.toInt() | (1u << 20)), "an unknown flag is kept");

    if (failures == 0) {
        std::printf("Flags combine and test as QFlags do.\n");
        return 0;
    }
    std::printf("%d check(s) failed.\n", failures);
    return 1;
}
