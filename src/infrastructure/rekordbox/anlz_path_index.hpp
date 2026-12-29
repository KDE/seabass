// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace seabass::infrastructure::rekordbox
{

// Every track's analysis-file path, from one pass over export.pdb.
//
// findAnlzPathForTrackId() parses the whole 1.4 MB database to answer one
// question, and a save asks it twice per item: once to find the file to
// back up, once inside the cue writer to find the file to write. A
// 200-item save therefore parsed the same database 400 times. Building
// this index costs one pass and answers every lookup from memory.
//
// Deliberately not a field on domain::Track. It is a rekordbox-only
// detail on a type shared by three catalogs, and the catalog cache hands
// out copies that outlive an export.pdb rewrite, so a field would go
// stale silently. An index is built for one save and discarded with it.
class AnlzPathIndex
{
public:
    // One pass over pioneerRoot/rekordbox/export.pdb. Throws if it cannot
    // be opened, the same as the single-id lookup.
    explicit AnlzPathIndex(const std::string &pioneerRoot);

    // The analyze_path as stored in the row, or nothing when the track has
    // none or is not in the database.
    std::optional<std::string> pathFor(uint32_t trackId) const;

    // Whether any row names this analyze_path, however cased or composed
    // (application::normalizedPathKey(), as OneLibraryCueWriter::
    // namesAnalysisFile() asks it). A directory can hold two tracks' analyses (rekordbox numbers
    // the second ANLZ0001), so "the file this track's row names" and
    // "a file no row names" are different questions.
    bool names(const std::string &analyzePath) const;
    // Every analyze_path a row names, spelled as the rows spell it.
    const std::unordered_set<std::string> &paths() const { return m_paths; }

    size_t size() const { return m_pathById.size(); }

    // The track's row now names `analyzePath` (#551): a change of the same
    // save pointed it there. Changes later in that save resolve the
    // track's analysis through this index, and a writer built earlier
    // holds a pointer to it, so it is changed in place. The old path stays
    // named while another row names it.
    void repoint(uint32_t trackId, const std::string &analyzePath);

    // Whether a page of the track table was not the table's own and so was
    // not read (#568): rows may be there that this index does not know, so
    // "no row names it" cannot be told.
    bool sawForeignPage() const { return m_foreignPages > 0; }

    // Whether a row lists a file at `filePath` as export.pdb stores it
    // ("/Contents/..."), by application::normalizedPathKey().
    bool listsFile(const std::string &filePath) const;

private:
    std::unordered_map<uint32_t, std::string> m_pathById;
    std::unordered_set<std::string> m_paths;
    std::unordered_set<std::string> m_keys;
    std::unordered_set<std::string> m_fileKeys;
    std::size_t m_foreignPages = 0;
};

}  // namespace seabass::infrastructure::rekordbox
