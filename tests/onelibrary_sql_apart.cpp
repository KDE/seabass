// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "onelibrary_sql_apart.hpp"

#include <exception>

#include "gui/edit/changes/change_helpers.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"

namespace seabass::testing
{

std::string oneLibrarySqlApart(const std::string &db, const std::string &sql, bool readOnly)
{
    using namespace seabass::infrastructure::onelibrary;
    try {
        SqlCipherLibrary lib;
        SqlCipherDb connection(lib, db, readOnly);
        connection.exec(oneLibraryKeyPragma(db));
        SqlCipherStatement statement(connection, sql);
        return statement.step() ? statement.columnText(0) : std::string();
    } catch (const std::exception &e) {
        return std::string("error: ") + e.what();
    }
}

std::string oneLibraryWriteLeavingLogApart(const std::string &db, const std::string &sql)
{
    using namespace seabass::infrastructure::onelibrary;
    try {
        SqlCipherLibrary lib;
        SqlCipherDb connection(lib, db, false);
        connection.exec(oneLibraryKeyPragma(db));
        if (lib.noCheckpointOnClose(connection.handle()) != SQLITE_OK) {
            return "error: no checkpoint on close could not be set";
        }
        connection.exec(sql);
        return {};
    } catch (const std::exception &e) {
        return std::string("error: ") + e.what();
    }
}

std::string oneLibraryDbApart(const std::string &pioneerRoot)
{
    return seabass::infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneerRoot);
}

std::vector<std::int64_t> oneLibraryPlaylistsApart(const std::string &pioneerRoot)
{
    std::vector<std::int64_t> ids;
    for (const auto &node : seabass::infrastructure::onelibrary::OneLibraryCueWriter(pioneerRoot).playlistTree()) {
        if (!node.isFolder) {
            ids.push_back(node.id);
        }
    }
    return ids;
}

bool renameOneLibraryPlaylistInSaveApart(gui::SaveContext &ctx, const std::string &pioneerRoot, std::int64_t id,
                                         const std::string &name)
{
    return gui::sharedOneLibraryWriter(ctx, pioneerRoot).renamePlaylistById(id, name);
}

}  // namespace seabass::testing
