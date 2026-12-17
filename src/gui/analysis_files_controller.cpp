// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/analysis_files_controller.hpp"

#include <QVariantMap>

#include <exception>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "domain/track.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/main_thread_shared.hpp"
#include "gui/qt_progress_reporter.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;
using infrastructure::rekordbox::BrokenAnlzFile;

std::shared_ptr<const AnalysisFilesScan> scanAnalysisFiles(const QString &rekordboxPath,
                                                           application::ProgressReporter &reporter,
                                                           const std::function<bool()> &stop,
                                                           application::CancellationToken cancel)
{
    auto scan = std::make_shared<AnalysisFilesScan>();
    const std::string pioneer = rekordboxPath.toStdString();
    if (pioneer.empty()) {
        return scan;
    }
    std::vector<std::pair<const char *, QString>> present;
    std::error_code ec;
    if (fs::exists(pathFromUtf8(pioneer) / "rekordbox" / "export.pdb", ec) || ec) {
        present.emplace_back("rekordbox", QStringLiteral("DeviceLibrary"));
    }
    if (infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneer)) {
        present.emplace_back("onelibrary", QStringLiteral("OneLibrary"));
    }
    std::vector<std::vector<domain::Track>> rows;
    std::string why;
    for (const auto &[format, name] : present) {
        try {
            rows.push_back(LibraryCatalogCache::instance().tracksFor(
                format, pioneer, LibraryCatalogCache::Detail::Tracks, application::NullProgressReporter::instance(), cancel));
        } catch (const application::OperationCancelled &) {
            throw;
        } catch (const std::exception &e) {
            scan->unreadLibraries << name;
            why = e.what();
        }
    }
    if (rows.empty() && !present.empty()) {
        throw std::runtime_error(why);
    }
    std::vector<const std::vector<domain::Track> *> libraries;
    for (const auto &library : rows) {
        libraries.push_back(&library);
    }
    bool started = false;
    scan->found = infrastructure::rekordbox::scanAnlzFiles(
        libraries, pathFromUtf8(infrastructure::paths::normalStickRootForCatalogPath(pioneer)),
        [&] { return cancel.cancelled() || stop(); },
        [&](std::size_t done, std::size_t total) {
            if (!started) {
                reporter.start("Reading the analysis files", total);
                started = true;
            }
            reporter.tick(done);
        });
    cancel.throwIfCancelled();
    if (started) {
        reporter.finish();
    }
    if (scan->found.stickGone) {
        throw std::runtime_error("the stick is no longer there");
    }
    return scan;
}

AnalysisFilesController::AnalysisFilesController(QObject *parent) : QObject(parent) {}

AnalysisFilesController::~AnalysisFilesController() = default;

void AnalysisFilesController::setErrorMessage(const QString &message)
{
    if (m_errorMessage != message) {
        m_errorMessage = message;
        emit errorMessageChanged();
    }
}

void AnalysisFilesController::setScanProgress(int current, int total)
{
    m_scanCurrent = current;
    m_scanTotal = total;
    emit scanProgressChanged();
}

void AnalysisFilesController::forgetResult()
{
    m_result.reset();
    m_broken.clear();
    m_outdated = false;
    emit scanChanged();
}

void AnalysisFilesController::attachSession(const QString &rekordboxPath)
{
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(rekordboxPath));
    if (session == m_session) {
        return;
    }
    if (m_session) {
        disconnect(m_session, nullptr, this, nullptr);
    }
    m_session = session;
    if (m_session) {
        connect(m_session, &LibraryEditSession::stateChanged, this, &AnalysisFilesController::onSessionState);
    }
}

void AnalysisFilesController::onSessionState()
{
    if (!m_session || !m_session->writing()) {
        return;
    }
    if (m_scan.busy()) {
        m_scan.cancel();
        forgetResult();
        setErrorMessage(tr("A save started, so the check was stopped. Check again when the save has finished."));
    } else if (m_result && !m_outdated) {
        m_outdated = true;
        emit scanChanged();
    }
}

void AnalysisFilesController::scan(const QString &rekordboxPath)
{
    attachSession(rekordboxPath);
    if (m_session && m_session->writing()) {
        setErrorMessage(tr("A save is writing to the stick. Check again when it has finished."));
        return;
    }
    setErrorMessage({});
    setScanProgress(0, 0);
    m_stop = application::CancellationToken();
    auto reporter = makeMainThreadShared<QtProgressReporter>();
    const auto current = m_scan.speaksForNext();
    connect(reporter.get(), &QtProgressReporter::started, this, [this, current](const QString &, int total) {
        if (current()) {
            setScanProgress(0, total);
        }
    });
    connect(reporter.get(), &QtProgressReporter::progressed, this, [this, current](int done) {
        if (current()) {
            setScanProgress(done, m_scanTotal);
        }
    });

    AsyncRequest<std::shared_ptr<const AnalysisFilesScan>>::Ending ending;
    ending.result = [this](std::shared_ptr<const AnalysisFilesScan> &&result) {
        m_result = std::move(result);
        m_outdated = false;
        m_broken.clear();
        for (const auto &track : m_result->found.broken) {
            QVariantList files;
            for (const BrokenAnlzFile &file : track.files) {
                using State = BrokenAnlzFile::State;
                files << QVariantMap{
                    {QStringLiteral("name"), QString::fromStdString(pathToUtf8(pathFromUtf8(file.path).filename()))},
                    {QStringLiteral("state"), file.state == State::Missing   ? QStringLiteral("missing")
                                                  : file.state == State::Damaged ? QStringLiteral("damaged")
                                                                                 : QStringLiteral("unreadable")}};
            }
            const std::string name = pathToUtf8(pathFromUtf8(track.audioFile).filename());
            m_broken << QVariantMap{{QStringLiteral("title"), QString::fromStdString(track.title.empty() ? name : track.title)},
                                    {QStringLiteral("artist"), QString::fromStdString(track.artist)},
                                    {QStringLiteral("filePath"), QString::fromStdString(track.audioFile)},
                                    {QStringLiteral("audioThere"), track.audioThere},
                                    {QStringLiteral("files"), files}};
        }
        emit scanChanged();
    };
    ending.error = [this](const QString &message) {
        forgetResult();
        setErrorMessage(tr("The analysis files could not be checked. Make sure that the stick is plugged in, then press "
                           "Check All Tracks. (%1)")
                            .arg(message));
    };
    ending.cancelled = [] {};
    const QString stickRoot = QString::fromStdString(
        pathToGenericUtf8(pathFromUtf8(rekordboxPath.toStdString()).parent_path()));
    m_scan.restart(QStringLiteral("analysis-files:") + rekordboxPath, stickRoot,
                   [rekordboxPath, reporter, stop = m_stop](application::CancellationToken cancel) {
                       return scanAnalysisFiles(rekordboxPath, *reporter, [stop] { return stop.cancelled(); }, cancel);
                   },
                   std::move(ending));
}

void AnalysisFilesController::stop()
{
    m_stop.cancel();
}

}  // namespace seabass::gui
