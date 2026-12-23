// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// A stick as a player leaves it when it is pulled without ejecting (#422):
// its last commits are in the database's -wal alone, the database file is
// what it was before them, to the byte and to the time, and nobody holds
// either. SQLite will not leave that behind on its own: closing the last
// connection checkpoints the -wal into the database and removes it. So:
//
//   WalLeftBehind left(db);   // before the commit, the database in WAL mode
//   ... commit through a connection, and while it is still open:
//   left.takeLog();
//   ... close the connection (it checkpoints and removes the -wal), then:
//   left.leaveAsPulled();
//
// The -wal goes back beside the database as the commit left it; the -shm,
// which a reader builds again, does not.

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace seabass::testing
{

class WalLeftBehind
{
public:
    explicit WalLeftBehind(std::filesystem::path db)
        : m_db(std::move(db)), m_bytes(bytesOf(m_db)), m_time(std::filesystem::last_write_time(m_db))
    {
        assert(!std::filesystem::exists(sidecar("-wal")) && "the database starts without a -wal");
    }

    // While the connection that committed is still open.
    void takeLog()
    {
        m_log = bytesOf(sidecar("-wal"));
        assert(!m_log.empty() && "the commit is in the -wal");
    }

    // After it closed.
    void leaveAsPulled()
    {
        writeBytes(m_db, m_bytes);
        std::filesystem::last_write_time(m_db, m_time);
        writeBytes(sidecar("-wal"), m_log);
        std::filesystem::remove(sidecar("-shm"));
        assert(std::filesystem::exists(sidecar("-wal")));
    }

    // The database file is the one from before the commit.
    bool databaseUnchanged() const
    {
        return bytesOf(m_db) == m_bytes && std::filesystem::last_write_time(m_db) == m_time;
    }

    std::filesystem::path sidecar(const char *suffix) const
    {
        std::filesystem::path file = m_db;
        file += suffix;
        return file;
    }

    static std::string bytesOf(const std::filesystem::path &file)
    {
        std::ifstream in(file, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }

private:
    static void writeBytes(const std::filesystem::path &file, const std::string &bytes)
    {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        assert(out.good());
    }

    std::filesystem::path m_db;
    std::string m_bytes;
    std::filesystem::file_time_type m_time;
    std::string m_log;
};

}  // namespace seabass::testing
