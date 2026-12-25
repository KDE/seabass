// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/genre_spelling.hpp"

#include "application/path_key.hpp"

namespace seabass::application
{

namespace
{

bool isBlank(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\0';
}

}  // namespace

std::string foldedGenre(std::string_view genre)
{
    while (!genre.empty() && isBlank(genre.front())) {
        genre.remove_prefix(1);
    }
    while (!genre.empty() && isBlank(genre.back())) {
        genre.remove_suffix(1);
    }
    return foldedText(std::string(genre));
}

bool sameGenre(std::string_view a, std::string_view b)
{
    return foldedGenre(a) == foldedGenre(b);
}

}  // namespace seabass::application
