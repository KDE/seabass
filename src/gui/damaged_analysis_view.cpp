// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/damaged_analysis_view.hpp"

#include <QFutureWatcher>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <set>
#include <system_error>
#include <utility>
#include <vector>

#include "application/path_key.hpp"
#include "gui/async_request.hpp"
#include "gui/future_result.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/stick_events.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_scan.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

namespace
{

// The state of one BrokenAnlzFile as a number, worst last, so the worst of
// several files is the maximum: Missing 1, Damaged 2, Unreadable 3.
int badnessOf(infrastructure::rekordbox::BrokenAnlzFile::State state)
{
    return static_cast<int>(state) + 1;
}

}  // namespace

std::string analysisFileStateOf(const std::string &format, const std::string &libraryPath,
                                const std::string &filePath)
{
    try {
        // Engine keeps its analysis in its database, not in files: there is
        // no analysis file of its to be damaged.
        if (format != "rekordbox" && format != "onelibrary") {
            return {};
        }
        if (libraryPath.empty() || filePath.empty()) {
            return {};
        }
        const std::string root = infrastructure::paths::normalStickRootForCatalogPath(libraryPath);
        if (root.empty()) {
            return {};
        }
        // A stick that is no longer there says nothing.
        std::error_code ec;
        if (!fs::is_directory(infrastructure::longPathSafe(pathFromUtf8(root) / "PIONEER"), ec)) {
            return {};
        }
        const std::vector<domain::Track> rows =
            LibraryCatalogCache::instance().tracksFor(format, libraryPath, LibraryCatalogCache::Detail::Tracks);
        const std::string wanted = application::normalizedPathKey(filePath);
        std::vector<fs::path> dats;
        std::set<std::string> seen;
        for (const domain::Track &row : rows) {
            if (row.analysisFile.size() < 2 || application::normalizedPathKey(row.filePath) != wanted) {
                continue;
            }
            if (seen.insert(application::normalizedPathKey(row.analysisFile)).second) {
                dats.push_back(pathFromUtf8(root) / pathFromUtf8(row.analysisFile.substr(1)));
            }
        }
        std::size_t filesRead = 0;
        int worst = 0;
        for (const fs::path &dat : dats) {
            for (const infrastructure::rekordbox::BrokenAnlzFile &broken :
                 infrastructure::rekordbox::brokenAnlzSiblingsOf(dat, filesRead)) {
                worst = std::max(worst, badnessOf(broken.state));
            }
        }
        switch (worst) {
        case 3:
            return "unreadable";
        case 2:
            return "damaged";
        case 1:
            return "missing";
        default:
            return {};
        }
    } catch (const std::exception &) {
        return {};
    }
}

DamagedAnalysisMarks::DamagedAnalysisMarks(QObject *parent) : QObject(parent)
{
    // A restored backup or a clone replaced the stick's files: their analysis
    // files too, maybe.
    connect(&StickEvents::instance(), &StickEvents::stickContentsChanged, this, &DamagedAnalysisMarks::refresh);
    connect(&StickEvents::instance(), &StickEvents::stickGone, this, &DamagedAnalysisMarks::forgetBelow);
}

DamagedAnalysisMarks::~DamagedAnalysisMarks() = default;

QString DamagedAnalysisMarks::stateFor(const QString &format, const QString &libraryPath, const QString &filePath)
{
    // Engine keeps its analysis in its database, not in files: nothing to
    // check, so no check is started.
    if (format != QLatin1String("rekordbox") && format != QLatin1String("onelibrary")) {
        return {};
    }
    if (libraryPath.isEmpty() || filePath.isEmpty()) {
        return {};
    }
    const QString key = format + QLatin1Char('\x1f') + libraryPath + QLatin1Char('\x1f') + filePath;
    const auto known = m_known.find(key);
    if (known == m_known.end()) {
        startCheck(key, format, libraryPath, filePath);
        return {};
    }
    if (m_reread.erase(key) > 0) {
        startCheck(key, format, libraryPath, filePath);
    }
    return known->second.state;
}

void DamagedAnalysisMarks::refresh()
{
    // A check under way is asked again once it is in: it may have begun
    // before the save.
    for (const auto &[key, entry] : m_known) {
        m_reread.insert(key);
    }
    for (const QString &key : m_checking) {
        m_reread.insert(key);
    }
    m_known.clear();
    bump();
}

void DamagedAnalysisMarks::startCheck(const QString &key, const QString &format, const QString &libraryPath,
                                      const QString &filePath)
{
    if (!m_checking.insert(key).second) {
        return;
    }
    const std::uint64_t generation = m_generation[libraryPath];
    auto *watcher = new QFutureWatcher<QString>(this);
    connect(watcher, &QFutureWatcherBase::finished, this,
            [this, watcher, key, format, libraryPath, filePath, generation] {
                const QString state = takeResult(*watcher);
                watcher->deleteLater();
                // The stick went away while this check ran: its answer is the
                // old stick's, never the next one's at that mount.
                if (generation != m_generation[libraryPath]) {
                    m_checking.erase(key);
                    return;
                }
                m_checking.erase(key);
                const auto known = m_known.find(key);
                if (known == m_known.end() || known->second.state != state) {
                    m_known.insert_or_assign(key, Entry{state, libraryPath});
                    bump();
                }
                // A save rewrote the stick while this check ran (or before
                // it): check again, whatever this one read.
                if (m_reread.erase(key) > 0) {
                    startCheck(key, format, libraryPath, filePath);
                }
            });
    const std::string fmt = format.toStdString();
    const std::string library = libraryPath.toStdString();
    const std::string file = filePath.toStdString();
    watcher->setFuture(runRead([fmt, library, file]() { return QString::fromStdString(analysisFileStateOf(fmt, library, file)); }));
}

void DamagedAnalysisMarks::forgetBelow(const QString &mountPoint)
{
    const std::string gone = infrastructure::paths::normalStickRoot(mountPoint.toStdString());
    const auto below = [&gone](const QString &libraryPath) {
        const std::string root = infrastructure::paths::normalStickRootForCatalogPath(libraryPath.toStdString());
        return root == gone || root.starts_with(gone + "/") || root.starts_with(gone + "\\");
    };
    std::set<QString> keys;
    for (const auto &[key, entry] : m_known) {
        if (below(entry.libraryPath)) {
            keys.insert(key);
        }
    }
    for (const QString &key : m_checking) {
        if (below(key.section(QLatin1Char('\x1f'), 1, 1))) {
            keys.insert(key);
        }
    }
    bool changed = false;
    for (const QString &key : keys) {
        m_known.erase(key);
        m_reread.erase(key);
        m_checking.erase(key);
        // A check still under way answers for the stick that went; one that
        // hangs no longer holds up a check of the next stick here.
        ++m_generation[key.section(QLatin1Char('\x1f'), 1, 1)];
        changed = true;
    }
    if (changed) {
        bump();
    }
}

void DamagedAnalysisMarks::bump()
{
    ++m_revision;
    emit revisionChanged();
}

}  // namespace seabass::gui
