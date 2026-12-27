// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/file_holders.hpp"

#include "infrastructure/durable_file_write.hpp"

namespace seabass::infrastructure
{

// Interface only, for the tests of #520: the probe follows.

FileHolders whoHasOpen(const std::string &path)
{
    if (const auto &hook = whoHasOpenForTesting()) {
        if (auto told = hook(path)) {
            return *told;
        }
    }
    return {FileHolders::Answer::Nobody, {}};
}

bool asksWhoHasOpen(const std::string &)
{
    return false;
}

std::string holderName(const FileHolders &)
{
    return "another program";
}

std::string programNameOfImage(const std::string &image)
{
    return image;
}

bool mayTrustTimeOf(const std::string &)
{
    return true;
}

bool fileIsHeldOpenForAPerson(const std::string &path)
{
    return fileIsHeldOpen(path);
}

HeldOpenQuestion::HeldOpenQuestion() : m_outer(nullptr) {}

HeldOpenQuestion::~HeldOpenQuestion() = default;

bool openWithoutSharingRefused(const std::string &)
{
    return false;
}

std::uint64_t opensWithoutSharing()
{
    return 0;
}

std::function<std::optional<FileHolders>(const std::string &path)> &whoHasOpenForTesting()
{
    static std::function<std::optional<FileHolders>(const std::string &)> hook;
    return hook;
}

}  // namespace seabass::infrastructure
