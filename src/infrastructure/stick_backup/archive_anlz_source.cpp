// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/stick_backup/archive_anlz_source.hpp"

#include <mutex>
#include <utility>

#include "infrastructure/stick_backup/zip_format.hpp"

namespace seabass::infrastructure::stick_backup
{

ArchiveAnlzSource::ArchiveAnlzSource(std::shared_ptr<const Zip64Reader> reader, std::string entryPrefix,
                                     std::shared_ptr<const ArchiveFile> file, std::shared_ptr<std::mutex> readMutex)
    : m_file(std::move(file)), m_reader(std::move(reader)), m_entryPrefix(std::move(entryPrefix)),
      m_readMutex(readMutex ? std::move(readMutex) : std::make_shared<std::mutex>())
{
}

std::optional<std::string> ArchiveAnlzSource::read(const std::string &relativePath, bool *damaged)
{
    if (!m_reader) {
        return std::nullopt;
    }
    std::optional<std::size_t> index;
    {
        // Held only while the reader's lazily filled offset table can be
        // written: dataOffset() fills the slot for this entry under the
        // lock, so the read below finds it filled and only reads. The
        // read itself -- pread plus inflate into local buffers -- runs
        // unlocked, so a scan on a worker does not serialise every
        // waveform lookup on the UI thread behind it.
        std::lock_guard<std::mutex> lock(*m_readMutex);
        index = m_reader->findEntry(m_entryPrefix + relativePath);
        if (index) {
            m_reader->dataOffset(*index);
        }
    }
    if (!index) {
        // A track whose analysis file is not in the backup reads as "no
        // cues", the same as one whose file is missing off a real stick.
        return std::nullopt;
    }
    try {
        // Unchecked, like a file on a real stick: the bytes go to the
        // parser, which reports damage itself.
        return m_reader->readEntryToStringUnchecked(*index);
    } catch (const ArchiveFormatError &) {
        // An entry that is there but will not even inflate is damage,
        // not a missing file: the cues it holds (hot cues 1-3 live in the
        // .DAT) are not "never analysed", and the caller says so instead
        // of reporting the track as one without an analysis file.
        if (damaged != nullptr) {
            *damaged = true;
        }
        return std::nullopt;
    }
}

}  // namespace seabass::infrastructure::stick_backup
