// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/stick_file_writer.hpp"

#include <algorithm>
#include <utility>

#include "infrastructure/durable_file_write.hpp"

namespace seabass::infrastructure
{

StickFileWriter::StickFileWriter(const std::filesystem::path &file, std::string name)
    : m_file(std::make_unique<stick_backup::PosixArchiveFile>(file, stick_backup::PosixArchiveFile::OpenMode::ReadWrite)),
      m_name(std::move(name))
{
    // ReadWrite opens without truncating (O_CREAT / OPEN_ALWAYS): a file
    // that was there and longer would keep its tail.
    m_file->truncate(0);
}

void StickFileWriter::append(std::span<const std::byte> bytes)
{
    constexpr std::size_t HeaderBytes = 16;  // an SQLite file's first bytes
    if (m_firstBytes.size() < HeaderBytes) {
        const std::size_t more = std::min(bytes.size(), HeaderBytes - m_firstBytes.size());
        m_firstBytes.append(reinterpret_cast<const char *>(bytes.data()), more);
    }
    m_file->append(bytes);
    m_sinceSettled += bytes.size();
    if (m_sinceSettled >= SettleBytes) {
        m_file->settle();
        m_sinceSettled = 0;
    }
}

void StickFileWriter::finish()
{
#if !defined(_WIN32)
    closeLater(m_file->releaseFd(), m_name, m_firstBytes);
#endif
    m_file.reset();
}

}  // namespace seabass::infrastructure
