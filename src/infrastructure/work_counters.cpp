// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/work_counters.hpp"

#include <sstream>

namespace seabass::infrastructure
{

std::string WorkCountersSnapshot::describe() const
{
    std::ostringstream out;
    out << "engine opens=" << engineDatabaseOpens << " encrypted opens=" << encryptedDatabaseOpens
        << " key derivations=" << encryptedKeyDerivations
        << " pdb parses=" << trackDatabaseParses << " durable writes=" << durableFileWrites
        << " directory syncs=" << directorySyncs
        << " pdb writer opens=" << pdbWriterOpens << " pdb writer commits=" << pdbWriterCommits
        << " backup manifest writes=" << backupManifestWrites
        << " failed deferred closes=" << failedDeferredCloses << " sqlite syncs=" << sqliteSyncs
        << " filesystem flushes=" << filesystemFlushes << " file flushes=" << fileFlushes
        << " analysis file reads=" << analysisFileReads;
    return out.str();
}

WorkCounters &WorkCounters::instance()
{
    static WorkCounters counters;
    return counters;
}

WorkCountersSnapshot WorkCounters::snapshot() const
{
    return {m_engineDatabaseOpens.load(std::memory_order_relaxed),
            m_encryptedDatabaseOpens.load(std::memory_order_relaxed),
            m_encryptedKeyDerivations.load(std::memory_order_relaxed),
            m_trackDatabaseParses.load(std::memory_order_relaxed),
            m_durableFileWrites.load(std::memory_order_relaxed),
            m_directorySyncs.load(std::memory_order_relaxed),
            m_pdbWriterOpens.load(std::memory_order_relaxed),
            m_pdbWriterCommits.load(std::memory_order_relaxed),
            m_backupManifestWrites.load(std::memory_order_relaxed),
            m_failedDeferredCloses.load(std::memory_order_relaxed),
            m_sqliteSyncs.load(std::memory_order_relaxed),
            m_filesystemFlushes.load(std::memory_order_relaxed),
            m_fileFlushes.load(std::memory_order_relaxed),
            m_analysisFileReads.load(std::memory_order_relaxed)};
}

void WorkCounters::reset()
{
    m_engineDatabaseOpens.store(0, std::memory_order_relaxed);
    m_encryptedDatabaseOpens.store(0, std::memory_order_relaxed);
    m_encryptedKeyDerivations.store(0, std::memory_order_relaxed);
    m_trackDatabaseParses.store(0, std::memory_order_relaxed);
    m_durableFileWrites.store(0, std::memory_order_relaxed);
    m_directorySyncs.store(0, std::memory_order_relaxed);
    m_pdbWriterOpens.store(0, std::memory_order_relaxed);
    m_pdbWriterCommits.store(0, std::memory_order_relaxed);
    m_backupManifestWrites.store(0, std::memory_order_relaxed);
    m_failedDeferredCloses.store(0, std::memory_order_relaxed);
    m_sqliteSyncs.store(0, std::memory_order_relaxed);
    m_filesystemFlushes.store(0, std::memory_order_relaxed);
    m_fileFlushes.store(0, std::memory_order_relaxed);
    m_analysisFileReads.store(0, std::memory_order_relaxed);
}

}  // namespace seabass::infrastructure
