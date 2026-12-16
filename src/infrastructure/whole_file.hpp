// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include <cerrno>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <system_error>

namespace seabass::infrastructure
{

// For tests: how many bytes of a file come before its read stops, as on a
// damaged stick. `path` is the one the caller gave, not the one prefixed for
// Windows. nullopt reads the file as it is.
inline std::function<std::optional<std::size_t>(const std::string &path)> &readStopsAtForTesting()
{
    static std::function<std::optional<std::size_t>(const std::string &)> hook;
    return hook;
}

// All of `path`, or nullopt and, in `why`, the reason: part of a file never
// passes for the whole (#296). The stream's state does not tell: a read
// that stops at a bad sector can leave it as the end of the file does,
// without badbit, on both libstdc++ and libc++ (copyFileDurablyAtomic() has
// the measurement). So the bytes that came are counted against the file's
// size, and nothing may follow them: a file that grew meanwhile is not
// whole either. `opened`, when given, tells a file that is not there (or may
// not be opened) from one whose bytes do not come.
inline std::optional<std::string> readWholeFile(const std::filesystem::path &path, std::string *why = nullptr,
                                                bool *opened = nullptr)
{
    const auto failed = [why](std::string reason) -> std::optional<std::string> {
        if (why) {
            *why = std::move(reason);
        }
        return std::nullopt;
    };
    const std::filesystem::path prefixed = longPathSafe(path);
    errno = 0;
    std::ifstream in(prefixed, std::ios::binary);
    const int openError = errno;
    if (opened) {
        *opened = in.is_open();
    }
    if (!in.is_open()) {
        return failed("it does not open"
                      + (openError ? " (" + std::generic_category().message(openError) + ")" : std::string()));
    }
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(prefixed, ec);
    if (ec) {
        return failed("its size is not known (" + ec.message() + ")");
    }
    std::string bytes(static_cast<std::size_t>(size), '\0');
    in.read(bytes.data(), static_cast<std::streamsize>(size));
    std::uintmax_t came = static_cast<std::uintmax_t>(in.gcount());
    if (const auto &hook = readStopsAtForTesting()) {
        if (const auto stop = hook(pathToUtf8(path)); stop && *stop < came) {
            came = *stop;
        }
    }
    if (came != size) {
        if (const auto now = std::filesystem::file_size(prefixed, ec); !ec && now != size) {
            return failed("it changed while it was read");
        }
        return failed(std::to_string(came) + " of its " + std::to_string(size) + " bytes came");
    }
    if (in.peek() != std::ifstream::traits_type::eof()) {
        return failed("it grew while it was read");
    }
    // Asked of the file system too: on macOS the stream goes on saying "end
    // of file" once it has met it, whatever was added since.
    const std::uintmax_t now = std::filesystem::file_size(prefixed, ec);
    if (ec) {
        return failed("its size is not known (" + ec.message() + ")");
    }
    if (now != size) {
        return failed(now > size ? "it grew while it was read" : "it changed while it was read");
    }
    return bytes;
}

}  // namespace seabass::infrastructure
