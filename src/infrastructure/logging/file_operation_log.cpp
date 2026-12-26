// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/logging/file_operation_log.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/utc_timestamp.hpp"
#include "seabass_version.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <utility>

namespace seabass::infrastructure::logging
{

namespace
{

std::string &writerCommit()
{
    static std::string commit;
    return commit;
}

std::string timestampNow()
{
    return utcTimestamp(std::chrono::system_clock::now(), "%Y-%m-%dT%H:%M:%S");
}

bool endsInsideALine(const std::filesystem::path &file)
{
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    return in && in.tellg() > 0 && in.seekg(-1, std::ios::end).get() != '\n';
}

}  // namespace

std::string writerLine()
{
#if defined(_WIN32)
    const char *system = "Windows";
#elif defined(__APPLE__)
    const char *system = "macOS";
#elif defined(__linux__)
    const char *system = "Linux";
#else
    const char *system = "another system";
#endif
    std::string line = std::string("Seabass ") + version::Number + " (" + version::Channel;
    if (!writerCommit().empty()) {
        line += ", " + writerCommit();
    }
    return line + ") on " + system;
}

void setWriterCommit(std::string commit)
{
    writerCommit() = std::move(commit);
}

FileOperationLog::FileOperationLog(std::string logFilePath, std::string stickRoot)
    : m_logFilePath(std::move(logFilePath)), m_stickRoot(std::move(stickRoot))
{
}

void FileOperationLog::holdRootAsGiven()
{
    m_rootAsGiven = paths::folderIdentityOf(pathFromUtf8(m_stickRoot));
}

void FileOperationLog::record(const std::string &message)
{
    bool cutShort = false;
    if (m_out.is_open() && !m_out) {
        // The last line did not go in: the stick was full. Free Up Space
        // makes room on it, and what it deletes has to be in the log (#471).
        // So has the line itself: savedSinceRecordInStep() reads them.
        m_out.close();
        m_out.clear();
        cutShort = endsInsideALine(pathFromUtf8(m_logFilePath));
    }
    if (!m_out.is_open()) {
        // The log lives under <stick>/Seabass now: ofstream will not
        // create the directory, and an unopened log drops every line
        // without saying so. Not while the stick's root is gone (or is
        // only a mount point that stayed): making it again would put a
        // folder with a log in it on the computer's own disk (#308).
        const std::filesystem::path file = pathFromUtf8(m_logFilePath);
        std::error_code ec;
        if (m_stickRoot.empty()) {
            std::filesystem::create_directory(file.parent_path(), ec);  // its own folder, not the ones above it
        } else {
            paths::makeFolderOnStick(file.parent_path(), pathFromUtf8(m_stickRoot), ec, &m_rootAsGiven);
        }
        // Unbuffered: a line that did not go in stays in m_unwritten alone.
        m_out.rdbuf()->pubsetbuf(nullptr, 0);
        m_out.open(file, std::ios::app);
    }
    if (!m_out) {
        // The log is a record, not a gate: a stick that cannot be written
        // must not fail the save that was trying to describe itself.
        return;
    }
    std::string text = std::move(m_unwritten);
    m_unwritten.clear();
    if (!m_headed && text.empty()) {
        text = timestampNow() + "  " + writerLine() + "\n";
    }
    text += timestampNow() + "  " + message + "\n";
    m_out << (cutShort ? "\n" + text : text);
    m_out.flush();
    if (m_out) {
        m_headed = true;
    } else {
        m_unwritten = std::move(text);
    }
}

void FileOperationLog::release()
{
#ifdef _WIN32
    // An open file blocks renaming or deleting its folder on Windows: a
    // stick's log held open would keep the stick from being pulled (or
    // its folder moved) between two steps of a save. The next line opens
    // it again, through the folder check above.
    m_out.close();
#endif
}

void FileOperationLog::sync()
{
    if (!m_out.is_open()) {
        return;
    }
    // A record, not a gate, as in record(): a failure is not one of the save's.
    std::string error;
    const std::string folder = pathToUtf8(pathFromUtf8(m_logFilePath).parent_path());
    flushWrittenFiles(m_stickRoot.empty() ? folder : m_stickRoot, {m_logFilePath}, error);
}

}  // namespace seabass::infrastructure::logging
