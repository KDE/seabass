// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/analysis_backup.hpp"

namespace seabass::infrastructure::local
{

namespace fs = std::filesystem;

// Not written yet (#149): the tests say what these do.

std::optional<BackedUpAnalysis> readAnlzAnalysisForBackup(const fs::path &, const std::string &, const std::string &,
                                                          std::uint64_t, std::string *error)
{
    *error = "not written yet";
    return std::nullopt;
}

std::optional<BackedUpAnalysis> readEngineAnalysisForBackup(const fs::path &, std::int64_t, std::uint64_t,
                                                            std::string *error)
{
    *error = "not written yet";
    return std::nullopt;
}

bool writeBackAnlzAnalysis(const fs::path &, const std::string &, const BackedUpAnalysis &, std::string *error)
{
    *error = "not written yet";
    return false;
}

bool writeBackEngineAnalysis(const fs::path &, std::int64_t, const BackedUpAnalysis &, std::string *error)
{
    *error = "not written yet";
    return false;
}

}  // namespace seabass::infrastructure::local
