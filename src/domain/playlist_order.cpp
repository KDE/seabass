// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/playlist_order.hpp"

#include <map>

namespace seabass::domain
{

std::vector<std::size_t> orderFollowing(const std::vector<std::string> &shown, const std::vector<std::string> &held)
{
    // The places of each file in `shown`, and how many `held` has used.
    std::map<std::string, std::vector<std::size_t>> placesOf;
    for (std::size_t i = 0; i < shown.size(); ++i) {
        placesOf[shown[i]].push_back(i);
    }
    std::map<std::string, std::size_t> used;

    // Which held entries stand at each shown place: the matching one, then
    // what followed it and `shown` has none of. Those before any match go
    // first.
    std::vector<std::size_t> first;
    std::vector<std::vector<std::size_t>> at(shown.size());
    std::vector<std::size_t> *last = &first;
    for (std::size_t i = 0; i < held.size(); ++i) {
        const auto places = placesOf.find(held[i]);
        if (places != placesOf.end()) {
            std::size_t &nth = used[held[i]];
            if (nth < places->second.size()) {
                last = &at[places->second[nth++]];
            } else {
                at[places->second.back()].push_back(i);
                continue;
            }
        }
        last->push_back(i);
    }
    std::vector<std::size_t> order = std::move(first);
    for (const auto &entries : at) {
        order.insert(order.end(), entries.begin(), entries.end());
    }
    return order;
}

}  // namespace seabass::domain
