// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/align_playlist_change.hpp"
#include "application/path_key.hpp"
#include "gui/product_names.hpp"

#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/engine_tag_tree.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"

#include <algorithm>
#include <filesystem>
#include <map>
#include <memory>
#include <set>

namespace seabass::gui
{

namespace
{

constexpr const char *Label = "playlist-sync";

QString libraryName(const std::string &format)
{
    if (format == "rekordbox") {
        return productName(domain::product_names::kRekordbox);
    }
    if (format == "onelibrary") {
        return QStringLiteral("OneLibrary");
    }
    return productName(domain::product_names::kEngineDj);
}

// The refusal for a path several playlists spell, naming every library
// that has more than one in one sentence; empty when none has. A library
// with one copy or none is not named.
QString twinsRefusal(const std::map<std::string, int> &spellings, const std::string &playlist)
{
    QStringList parts;
    int only = 0;
    for (const char *format : {"rekordbox", "onelibrary", "engine"}) {
        const auto it = spellings.find(format);
        if (it == spellings.end() || it->second <= 1) {
            continue;
        }
        only = it->second;
        parts << (parts.isEmpty() ? QStringLiteral("%1 has %2 playlists named \"%3\"")
                                        .arg(libraryName(format))
                                        .arg(it->second)
                                        .arg(QString::fromStdString(playlist))
                                  : QStringLiteral("%1 has %2").arg(libraryName(format)).arg(it->second));
    }
    if (parts.isEmpty()) {
        return {};
    }
    QString named = parts.takeLast();
    if (!parts.isEmpty()) {
        named = parts.join(QStringLiteral(", ")) + QStringLiteral(" and ") + named;
    }
    const QString rename = parts.isEmpty() && only == 2 ? QStringLiteral("Rename one of them in rekordbox or Engine DJ first.")
                           : parts.isEmpty()            ? QStringLiteral("Rename all but one of them in rekordbox or Engine DJ first.")
                                                        : QStringLiteral("Rename the extra ones in rekordbox or Engine DJ first.");
    return named + QStringLiteral(", so nothing was changed. ") + rename;
}

}  // namespace

PlaylistTwins twinnedPlaylistPaths(const QString &pioneerRoot, const QString &enginePath)
{
    PlaylistTwins twins;
    const auto tally = [&twins](const char *format, const std::vector<std::string> &paths) {
        std::map<std::string, int> counts;
        for (const auto &p : paths) {
            ++counts[p];
        }
        for (const auto &[path, n] : counts) {
            if (n > 1) {
                twins[path][format] = n;
            }
        }
    };
    // Each library on its own: one that cannot be read is left to the
    // save, which asks again before its first write.
    const std::string pioneer = pioneerRoot.toStdString();
    if (!pioneer.empty()) {
        try {
            std::vector<std::string> paths;
            for (const auto &p : infrastructure::rekordbox::rekordboxPlaylistTree(pioneer)) {
                paths.push_back(p.path);
            }
            tally("rekordbox", paths);
        } catch (const std::exception &) {
        }
        try {
            if (std::filesystem::exists(
                    pathFromUtf8(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer)))) {
                tally("onelibrary", infrastructure::onelibrary::oneLibraryPlaylistPaths(pioneer));
            }
        } catch (const std::exception &) {
        }
    }
    const std::string engine = enginePath.toStdString();
    if (!engine.empty()) {
        try {
            if (std::filesystem::exists(pathFromUtf8(engine) / "Database2" / "m.db")) {
                std::vector<std::string> paths;
                for (const auto &p : infrastructure::engine::listEnginePlaylists(engine)) {
                    paths.push_back(p.path);
                }
                tally("engine", paths);
            }
        } catch (const std::exception &) {
        }
    }
    return twins;
}

AlignPlaylistChange::AlignPlaylistChange(QString pioneerRoot, QString enginePath, std::string playlist,
                                         std::string reference, std::vector<domain::PlaylistAlignment> alignments,
                                         int itemCountHint, std::map<std::string, int> twinsAtScan,
                                         std::vector<std::string> referenceTitles, std::int64_t scannedEngineId)
    : m_pioneerRoot(std::move(pioneerRoot)), m_enginePath(std::move(enginePath)), m_playlist(std::move(playlist)),
      m_reference(std::move(reference)), m_alignments(std::move(alignments)), m_itemCountHint(itemCountHint),
      m_twinsAtScan(std::move(twinsAtScan)), m_referenceTitles(std::move(referenceTitles)),
      m_scannedEngineId(scannedEngineId)
{
}

QString AlignPlaylistChange::idFor(const std::string &playlist)
{
    return QStringLiteral("playlist-sync:") + QString::fromStdString(playlist);
}

QString AlignPlaylistChange::id() const
{
    return idFor(m_playlist);
}

QString AlignPlaylistChange::owner() const
{
    return QStringLiteral("library-health");
}

QString AlignPlaylistChange::description() const
{
    return QStringLiteral("Make \"%1\" match its %2 version in every library")
        .arg(QString::fromStdString(m_playlist), libraryName(m_reference));
}

QString AlignPlaylistChange::subject() const
{
    return QString::fromStdString(m_playlist);
}

QString AlignPlaylistChange::unit() const
{
    return QStringLiteral("playlists");
}

QString AlignPlaylistChange::verb() const
{
    return QStringLiteral("matched");
}

QStringList AlignPlaylistChange::formatsTouched() const
{
    QStringList formats;
    for (const auto &a : m_alignments) {
        formats << QString::fromStdString(a.format);
    }
    return formats;
}

std::vector<BackupTarget> AlignPlaylistChange::filesToBackup(SaveContext &) const
{
    std::vector<BackupTarget> targets;
    const std::string pioneer = m_pioneerRoot.toStdString();
    bool engine = false;
    for (const auto &a : m_alignments) {
        if (a.format == "rekordbox") {
            targets.push_back({pathToUtf8(pathFromUtf8(pioneer) / "rekordbox" / "export.pdb"), Label});
        } else if (a.format == "onelibrary") {
            targets.push_back({infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), Label});
        } else if (a.format == "engine") {
            targets.push_back({pathToUtf8(pathFromUtf8(m_enginePath.toStdString()) / "Database2" / "m.db"), Label});
            engine = true;
        }
    }
    // #361: a create on the Pioneer side may pair a folder's
    // "<name> tracks" playlist, and so may any OneLibrary alignment: one
    // that moves an older build's rows off a folder makes and pairs it.
    if (!m_enginePath.isEmpty() && std::any_of(m_alignments.begin(), m_alignments.end(), [](const auto &a) {
            return (a.create && a.format != "engine") || a.format == "onelibrary";
        })) {
        targets.push_back(pioneerTracksChildrenBackup(m_pioneerRoot, Label));
    }
    if (engine) {
        // The folder-marks side store, which a create that makes folder
        // levels in Engine (a.create) also writes: backed up with m.db, and
        // an absent file noted absent, so Undo Last Save removes what the
        // save created.
        for (auto &target : engineFolderMarksBackupTargets(m_enginePath, Label)) {
            targets.push_back(std::move(target));
        }
    }
    return targets;
}

void AlignPlaylistChange::beforeSave(SaveContext &ctx)
{
    m_heldAtSave.clear();
    if (mayBeHeldBackFromFollowing(m_pioneerRoot, m_playlist)) {
        // Read once for every playlist of the save, before any is written.
        const PairedPlaylists &stick = ctx.sharedForWholeSave<PairedPlaylists>(
            "align-playlist-held:" + m_pioneerRoot.toStdString() + "|" + m_enginePath.toStdString(),
            [this] { return std::make_unique<PairedPlaylists>(PairedPlaylists::read(m_pioneerRoot, m_enginePath)); });
        try {
            // Worked out once for the save, at the first row that asks, as
            // `stick` is. Cancelled, nothing is kept.
            m_heldAtSave = heldBackFromFollowing(stick, m_playlist, [&]() -> const MovedPlaylistsNow & {
                return ctx.sharedForWholeSave<MovedPlaylistsNow>(
                    "align-playlist-moved:" + m_pioneerRoot.toStdString() + "|" + m_enginePath.toStdString(), [&] {
                        return std::make_unique<MovedPlaylistsNow>(movedPlaylistsNow(m_pioneerRoot, m_enginePath, ctx.cancel()));
                    });
            });
        } catch (const application::OperationCancelled &) {
            // Kept in: out of here it would end the save as one that stopped
            // halfway. Nothing is written yet, and the loop sees the cancel
            // right after and lands nothing.
            m_heldAtSave.clear();
        }
    }
}

ChangeOutcome AlignPlaylistChange::apply(SaveContext &ctx)
{
    // #443: chosen before something else changed the stick, and a check
    // would not offer it now. Left alone before any library is opened.
    if (!m_heldAtSave.isEmpty()) {
        const QString said = QStringLiteral("\"%1\" was not made to match, nothing was changed for it: the stick changed "
                                            "since it was chosen. %2")
                                 .arg(QString::fromStdString(m_playlist), m_heldAtSave);
        ctx.log().record("playlist-sync: " + said.toStdString());
        ctx.addSummaryNote(said);
        return ChangeOutcome::leaveAlone(LeftAloneReason::ChangedSinceStaged);
    }
    const std::string pioneer = m_pioneerRoot.toStdString();
    int added = 0;
    int removed = 0;
    QStringList created;
    try {
        // Every library on the stick is asked before the first write, the
        // reference and any library this change does not write included:
        // the alignment was computed from each library's members keyed by
        // the path, so a path two playlists spell anywhere means the
        // tracks to add or take out may be the union of both. Such a path
        // refuses the whole save, so no library is left changed while
        // another is not. Asked twice: as the scan saw it (m_twinsAtScan,
        // what the alignment was computed from, whatever an earlier change
        // of this save renamed or deleted since), and as the save sees it
        // now, where this save writes it (the session's writeRoot(), the
        // save's shared OneLibrary writer), so a playlist an earlier
        // change of the save made is seen. A library nothing in the save
        // has opened yet is read without writing to the stick (#110):
        // export.pdb is parsed, exportLibrary.db and m.db are read from
        // copies.
        const auto written = [this](const char *format) {
            return std::any_of(m_alignments.begin(), m_alignments.end(),
                               [format](const auto &a) { return a.format == format; });
        };
        const auto present = [](const std::filesystem::path &file) { return std::filesystem::exists(file); };
        // Where the save reads `format`: its session's root when this
        // change writes it or an earlier one opened it, else the stick.
        const auto rootFor = [&](const char *format, const std::string &catalog) -> std::pair<std::string, bool> {
            if (written(format)) {
                return {sharedFormatWriteSession(ctx, format, catalog, m_itemCountHint, Label).writeRoot(), true};
            }
            const FormatWriteSession *existing = existingFormatWriteSession(ctx, format, catalog);
            return existing ? std::pair{existing->writeRoot(), true} : std::pair{catalog, false};
        };
        // Whether the reference's titles spell this playlist's path.
        const auto engineByTitles = [this] {
            std::string spelled;
            for (size_t i = 0; i < m_referenceTitles.size(); ++i) {
                spelled += (i ? "/" : "") + m_referenceTitles[i];
            }
            return !m_referenceTitles.empty() && spelled == m_playlist;
        };
        // Which playlist "A/B" is, only its titles say (#324): a library
        // written to where it is another one by now, or a change without
        // titles, refuses the save before its first write.
        const bool oneReading = m_playlist.find('/') == std::string::npos;  // path-ok: only asks whether it can be two, never splits
        QString notTheOne;
        const auto checkTitles = [&](const char *format, const std::vector<std::string> &there) {
            const bool writes = std::any_of(m_alignments.begin(), m_alignments.end(), [&](const auto &a) {
                return a.format == format && !a.create && (!a.add.empty() || !a.remove.empty());
            });
            if (oneReading || !writes || there.empty() || !notTheOne.isEmpty()) {
                return;
            }
            if (!engineByTitles()) {
                notTheOne = QStringLiteral("Seabass could not read which folders \"%1\" lies in, so it cannot tell it "
                                           "from another playlist that reads the same: nothing was changed. Open "
                                           "Library Health again, then choose the library to follow once more.")
                                .arg(QString::fromStdString(m_playlist));
            } else if (there != m_referenceTitles) {
                notTheOne = QStringLiteral("In %1, \"%2\" is another playlist, with other folders and another name that "
                                           "only read the same: nothing was changed. Open Library Health again, then "
                                           "choose the library to follow once more.")
                                .arg(libraryName(format), QString::fromStdString(m_playlist));
            }
        };
        std::map<std::string, int> spellings = m_twinsAtScan;
        const auto count = [&spellings](const char *format, int now) {
            spellings[format] = std::max(spellings[format], now);
        };
        bool rekordboxLacksIt = false;
        // #361: a "<name> tracks" playlist Seabass paired on the Pioneer
        // side holds the own tracks of the Engine playlist "<name>"; made
        // in Engine as a playlist of its own it would be a twin of those
        // tracks. The scan compares it as "<name>", so only a scan from
        // before the pairing asks for it.
        const bool engineCreates = std::any_of(m_alignments.begin(), m_alignments.end(),
                                               [](const auto &a) { return a.format == "engine" && a.create; });
        bool pioneerTracksChild = false;
        // The Pioneer libraries' trees as this save has them, for a
        // playlist this change makes there (#361).
        std::map<std::string, std::vector<PioneerPlaylistNode>> pioneerTrees;
        const std::string enginePath = m_enginePath.toStdString();
        const std::vector<std::string> titles = engineByTitles() ? m_referenceTitles : std::vector<std::string>{m_playlist};
        const auto engineNodeIn = [&](const std::vector<domain::EnginePlaylistInfo> &nodes) -> std::int64_t {
            for (const auto &node : nodes) {
                if (node.titles == titles) {
                    return node.id;
                }
            }
            return 0;
        };
        // The Engine playlist this change writes, as it is before the
        // change writes anything: what a folder's paired child is checked
        // against, once, here (#392). Never again after a write, which
        // would see Engine already changed.
        std::optional<std::int64_t> engineIdBefore;
        const auto engineIdNow = [&]() -> std::int64_t {
            if (!engineIdBefore) {
                engineIdBefore = m_scannedEngineId;
                if (*engineIdBefore == 0 && !enginePath.empty()
                    && present(pathFromUtf8(enginePath) / "Database2" / "m.db")) {
                    engineIdBefore =
                        engineNodeIn(infrastructure::engine::listEnginePlaylists(rootFor("engine", enginePath).first));
                }
            }
            return *engineIdBefore;
        };
        const auto onlyEngineFilesNow = [&](const std::vector<std::string> &files) {
            const std::int64_t id = engineIdNow();
            return id != 0 && onlyEngineTracksBeforeWrite(ctx, m_enginePath, id, files);
        };
        const QString nothingChanged = QStringLiteral("nothing was changed");
        // rekordbox's paired child of the folder at the path, decided
        // before the first write, and what refuses the save. OneLibrary's
        // folder is always made and paired by makePioneerTracksChildren(),
        // which goes by the child's id.
        std::map<std::string, PioneerTracksChild> plannedChild;
        QString unsureChild;
        // #411: the playlist itself is a paired child under another name.
        // Followed anywhere as a playlist of its own it might be a twin of
        // Engine's tracks: refused where Seabass cannot tell.
        const auto askRenamedChild = [&](const char *format, const std::vector<PioneerPlaylistNode> &tree,
                                         const std::function<std::vector<std::string>(std::int64_t)> &filesOf) {
            const RenamedTracksChildAt child =
                renamedTracksChildAt(ctx, m_pioneerRoot, m_enginePath, format, tree, m_playlist, filesOf, engineCreates);
            pioneerTracksChild = pioneerTracksChild || (engineCreates && child.own);
            unsureChild = unsureChild.isEmpty() ? child.refusal : unsureChild;
        };
        // export.pdb as planned from, for the files of a paired child.
        std::optional<infrastructure::rekordbox::PdbRowWriter> planRows;
        if (!pioneer.empty() && present(pathFromUtf8(pioneer) / "rekordbox" / "export.pdb")) {
            // Parsed into memory, never opened for writing: reading
            // export.pdb leaves the stick as it was.
            const std::string root = rootFor("rekordbox", pioneer).first;
            // A playlist created by an earlier change is in the save's
            // shared buffer of export.pdb; the file read here has to have it.
            ctx.landHeldWrites();
            planRows.emplace(pathToUtf8(pathFromUtf8(root) / "rekordbox" / "export.pdb"));
            const infrastructure::rekordbox::PdbRowWriter &rows = *planRows;
            // Folders count: a folder and a playlist at one path are two.
            const int n = static_cast<int>(pdbPlaylistCountAt(rows, m_playlist));
            count("rekordbox", n);
            const auto tree = pioneerTreeOf(rows.playlistTree());
            checkTitles("rekordbox", pioneerTitlesAt(tree, m_playlist));
            pioneerTrees["rekordbox"] = tree;
            for (const auto &a : m_alignments) {
                // A folder paired with its "<name> tracks" playlist is
                // written there (#361).
                if (n <= 1 && a.format == "rekordbox" && !a.create && (!a.remove.empty() || !a.add.empty())
                    && !pdbPlaylistAt(rows, m_playlist)) {
                    const PioneerTracksChildPlan plan = planPioneerTracksChild(
                        ctx, m_pioneerRoot, "rekordbox", tree, m_playlist, engineIdNow(),
                        [&](std::int64_t id) {
                            return pdbPlaylistFiles(rows, infrastructure::paths::normalStickRootForCatalogPath(pioneer),
                                                    static_cast<std::uint32_t>(id));
                        },
                        onlyEngineFilesNow, nothingChanged);
                    if (plan.child) {
                        plannedChild["rekordbox"] = *plan.child;
                    } else if (!plan.refusal.isEmpty()) {
                        unsureChild = plan.refusal;
                    } else {
                        rekordboxLacksIt = true;
                    }
                }
            }
            pioneerTracksChild = pioneerTracksChild
                                 || (engineCreates
                                     && isPioneerTracksChildPath(ctx, m_pioneerRoot, "rekordbox", tree, m_playlist));
            askRenamedChild("rekordbox", tree, [&](std::int64_t id) {
                return pdbPlaylistFiles(rows, infrastructure::paths::normalStickRootForCatalogPath(pioneer),
                                        static_cast<std::uint32_t>(id));
            });
        }
        if (!pioneer.empty()
            && present(pathFromUtf8(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer)))) {
            // The save's writer when one is open (it sees this save's
            // writes). Otherwise a copy, never the live database: a
            // read-only connection to it writes the -shm, and a writer
            // that writes nothing leaves it on the stick.
            if (auto *writer = existingOneLibraryWriter(ctx, pioneer)) {
                count("onelibrary", writer->playlistCountAtPath(m_playlist));
                pioneerTrees["onelibrary"] = pioneerTreeOf(writer->playlistTree());
                checkTitles("onelibrary", pioneerTitlesAt(pioneerTreeOf(writer->playlistTree()), m_playlist));
                pioneerTracksChild = pioneerTracksChild
                                     || (engineCreates
                                         && isPioneerTracksChildPath(ctx, m_pioneerRoot, "onelibrary",
                                                                     pioneerTreeOf(writer->playlistTree()), m_playlist));
                askRenamedChild("onelibrary", pioneerTrees["onelibrary"], [&](std::int64_t id) {
                    return oneLibraryPlaylistFiles(*writer, infrastructure::paths::normalStickRootForCatalogPath(pioneer), id);
                });
            } else {
                const auto paths = infrastructure::onelibrary::oneLibraryPlaylistPaths(pioneer);
                count("onelibrary", static_cast<int>(std::count(paths.begin(), paths.end(), m_playlist)));
                pioneerTrees["onelibrary"] = pioneerTreeOf(infrastructure::onelibrary::oneLibraryPlaylistTree(pioneer));
                checkTitles("onelibrary",
                            pioneerTitlesAt(pioneerTreeOf(infrastructure::onelibrary::oneLibraryPlaylistTree(pioneer)),
                                            m_playlist));
                pioneerTracksChild =
                    pioneerTracksChild
                    || (engineCreates
                        && isPioneerTracksChildPath(ctx, m_pioneerRoot, "onelibrary",
                                                    pioneerTreeOf(infrastructure::onelibrary::oneLibraryPlaylistTree(pioneer)),
                                                    m_playlist));
                askRenamedChild("onelibrary", pioneerTrees["onelibrary"], [&](std::int64_t id) {
                    std::vector<std::string> files;
                    for (const auto &track : infrastructure::onelibrary::OneLibraryReader(pioneer).readTracks()) {
                        for (const auto &membership : track.playlists) {
                            if (membership.playlistId != 0 && membership.playlistId == static_cast<std::uint32_t>(id)) {
                                files.push_back(track.filePath);
                            }
                        }
                    }
                    return files;
                });
            }
        }
        if (!enginePath.empty() && present(pathFromUtf8(enginePath) / "Database2" / "m.db")) {
            const auto [root, saving] = rootFor("engine", enginePath);
            // The stick's m.db, when nothing in the save writes it, from
            // a copy whenever a read would write beside it. The reference's titles, when they spell this path, tell a
            // playlist from another that spells it too (#324).
            const bool one = saving && engineByTitles() && [&] {
                try {
                    infrastructure::engine::resolveEnginePlaylistId(root, m_referenceTitles);
                    return true;
                } catch (const std::runtime_error &) {
                    return false;
                }
            }();
            if (one) {
                // The one playlist the titles name: the scan planned from
                // it alone when it passed no Engine twin count, and a count
                // it did pass (a plan from the union) still refuses.
                spellings["engine"] = std::max(spellings["engine"], 1);
            } else {
                for (const auto &node : infrastructure::engine::listEnginePlaylists(root)) {
                    if (node.path == m_playlist) {
                        checkTitles("engine", node.titles);
                    }
                }
                count("engine", infrastructure::engine::enginePlaylistCountAtPath(
                                    root, m_playlist,
                                    saving ? infrastructure::ReadFor::Writing : infrastructure::ReadFor::Reading));
            }
        }
        if (const QString why = twinsRefusal(spellings, m_playlist); !why.isEmpty()) {
            return ChangeOutcome::failure(why);
        }
        if (!notTheOne.isEmpty()) {
            return ChangeOutcome::failure(notTheOne);
        }
        if (pioneerTracksChild) {
            const auto slash = m_playlist.rfind('/');  // path-ok: display only, names the folder in a refusal
            return ChangeOutcome::failure(
                QStringLiteral("\"%1\" holds the tracks of Engine's playlist \"%2\" on the Pioneer side, so Seabass "
                               "does not make it in Engine as a playlist of its own: nothing was changed. Open "
                               "Library Health again: the check then compares it with \"%2\".")
                    .arg(QString::fromStdString(m_playlist), QString::fromStdString(m_playlist.substr(0, slash))));
        }
        if (!unsureChild.isEmpty()) {
            return ChangeOutcome::failure(unsureChild);
        }
        if (rekordboxLacksIt) {
            return ChangeOutcome::failure(
                QStringLiteral("rekordbox has no playlist \"%1\" any more, so nothing was changed. Open Library "
                               "Health again, then choose the library to follow once more.")
                    .arg(QString::fromStdString(m_playlist)));
        }
        // #361: where this change would make the playlist on the Pioneer
        // side and a folder is in its place, or Engine's playlist holds
        // playlists too, its tracks go to the folder's "<name> tracks"
        // playlist. Planned here, before the first write: both Pioneer
        // libraries can take it, or neither is touched.
        std::vector<std::string> tracksChildFormats;
        std::set<std::string> engineFiles;
        std::int64_t tracksChildEngineId = 0;
        const auto fileKey = [](const std::string &file) { return application::normalizedPathKey(file); };
        // An older build listed tracks against OneLibrary's folder: the
        // scan shows it as a playlist, and this change, which only adds
        // and removes, goes the same way, moving those rows (#361).
        const auto strayFolderRows = [&](const domain::PlaylistAlignment &a) {
            return !a.create && a.format == "onelibrary" && pioneerFolderAt(pioneerTrees[a.format], m_playlist);
        };
        if (std::any_of(m_alignments.begin(), m_alignments.end(), [&](const auto &a) {
                return (a.create && a.format != "engine") || strayFolderRows(a);
            })) {
            std::vector<domain::EnginePlaylistInfo> engineNodes;
            if (!enginePath.empty() && present(pathFromUtf8(enginePath) / "Database2" / "m.db")) {
                engineNodes = infrastructure::engine::listEnginePlaylists(rootFor("engine", enginePath).first);
            }
            tracksChildEngineId = engineNodeIn(engineNodes);
            const bool engineHoldsPlaylists =
                std::any_of(engineNodes.begin(), engineNodes.end(), [&](const domain::EnginePlaylistInfo &node) {
                    return node.titles.size() > titles.size()
                           && std::equal(titles.begin(), titles.end(), node.titles.begin());
                });
            for (const auto &a : m_alignments) {
                if ((!a.create || a.format == "engine") && !strayFolderRows(a)) {
                    continue;
                }
                const auto &tree = pioneerTrees[a.format];
                const bool there = !pioneerTitlesAt(tree, m_playlist).empty();
                if (there ? !pioneerFolderAt(tree, m_playlist) : !engineHoldsPlaylists) {
                    continue;  // a playlist there already, or to be made as one
                }
                if (tracksChildEngineId == 0 && !engineCreates) {
                    return ChangeOutcome::failure(
                        QStringLiteral("In %1 \"%2\" is a folder, and Engine has no playlist \"%2\" whose tracks it could "
                                       "hold: nothing was changed. Rename the folder or the playlist, then open "
                                       "Library Health again.")
                            .arg(libraryName(a.format), QString::fromStdString(m_playlist)));
                }
                if (const QString why = pioneerTracksChildRefusal(ctx, m_pioneerRoot, a.format, tree, m_playlist);
                    !why.isEmpty()) {
                    return ChangeOutcome::failure(why);
                }
                tracksChildFormats.push_back(a.format);
                for (const auto &track : a.add) {
                    engineFiles.insert(fileKey(track.filePath));
                }
            }
        }
        // Without its titles a path with a "/" may be a playlist inside a
        // folder or one name: the child would be made under a guess.
        if (!tracksChildFormats.empty()) {
            if (const std::string refusal = createRefusalFor(m_playlist, engineByTitles() ? m_referenceTitles
                                                                                        : std::vector<std::string>{});
                !refusal.empty()) {
                return ChangeOutcome::failure(QString::fromStdString(refusal));
            }
        }
        // A child still in the folder that Seabass cannot show is the one
        // it made (renamed, its pairing gone or stale) refuses the save in
        // any library before the first write: never written into, never
        // joined by a second "<name> tracks" (#392).
        for (const std::string &format : tracksChildFormats) {
            const std::string stickRoot = infrastructure::paths::normalStickRootForCatalogPath(pioneer);
            const auto filesOf = [&](std::int64_t id) -> std::vector<std::string> {
                if (format == "rekordbox") {
                    return planRows ? pdbPlaylistFiles(*planRows, stickRoot, static_cast<std::uint32_t>(id))
                                    : std::vector<std::string>{};
                }
                // This change writes OneLibrary (it is in the list), so
                // its writer is opened as the write below opens it.
                ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), Label);
                return oneLibraryPlaylistFiles(sharedOneLibraryWriter(ctx, pioneer), stickRoot, id);
            };
            const auto onlyEngineFiles = [&](const std::vector<std::string> &files) {
                return !files.empty()
                       && (std::all_of(files.begin(), files.end(),
                                       [&](const std::string &f) { return !f.empty() && engineFiles.contains(fileKey(f)); })
                           || (tracksChildEngineId != 0
                               && onlyEngineTracksBeforeWrite(ctx, m_enginePath, tracksChildEngineId, files)));
            };
            const PioneerTracksChildPlan plan =
                planPioneerTracksChild(ctx, m_pioneerRoot, format, pioneerTrees[format], m_playlist,
                                       tracksChildEngineId, filesOf, onlyEngineFiles, nothingChanged);
            if (!plan.refusal.isEmpty()) {
                return ChangeOutcome::failure(plan.refusal);
            }
        }
        const auto asTracksChild = [&](const std::string &format) {
            return std::find(tracksChildFormats.begin(), tracksChildFormats.end(), format) != tracksChildFormats.end();
        };
        // Engine's playlist is found once and written by id (#324). The
        // reference's titles tell it from another that spells the same
        // path; without them the whole spelling must name one. Found before any
        // library is written, unless this save creates it below.
        std::optional<std::int64_t> engineListId;
        const auto resolveEngineListByName = [&](const std::string &root) {
            if (!engineByTitles()) {
                const std::vector<std::int64_t> ids = infrastructure::engine::enginePlaylistIdsAtPath(root, m_playlist);
                if (ids.empty()) {
                    throw std::runtime_error("engine: no playlist \"" + m_playlist
                                             + "\" (it may have been renamed or removed since it was read); open "
                                               "Library Health again and retry");
                }
                if (ids.size() > 1) {
                    throw std::runtime_error("engine: " + std::to_string(ids.size()) + " playlists spell \"" + m_playlist
                                             + "\"; refusing to pick one. Rename one of them in Engine DJ, then open "
                                               "Library Health again");
                }
                return ids.front();
            }
            return infrastructure::engine::resolveEnginePlaylistId(root, m_referenceTitles);
        };
        // The scan planned from one Engine playlist (m_scannedEngineId): an
        // earlier change of this save may have deleted and recreated it,
        // and the titles then name a new playlist the plan was not built
        // from, which it would fill only in part.
        const auto resolveEngineList = [&](const std::string &root) {
            const std::int64_t id = resolveEngineListByName(root);
            if (m_scannedEngineId != 0 && id != m_scannedEngineId) {
                throw std::runtime_error("Engine's playlist \"" + m_playlist
                                         + "\" is not the one the scan planned from, so nothing was changed. "
                                           "Open Library Health again, then choose the library to follow once more.");
            }
            (void)infrastructure::engine::withoutTagLists(enginePath, root, {id}, m_playlist);  // throws (#369)
            return id;
        };
        for (const auto &a : m_alignments) {
            if (a.format == "engine" && !a.create && (!a.add.empty() || !a.remove.empty())) {
                engineListId = resolveEngineList(
                    sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), m_itemCountHint, Label).writeRoot());
            }
        }
        for (const auto &a : m_alignments) {
            if (a.create && !asTracksChild(a.format)) {
                // Made empty, then filled below like any other copy.
                created << createPlaylistIn(ctx, m_pioneerRoot, m_enginePath, m_playlist,
                                            QStringList{QString::fromStdString(a.format)}, m_itemCountHint, Label,
                                            m_referenceTitles);
            }
        }
        // After Engine's own create, whose new playlist these may pair with.
        std::map<std::string, PioneerTracksChildMade> tracksChildren;
        if (!tracksChildFormats.empty()) {
            if (tracksChildEngineId == 0) {
                tracksChildEngineId =
                    engineNodeIn(infrastructure::engine::listEnginePlaylists(rootFor("engine", enginePath).first));
            }
            tracksChildren = makePioneerTracksChildren(ctx, m_pioneerRoot, m_enginePath, tracksChildFormats, titles, tracksChildEngineId,
                                                       engineFiles, fileKey, m_itemCountHint, Label);
            for (const std::string &format : tracksChildFormats) {
                if (tracksChildren.at(format).made) {
                    created << QString::fromStdString(format);
                }
            }
        }
        for (const auto &a : m_alignments) {
            if (a.format == "rekordbox") {
                // Removals and additions the way rekordbox makes them
                // (PdbRowWriter::removePlaylistEntries and
                // appendPlaylistEntries, #62), refused whole when the
                // rows cannot be placed as rekordbox would.
                if (a.remove.empty() && a.add.empty()) {
                    continue;
                }
                FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", pioneer, m_itemCountHint, Label);
                // A playlist created above is in the save's shared buffer
                // of export.pdb; the file this opens has to have it.
                ctx.landHeldWrites();
                const std::string root = session.writeRoot();
                infrastructure::rekordbox::PdbRowWriter rows(pathToUtf8(pathFromUtf8(root) / "rekordbox" / "export.pdb"));
                // The one playlist at the path; two spelling it refuse
                // the save (caught below), since editing would guess.
                const auto madeChild = tracksChildren.find(a.format);
                auto playlist = madeChild != tracksChildren.end()
                                    ? std::optional<std::uint32_t>(static_cast<std::uint32_t>(madeChild->second.id))
                                    : pdbPlaylistAt(rows, m_playlist);
                if (!playlist) {
                    // A folder: its paired "<name> tracks" playlist holds
                    // the tracks of Engine's playlist (#361), as planned
                    // before the first write (#392).
                    if (const auto child = plannedChild.find("rekordbox"); child != plannedChild.end()) {
                        playlist = static_cast<std::uint32_t>(child->second.id);
                    }
                }
                if (!playlist) {
                    return ChangeOutcome::failure(
                        QStringLiteral("rekordbox has no playlist \"%1\" any more. Open Library Health again, "
                                       "then choose the library to follow once more.")
                            .arg(QString::fromStdString(m_playlist)));
                }
                size_t cleared = 0;
                size_t appended = 0;
                try {
                    if (!a.remove.empty()) {
                        std::set<uint32_t> ids;
                        for (const auto &track : a.remove) {
                            ids.insert(static_cast<uint32_t>(std::stoul(track.sourceId)));
                        }
                        cleared = rows.removePlaylistEntries(*playlist, ids);
                    }
                    if (!a.add.empty()) {
                        std::vector<uint32_t> ids;
                        for (const auto &track : a.add) {
                            ids.push_back(static_cast<uint32_t>(std::stoul(track.sourceId)));
                        }
                        appended = rows.appendPlaylistEntries(*playlist, ids);
                    }
                } catch (const infrastructure::rekordbox::PdbPageFull &e) {
                    return ChangeOutcome::failure(
                        QStringLiteral("export.pdb: the playlist's entries could not be placed (%1)").arg(QString::fromStdString(e.what())));
                }
                if (cleared + appended > 0) {
                    if (!rows.commit()) {
                        return ChangeOutcome::failure(QString::fromStdString(rows.notWrittenText()));
                    }
                    session.noteItemApplied();
                    removed += static_cast<int>(cleared);
                    added += static_cast<int>(appended);
                }
            } else if (a.format == "onelibrary") {
                ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pioneer), Label);
                // Twins at the path were refused before the first write.
                auto &writer = sharedOneLibraryWriter(ctx, pioneer);
                // A folder paired with its "<name> tracks" playlist is
                // written there by the child's id (#361), the child decided
                // before the first write (makePioneerTracksChildren(), #392).
                const std::string path = m_playlist;
                const auto madeChild = tracksChildren.find(a.format);
                // Tracks an older build listed against the folder go into
                // its "<name> tracks" playlist first, in their order; those
                // Engine's playlist lacks are only taken off (#361).
                // A removal not in the folder is in the child: taken off
                // there below.
                if (madeChild != tracksChildren.end()) {
                    std::vector<std::string> drop;
                    for (const auto &track : a.remove) {
                        drop.push_back(track.filePath);
                    }
                    removed += writer.moveFolderTracksTo(m_playlist, madeChild->second.id, drop).second;
                }
                // A row gone since the scan (the leftover repair in the
                // same save removes it) has nothing to add or take out.
                for (const auto &track : a.add) {
                    try {
                        const bool gained = madeChild != tracksChildren.end()
                                                ? writer.addToPlaylistById(madeChild->second.id, track.filePath)
                                                : writer.addToPlaylist(path, track.filePath);
                        added += gained ? 1 : 0;
                    } catch (const infrastructure::onelibrary::OneLibraryRowMissing &) {
                    }
                }
                for (const auto &track : a.remove) {
                    try {
                        const bool lost = madeChild != tracksChildren.end()
                                              ? writer.removeFromPlaylistById(madeChild->second.id, track.filePath)
                                              : writer.removeFromPlaylist(path, track.filePath);
                        removed += lost ? 1 : 0;
                    } catch (const infrastructure::onelibrary::OneLibraryRowMissing &) {
                    }
                }
            } else if (a.format == "engine") {
                FormatWriteSession &session =
                    sharedFormatWriteSession(ctx, "engine", m_enginePath.toStdString(), m_itemCountHint, Label);
                const std::string root = session.writeRoot();
                if (!engineListId) {
                    engineListId = resolveEngineList(root);
                }
                const std::int64_t listId = *engineListId;
                for (const auto &track : a.add) {
                    added += infrastructure::engine::addToEnginePlaylistById(root, listId, std::stoll(track.sourceId)) ? 1 : 0;
                }
                for (const auto &track : a.remove) {
                    removed +=
                        infrastructure::engine::removeFromEnginePlaylistById(root, listId, std::stoll(track.sourceId)) ? 1 : 0;
                }
                session.noteItemApplied();
            }
        }
    } catch (const std::exception &e) {
        return ChangeOutcome::failure(QString::fromStdString(e.what()));
    }
    std::string made;
    if (!created.isEmpty()) {
        QStringList names;
        for (const QString &format : created) {
            names << libraryName(format.toStdString());
        }
        made = "created in " + names.join(QStringLiteral(" and ")).toStdString() + ", ";
    }
    const std::string summary = std::string(Label) + ": \"" + m_playlist + "\" matched to "
                                + libraryName(m_reference).toStdString() + ": " + made + std::to_string(added)
                                + " entr(ies) added, " + std::to_string(removed) + " removed";
    if (created.isEmpty() && added == 0 && removed == 0) {
        // Every copy holds it already (a second save of the same change,
        // or the player made the same edit): nothing was written.
        ctx.log().record(summary + ", skipped");
        return ChangeOutcome::skip();
    }
    ctx.log().record(summary);
    return ChangeOutcome::success();
}

}  // namespace seabass::gui
