// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/cue_origins_file.hpp"

#include "infrastructure/paths/seabass_paths.hpp"

namespace seabass::infrastructure::local
{

// Not written yet (#192).
std::filesystem::path cueOriginsFile(const std::filesystem::path &stickRoot, const std::string &)
{
    return paths::stickCueOriginsDir(stickRoot) / "unwritten.tsv";
}

std::string serializeCueOrigins(const domain::CueOrigins &)
{
    return {};
}

CueOriginsLookup parseCueOrigins(const std::string &)
{
    CueOriginsLookup out;
    out.status = CueOriginsLookup::Status::Damaged;
    out.error = "not written yet";
    return out;
}

CueOriginsLookup StickCueOriginsStore::find(const std::string &) const
{
    return {};
}

void StickCueOriginsStore::keep(const domain::CueOrigins &)
{
}

}  // namespace seabass::infrastructure::local
