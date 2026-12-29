// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QObject>
#include <QQmlEngine>
#include <QString>
#include <QStringList>
#include <QVariantList>

#include <functional>
#include <memory>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/async_request.hpp"
#include "infrastructure/rekordbox/anlz_scan.hpp"

namespace seabass::gui
{

class QtProgressReporter;

struct AnalysisFilesScan
{
    infrastructure::rekordbox::AnlzScanResult found;
    // Libraries on the stick that could not be read, as a person knows
    // them: their tracks were not checked.
    QStringList unreadLibraries;
};

// The scan, off the GUI thread: the tracks of DeviceLibrary and OneLibrary
// (Engine has no analysis files), then every analysis file they name. `stop`
// ends it with what was found; `cancel` throws. Throws when no library could
// be read at all.
std::shared_ptr<const AnalysisFilesScan> scanAnalysisFiles(const QString &rekordboxPath,
                                                           application::ProgressReporter &reporter,
                                                           const std::function<bool()> &stop,
                                                           application::CancellationToken cancel);

// Library Health's check for broken analysis files (#363). Reading every
// one takes long on a big stick, so it never starts by itself, and what it
// found when stopped stays listed. Reads only.
class AnalysisFilesController : public QObject
{
    Q_OBJECT
    QML_ELEMENT

    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    // There is a result, of a whole scan or of one that was stopped.
    Q_PROPERTY(bool checked READ checked NOTIFY scanChanged)
    Q_PROPERTY(bool stopped READ stopped NOTIFY scanChanged)
    // A save, an undo, a restore or a player wrote to this stick since: what is listed may be
    // mended by now, or not be all.
    Q_PROPERTY(bool outdated READ outdated NOTIFY scanChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    Q_PROPERTY(int scanCurrent READ scanCurrent NOTIFY scanProgressChanged)
    Q_PROPERTY(int scanTotal READ scanTotal NOTIFY scanProgressChanged)
    Q_PROPERTY(int trackCount READ trackCount NOTIFY scanChanged)
    Q_PROPERTY(int checkedCount READ checkedCount NOTIFY scanChanged)
    Q_PROPERTY(int brokenCount READ brokenCount NOTIFY scanChanged)
    Q_PROPERTY(QStringList unreadLibraries READ unreadLibraries NOTIFY scanChanged)
    // One map a track: {title, artist, filePath, audioThere, files}, each
    // of `files` {name, state ("missing", "damaged", "unreadable")}.
    Q_PROPERTY(QVariantList broken READ broken NOTIFY scanChanged)
    // Tracks another task came across with a broken analysis file
    // (noteMet()), without those in `broken`: {title, artist, filePath,
    // audioThere}. Gone once a check has read them all, or a task writes
    // the stick.
    Q_PROPERTY(QVariantList met READ met NOTIFY scanChanged)

public:
    explicit AnalysisFilesController(QObject *parent = nullptr);
    ~AnalysisFilesController() override;

    bool busy() const { return m_scan.busy(); }
    bool checked() const { return m_result != nullptr; }
    bool stopped() const { return m_result && m_result->found.cancelled; }
    bool outdated() const { return m_result && m_outdated; }
    QString errorMessage() const { return m_errorMessage; }
    int scanCurrent() const { return m_scanCurrent; }
    int scanTotal() const { return m_scanTotal; }
    int trackCount() const { return m_result ? static_cast<int>(m_result->found.tracks) : 0; }
    int checkedCount() const { return m_result ? static_cast<int>(m_result->found.tracksChecked) : 0; }
    int brokenCount() const { return static_cast<int>(m_broken.size()); }
    QStringList unreadLibraries() const { return m_result ? m_result->unreadLibraries : QStringList(); }
    QVariantList broken() const { return m_broken; }
    QVariantList met() const;

    // rekordboxPath is the stick's PIONEER folder. A task that writes the stick
    // meanwhile ends it, as it would read files half replaced.
    Q_INVOKABLE void scan(const QString &rekordboxPath);
    Q_INVOKABLE void stop();
    // `tracks` in place of those met before, of the same stick.
    Q_INVOKABLE void noteMet(const QString &rekordboxPath, const QVariantList &tracks);
    // The stick is another one than the last check read: that is outdated().
    Q_INVOKABLE void stickChanged();

signals:
    void busyChanged();
    void scanChanged();
    void errorMessageChanged();
    void scanProgressChanged();

private:
    void setErrorMessage(const QString &message);
    void onWrite();
    void watch(const QString &rekordboxPath);
    void forgetResult();
    void setScanProgress(int current, int total);

    QString m_errorMessage;
    int m_scanCurrent = 0;
    int m_scanTotal = 0;
    std::shared_ptr<const AnalysisFilesScan> m_result;
    QVariantList m_broken;
    QVariantList m_met;
    bool m_outdated = false;
    application::CancellationToken m_stop;
    AsyncRequest<std::shared_ptr<const AnalysisFilesScan>> m_scan{this, [this] { emit busyChanged(); }};
};

}  // namespace seabass::gui
