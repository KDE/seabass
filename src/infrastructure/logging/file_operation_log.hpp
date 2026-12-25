// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <fstream>

#include "infrastructure/paths/seabass_paths.hpp"
#include <string>

#include "application/ports/operation_log.hpp"

namespace seabass::infrastructure::logging
{

// What every log object writes before its first line: which Seabass is
// writing, "Seabass 1.1.0 (stable, v1.1.0-3-gabc1234) on Linux". The
// version, the channel the build came off, the commit where it is known,
// and the system. A save or a command opens its own log object (a command
// that writes two libraries opens two, and says it twice), so the log says
// for each of them which build did it: the way to tell what a stick's
// rows went through when a later build writes them differently.
std::string writerLine();

// The commit writerLine() names, given by main() (version::buildCommit());
// empty, the default, names none. It is a call and not a header include so
// that moving HEAD does not rebuild this library. Tools linking only
// seabass_core (the rig_* helpers, pdb_playlist_edit, track_import_tool)
// never call it, so their log lines say "(dev)" without a commit.
void setWriterCommit(std::string commit);

// Appends timestamped lines to a plain text log file.
//
// The stream is opened once, on the first line, and kept until this object
// goes away. It used to open, append and close for every single line,
// which is a directory-metadata round trip each time on the removable
// media this writes to, and a save writes one or two lines per item: a
// 200-item save paid it 400 times.
//
// Two processes appending to the same log still interleave safely. Each
// holds its own handle opened in append mode, and every line is written
// and flushed as one operation, so a line lands whole rather than being
// mixed into another's. Flushing per line rather than buffering is
// deliberate and not the part worth optimising: this file is a forensic
// record of what was written to somebody's library, and a crash must not
// take the last few lines of it with them.
class FileOperationLog : public application::OperationLog
{
public:
    // `stickRoot`, when the log is a stick's: its folder is made only while that is a stick root
    // (paths::makeFolderOnStick, #308).
    explicit FileOperationLog(std::string logFilePath, std::string stickRoot = {});
    // As FilesystemBackupStore::holdRootAsGiven().
    void holdRootAsGiven();

    void record(const std::string &message) override;
    // Windows: lets go of the file until the next line (see the .cpp).
    void release() override;
    void sync() override;

private:
    std::string m_stickRoot;
    paths::FolderIdentity m_rootAsGiven;
    std::string m_logFilePath;
    std::ofstream m_out;
    bool m_headed = false;  // the writer's line is first in the file, once
    std::string m_unwritten;  // the lines a full stick did not take, for the next record()
};

}  // namespace seabass::infrastructure::logging
