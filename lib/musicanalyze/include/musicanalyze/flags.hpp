// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

/// \file
/// \brief A set of an enum's flags: Flags, MUSICANALYZE_DECLARE_FLAG_OPERATORS().

#pragma once

#include <type_traits>

namespace musicanalyze
{

/// A set of an enum's flags, as Qt's QFlags is, with the standard library
/// only. The enum is a scoped enum with an unsigned underlying type and a
/// power of two for each flag (0 may name the empty set);
/// MUSICANALYZE_DECLARE_FLAG_OPERATORS() beside it lets two of its values
/// combine into a set with `|`. Everything is constexpr.
///
/// A set is the enum's underlying type and nothing else, so it has the
/// size and layout of the enum itself, and a later version may add a flag
/// (the next power of two) without a break of the binary interface. A
/// caller that reads a set it did not make ignores the flags it does not
/// know, rather than taking an unknown one for an error. A template held
/// whole in the header, compiled into the caller: its layout, one integer,
/// never changes.
/// \code
/// using musicanalyze::experimental::GridRefusal;
/// const musicanalyze::experimental::GridRefusals refusals = measures.gridFit.refusals;
/// if (refusals.testFlag(GridRefusal::OnBeatRatio)) { ... }
/// \endcode
/// \since 0.12
template<typename Enum>
class Flags
{
    static_assert(std::is_enum_v<Enum>, "Flags holds the flags of an enum");
    static_assert(std::is_unsigned_v<std::underlying_type_t<Enum>>, "a flag enum has an unsigned underlying type");

public:
    /// The enum whose flags the set holds.
    using EnumType = Enum;
    /// The integer the set is kept in: the enum's underlying type.
    using IntType = std::underlying_type_t<Enum>;

    /// \brief The empty set.
    /// \since 0.12
    constexpr Flags() noexcept = default;
    /// \brief The set of one flag (or of none, for a value of 0).
    /// \param flag The flag; implicit, so a flag is taken wherever a set is.
    /// \since 0.12
    constexpr Flags(Enum flag) noexcept : m_value(static_cast<IntType>(flag)) {}

    /// \brief The set of the bits of an integer, a stored one say.
    /// \param value The bits, unknown ones included: they are kept.
    /// \return The set.
    /// \since 0.12
    static constexpr Flags fromInt(IntType value) noexcept
    {
        Flags flags;
        flags.m_value = value;
        return flags;
    }
    /// \brief The set as an integer, to store or print.
    /// \return The bits of every flag in the set.
    /// \since 0.12
    constexpr IntType toInt() const noexcept { return m_value; }

    /// \brief Whether the set holds a flag.
    /// \param flag One flag; for several combined with `|`, testFlags().
    /// \return True where the set holds every bit of `flag`; for a flag of
    /// 0 (the empty set), true only where the set is empty, as QFlags says.
    /// \since 0.12
    constexpr bool testFlag(Enum flag) const noexcept { return testFlags(flag); }
    /// \brief Whether the set holds every flag of another.
    /// \param flags The flags to look for.
    /// \return True where the set holds every bit of `flags`; for an empty
    /// `flags`, true only where the set is empty too.
    /// \since 0.12
    constexpr bool testFlags(Flags flags) const noexcept
    {
        return flags.m_value == 0 ? m_value == 0 : (m_value & flags.m_value) == flags.m_value;
    }
    /// \brief Whether the set holds any of the bits of a flag.
    /// \param flag One flag; for several combined with `|`, testAnyFlags().
    /// \return True where the set and `flag` share a bit; false for 0.
    /// \since 0.12
    constexpr bool testAnyFlag(Enum flag) const noexcept { return testAnyFlags(flag); }
    /// \brief Whether the set shares a flag with another.
    /// \param flags The flags to look for.
    /// \return True where the two sets share a bit.
    /// \since 0.12
    constexpr bool testAnyFlags(Flags flags) const noexcept { return (m_value & flags.m_value) != 0; }
    /// \brief Puts a flag in the set or takes it out.
    /// \param flag One flag; for several combined with `|`, `|=` or `&= ~`.
    /// \param on Whether to put it in (the default) or take it out.
    /// \return The set.
    /// \since 0.12
    constexpr Flags &setFlag(Enum flag, bool on = true) noexcept
    {
        return on ? (*this |= flag) : (*this &= ~Flags(flag));
    }

    /// \brief Whether the set holds any flag.
    /// \return True where it is not empty.
    /// \since 0.12
    constexpr explicit operator bool() const noexcept { return m_value != 0; }
    /// \brief Whether the set is empty.
    /// \return True where it holds no flag.
    /// \since 0.12
    constexpr bool operator!() const noexcept { return m_value == 0; }

    /// \brief Adds the flags of another set.
    /// \param other The flags to add.
    /// \return The set.
    /// \since 0.12
    constexpr Flags &operator|=(Flags other) noexcept
    {
        m_value |= other.m_value;
        return *this;
    }
    /// \brief Keeps only the flags another set holds too.
    /// \param other The flags to keep.
    /// \return The set.
    /// \since 0.12
    constexpr Flags &operator&=(Flags other) noexcept
    {
        m_value &= other.m_value;
        return *this;
    }
    /// \brief Turns over the flags another set holds.
    /// \param other The flags to turn over.
    /// \return The set.
    /// \since 0.12
    constexpr Flags &operator^=(Flags other) noexcept
    {
        m_value ^= other.m_value;
        return *this;
    }
    /// \brief Every bit the set does not hold.
    /// \return The complement, over all the bits of IntType (unknown
    /// flags included): meant for `&=` with it, as in `set &= ~flag`.
    /// \since 0.12
    constexpr Flags operator~() const noexcept { return fromInt(static_cast<IntType>(~m_value)); }

    /// \brief Both sets of flags.
    /// \param a One set (or one flag).
    /// \param b The other.
    /// \return Every flag in either.
    /// \since 0.12
    friend constexpr Flags operator|(Flags a, Flags b) noexcept { return a |= b; }
    /// \brief The flags two sets share.
    /// \param a One set (or one flag).
    /// \param b The other.
    /// \return Every flag in both.
    /// \since 0.12
    friend constexpr Flags operator&(Flags a, Flags b) noexcept { return a &= b; }
    /// \brief The flags in one of two sets and not in both.
    /// \param a One set (or one flag).
    /// \param b The other.
    /// \return Every flag in exactly one of them.
    /// \since 0.12
    friend constexpr Flags operator^(Flags a, Flags b) noexcept { return a ^= b; }
    /// \brief Whether two sets hold the same flags.
    /// \param a One set (or one flag).
    /// \param b The other.
    /// \return True where every bit is the same (`!=` follows).
    /// \since 0.12
    friend constexpr bool operator==(Flags a, Flags b) noexcept { return a.m_value == b.m_value; }

private:
    IntType m_value = 0;
};

}  // namespace musicanalyze

/// \def MUSICANALYZE_DECLARE_FLAG_OPERATORS(Enum)
/// Turns a flag enum on: `|`, `&` and `^` of two of its values give a
/// musicanalyze::Flags of it, and `~` of one gives the set of every other
/// bit. Written in the enum's own namespace right after it, ended with a
/// semicolon, so the operators are found wherever the enum is used.
/// \since 0.12
#define MUSICANALYZE_DECLARE_FLAG_OPERATORS(Enum)                                                                                      \
    constexpr ::musicanalyze::Flags<Enum> operator|(Enum a, Enum b) noexcept                                                           \
    {                                                                                                                                 \
        return ::musicanalyze::Flags<Enum>(a) | b;                                                                                     \
    }                                                                                                                                 \
    constexpr ::musicanalyze::Flags<Enum> operator&(Enum a, Enum b) noexcept                                                           \
    {                                                                                                                                 \
        return ::musicanalyze::Flags<Enum>(a) & b;                                                                                     \
    }                                                                                                                                 \
    constexpr ::musicanalyze::Flags<Enum> operator^(Enum a, Enum b) noexcept                                                           \
    {                                                                                                                                 \
        return ::musicanalyze::Flags<Enum>(a) ^ b;                                                                                     \
    }                                                                                                                                 \
    constexpr ::musicanalyze::Flags<Enum> operator~(Enum a) noexcept                                                                   \
    {                                                                                                                                 \
        return ~::musicanalyze::Flags<Enum>(a);                                                                                        \
    }                                                                                                                                 \
    static_assert(true, "a semicolon after MUSICANALYZE_DECLARE_FLAG_OPERATORS()")
