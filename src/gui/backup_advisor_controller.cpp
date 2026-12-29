// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/browsed_backup_root.hpp"
#include "backup_advisor_controller.hpp"

#include <QDateTime>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <filesystem>
#include <set>
#include <utility>

#include "gui/background_reads.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/library_fingerprint_reader.hpp"
#include "gui/future_result.hpp"
#include "infrastructure/engine/engine_library_layout.hpp"
#include "infrastructure/stick_backup/library_catalog_mtime.hpp"
#include "infrastructure/stick_backup/sqlite_db_set.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "infrastructure/system/stick_hardware_info.hpp"
#include "gui/qt_path.hpp"
#include "application/path_key.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;
using application::StickBackupAdvice;
using application::StickBackupAdviceInput;
using application::StickBackupDescription;

struct BackupAdvisorController::Result
{
    QString mountPoint;
    Request request;
    StickFacts facts;
    std::vector<StickBackupDescription> backups;
};

namespace
{

QString isoTime(std::int64_t unix)
{
    return unix > 0 ? QDateTime::fromSecsSinceEpoch(unix).toString(Qt::ISODate) : QString();
}

// Whether this advice stands only for as long as nobody's cues turn out
// different: this stick's fingerprint, or a peer's, is still missing its
// cues, and against the backup the verdict came from, or against a peer
// stick, everything else is identical. Tracks or playlists that differ
// settle it without the cues (matchFingerprints() answers Different at
// once), and so does a verdict no fingerprint was compared for.
bool cuesPendingFor(const StickBackupAdviceInput &input, const StickBackupAdvice &advice)
{
    if (!input.liveFingerprint) {
        return false;
    }
    const auto hangsOnCues = [&input](const domain::LibraryFingerprint &other) {
        return domain::matchFingerprints(*input.liveFingerprint, other) == domain::FingerprintMatch::IdenticalSoFar;
    };
    if (!advice.backupPath.empty()) {
        for (const StickBackupDescription &backup : input.backups) {
            if (backup.archivePath != advice.backupPath) {
                continue;
            }
            const std::optional<domain::LibraryFingerprint> stored = domain::LibraryFingerprint::parse(backup.libraryFingerprint);
            if (stored && hangsOnCues(*stored)) {
                return true;
            }
        }
    }
    for (const StickBackupAdviceInput::PeerStick &peer : input.peers) {
        if (peer.fingerprint && hangsOnCues(*peer.fingerprint)) {
            return true;
        }
    }
    return false;
}

}  // namespace

BackupAdvisorController::BackupAdvisorController(QObject *parent)
    : QObject(parent),
      m_readFingerprint([](const QString &rekordboxPath, const QString &enginePath, FingerprintPass pass,
                           application::CancellationToken cancel) {
          return readLibraryFingerprint(rekordboxPath, enginePath, pass, std::move(cancel));
      })
{
    // A step a write to the stick stopped (#639).
    BackgroundReads::instance().onReadAgain(this, [this](const std::string &stickRoot) {
        QMetaObject::invokeMethod(
            this,
            [this, stickRoot]() {
                const QList<Request> known = m_known.values();
                for (const Request &request : known) {
                    if (application::samePath(request.mountPoint.toStdString(), stickRoot)) {
                        assess(request.stickLabel, request.mountPoint, request.rekordboxPath, request.enginePath);
                    }
                }
            },
            Qt::QueuedConnection);
    });
}

// m_step cancels the running step and gives it a bounded moment to stop
// (docs/async-requests.md): a step stuck where no token reaches it (a
// hardware query, a backup folder on a slow disk) no longer holds the
// window up.
BackupAdvisorController::~BackupAdvisorController()
{
    BackgroundReads::instance().forget(this);
}

void BackupAdvisorController::setBackupDirectory(const QString &directory)
{
    if (m_backupDirectory == directory) {
        return;
    }
    m_backupDirectory = directory;
    emit backupDirectoryChanged();
    reassessAll();
}

QStringList BackupAdvisorController::pending() const
{
    QStringList mountPoints;
    if (!m_running.isEmpty() && m_runningStep == Step::Facts) {
        mountPoints << m_running;
    }
    for (const Request &queued : m_queue) {
        if (queued.step == Step::Facts && !mountPoints.contains(queued.mountPoint)) {
            mountPoints << queued.mountPoint;
        }
    }
    return mountPoints;
}

void BackupAdvisorController::enqueue(const Request &request)
{
    // Every stick's first step before any stick's second: the first is
    // what the stick list shows a verdict from, and the second only waits
    // for a cue pass the catalog cache is running anyway.
    if (request.step == Step::Cues) {
        m_queue.push_back(request);
        return;
    }
    const auto firstCues = std::find_if(m_queue.begin(), m_queue.end(),
                                        [](const Request &queued) { return queued.step == Step::Cues; });
    m_queue.insert(firstCues, request);
}

void BackupAdvisorController::assess(const QString &stickLabel, const QString &mountPoint, const QString &rekordboxPath,
                                     const QString &enginePath)
{
    if (mountPoint.isEmpty()) {
        return;
    }
    const Request request{Step::Facts, stickLabel, mountPoint, rekordboxPath, enginePath};
    m_known[mountPoint] = request;
    for (auto queued = m_queue.begin(); queued != m_queue.end(); ++queued) {
        if (queued->mountPoint != mountPoint) {
            continue;
        }
        if (queued->step == Step::Facts) {
            *queued = request;
            return;
        }
        // A second step still waiting: the first step queued now reads
        // everything again and queues its own second step if it needs one.
        m_queue.erase(queued);
        break;
    }
    enqueue(request);
    if (!m_running.isEmpty()) {
        // Queued behind the running pass: startNext() below does nothing
        // yet, so this is the only word that the stick is now waiting.
        emit pendingChanged();
    }
    startNext();
}

void BackupAdvisorController::reassessAll()
{
    for (const Request &request : m_known) {
        assess(request.stickLabel, request.mountPoint, request.rekordboxPath, request.enginePath);
    }
}

void BackupAdvisorController::forget(const QString &mountPoint)
{
    m_known.remove(mountPoint);
    // Every step still queued for a stick that is gone, the first as well
    // as the second: a queued first step would read nothing that is there
    // and put the stick back into the advice.
    const auto dropped = std::erase_if(m_queue, [&mountPoint](const Request &queued) {
        return queued.mountPoint == mountPoint;
    });
    if (dropped > 0) {
        emit pendingChanged();
        if (!busy()) {
            emit busyChanged();
        }
    }
    // And the one running for it ends here, not when its read notices:
    // a step stuck on the pulled device, or on a slow backup folder, kept
    // this stick pending, and every stick queued behind it, until its I/O
    // gave up. Its token is cancelled too, and its answer is dropped.
    if (m_running == mountPoint) {
        m_step.cancel();
    }
    const bool hadFacts = m_facts.remove(mountPoint) > 0;
    const bool hadAdvice = m_advice.remove(mountPoint) > 0;
    if (hadFacts || hadAdvice) {
        // The others may have been cloning from or updating from it.
        recomputeAdvice();
    }
}

void BackupAdvisorController::startNext()
{
    if (!m_running.isEmpty() || m_queue.empty()) {
        return;
    }
    const Request request = m_queue.front();
    m_queue.erase(m_queue.begin());
    m_running = request.mountPoint;
    m_runningStep = request.step;
    // One the write stopped ends as failed, not as a stick without a
    // fingerprint: it is asked for again.
    const FingerprintReader readFingerprint =
        [read = m_readFingerprint, root = request.mountPoint.toStdString(), owner = this](
            const QString &rekordboxPath, const QString &enginePath, FingerprintPass pass,
            application::CancellationToken cancel) {
            const BackgroundReads::Read noPageAsked(root, cancel, owner);
            auto fingerprint = read(rekordboxPath, enginePath, pass, cancel);
            cancel.throwIfCancelled();
            return fingerprint;
        };
    if (request.step == Step::Cues) {
        // The catalog cache's prefetch, started by the first step, is
        // reading the cues already: this waits for that pass rather than
        // starting another, and returns at once if it is done. The wait
        // ends early when forget() cancels it.
        m_step.start(stepKey(request), request.mountPoint, [request, readFingerprint](application::CancellationToken cancel) {
            auto result = std::make_shared<Result>();
            result->mountPoint = request.mountPoint;
            result->request = request;
            result->facts.fingerprint =
                readFingerprint(request.rekordboxPath, request.enginePath, FingerprintPass::Cues, cancel);
            return result;
        }, stepEnding());
        emit busyChanged();
        emit pendingChanged();
        return;
    }
    const fs::path directory = pathFromQString(m_backupDirectory);
    m_step.start(stepKey(request), request.mountPoint,
                 [request, directory, readFingerprint](application::CancellationToken cancel) {
        namespace stick_backup = infrastructure::stick_backup;
        auto result = std::make_shared<Result>();
        result->mountPoint = request.mountPoint;
        result->request = request;
        StickFacts &facts = result->facts;

        facts.hasLibrary = !request.rekordboxPath.isEmpty() || !request.enginePath.isEmpty();
        facts.stickLabel = request.stickLabel.toStdString();
        const infrastructure::system::StickHardwareInfo hardware =
            infrastructure::system::readStickHardwareInfo(request.mountPoint.toStdString(), facts.stickLabel);
        facts.stickIdentifier = hardware.stickIdentifier;
        facts.legacyStickIdentifier = hardware.legacyStickIdentifier;
        facts.freeBytes = hardware.freeBytes;
        facts.usedBytes = hardware.totalBytes > hardware.freeBytes ? hardware.totalBytes - hardware.freeBytes : 0;
        const fs::path root = pathFromQString(request.mountPoint);
        if (facts.hasLibrary) {
            // The catalogs alone: the advice goes out on these, and the
            // cue pass the second step waits for runs in the cache's own
            // background worker meanwhile, then the file sizes the other
            // pages want.
            facts.fingerprint =
                readFingerprint(request.rekordboxPath, request.enginePath, FingerprintPass::Tracks, cancel);
            for (const auto &[format, path] :
                 {std::pair{"rekordbox", request.rekordboxPath}, std::pair{"engine", request.enginePath}}) {
                if (!path.isEmpty()) {
                    LibraryCatalogCache::instance().prefetch(format, path.toStdString());
                }
            }
            facts.catalogModifiedAtUnix = stick_backup::libraryChangedAt(root, QDateTime::currentSecsSinceEpoch());
        }
        if (!directory.empty()) {
            result->backups = application::RestoreStickBackup::describeAll(directory);
        }
        // The exact "changed since" test: the same databases the backups
        // captured, fingerprinted as they are on the stick right now --
        // plus the stick's own Engine database, so two sticks can be
        // compared with each other even when no backup captured either.
        std::set<std::string> databasePaths;
        for (const StickBackupDescription &backup : result->backups) {
            for (const auto &[path, hex] : backup.databaseFingerprints) {
                databasePaths.insert(path);
            }
        }
        if (facts.hasLibrary) {
            databasePaths.insert(stick_backup::archiveNameOf(infrastructure::engine::engineMainDatabasePath(fs::path())));
        }
        for (const std::string &path : databasePaths) {
            if (const auto fingerprint = stick_backup::fingerprintDbSet(root / pathFromUtf8(path))) {
                facts.databaseFingerprints[path] = fingerprint->toHex();
            }
        }
        return result;
    }, stepEnding());
    // After the step has started: announced before it, a reader
    // asking busy() on the signal was told "not running" and never heard
    // otherwise until the pass had finished.
    emit busyChanged();
    emit pendingChanged();
}

QString BackupAdvisorController::stepKey(const Request &request)
{
    return request.mountPoint + (request.step == Step::Facts ? QStringLiteral("\nfacts") : QStringLiteral("\ncues"));
}

AsyncRequest<std::shared_ptr<BackupAdvisorController::Result>>::Ending BackupAdvisorController::stepEnding()
{
    // Every step ends and lets the next one start, whatever its read did:
    // a failed step, a cancelled one and one whose stick was pulled all
    // leave the advice as it was.
    return {
        [this](std::shared_ptr<Result> &&result) { onFinished(result); },
        [this](const QString &) { onFinished(nullptr); },
        [this]() { onFinished(nullptr); },
    };
}

void BackupAdvisorController::onFinished(std::shared_ptr<Result> result)
{
    // No error surface here on purpose: the advisor is background
    // colour on the stick list, so a stick that could not be read this
    // pass just keeps whatever advice it had (or none) rather than
    // interrupting anything.
    //
    // A second step whose read failed leaves the first step's advice up,
    // marked pending, until the next assessment of that stick: only a
    // whole fingerprint, cues included, replaces the first step's.
    //
    // A step forget() cancelled is discarded whole, whatever it read: its
    // stick is gone (or, assessed again since, has a newer step queued),
    // and facts stored now would bring it back into the advice and offer
    // it to the others as a peer.
    // (A cancelled step arrives here with no result: see stepEnding().)
    if (result && !m_known.contains(result->mountPoint)) {
        result.reset();
    }
    if (result && result->request.step == Step::Facts) {
        m_facts[result->mountPoint] = result->facts;
        m_backups = result->backups;
        const bool factsQueued = std::any_of(m_queue.begin(), m_queue.end(), [&result](const Request &queued) {
            return queued.mountPoint == result->mountPoint && queued.step == Step::Facts;
        });
        // Queued before m_running is cleared below, so busy never reads
        // false between the two steps.
        if (result->facts.fingerprint && !result->facts.fingerprint->cuesKnown && !factsQueued) {
            Request cues = result->request;
            cues.step = Step::Cues;
            enqueue(cues);
        }
        recomputeAdvice();
    } else if (result) {
        // Only onto facts that are still there: forget() between the two
        // steps means the stick is gone.
        const auto facts = m_facts.find(result->mountPoint);
        if (facts != m_facts.end()) {
            facts->fingerprint = fingerprintAfterCuesPass(facts->fingerprint, result->facts.fingerprint);
            recomputeAdvice();
        }
    }
    m_running.clear();
    // Only when nothing else starts: startNext() says it for the next pass,
    // and the stick just read leaves the list either way.
    if (m_queue.empty()) {
        emit busyChanged();
        emit pendingChanged();
    }
    startNext();
}

QVariantMap BackupAdvisorController::sourceToVariant(const StickBackupAdvice::SourceRef &source) const
{
    QVariantMap map;
    map["kind"] = QString::fromUtf8(std::string(application::toString(source.kind)).c_str());
    map["label"] = QString::fromStdString(source.label);
    map["mountPoint"] = qtPathFromUtf8(source.mountPoint);
    map["backupPath"] = pathToQString(source.backupPath);
    map["modifiedAt"] = isoTime(source.modifiedAtUnix);
    map["enoughSpace"] = source.enoughSpace;
    map["usedBytes"] = static_cast<qulonglong>(source.usedBytes);
    map["detail"] = QString::fromStdString(source.detail);
    QString rekordboxPath;
    QString enginePath;
    if (source.kind == StickBackupAdvice::SourceRef::Kind::Stick) {
        const auto known = m_known.find(qtPathFromUtf8(source.mountPoint));
        if (known != m_known.end()) {
            rekordboxPath = known->rekordboxPath;
            enginePath = known->enginePath;
        }
    }
    map["rekordboxPath"] = rekordboxPath;
    map["enginePath"] = enginePath;
    return map;
}

void BackupAdvisorController::recomputeAdvice()
{
    QVariantMap advice;
    for (auto it = m_facts.constBegin(); it != m_facts.constEnd(); ++it) {
        const StickFacts &facts = it.value();
        StickBackupAdviceInput input;
        input.hasLibrary = facts.hasLibrary;
        input.stickIdentifier = facts.stickIdentifier;
        input.legacyStickIdentifier = facts.legacyStickIdentifier;
        input.stickLabel = facts.stickLabel;
        input.liveFingerprint = facts.fingerprint;
        input.liveDatabaseFingerprints = facts.databaseFingerprints;
        input.catalogModifiedAtUnix = facts.catalogModifiedAtUnix;
        input.usedBytes = facts.usedBytes;
        input.freeBytes = facts.freeBytes;
        input.backups = m_backups;
        for (auto other = m_facts.constBegin(); other != m_facts.constEnd(); ++other) {
            if (other == it || !other.value().hasLibrary) {
                continue;
            }
            // A stick backup being browsed is a catalogs-only cache with
            // the newest mtime in the room. Offered as a clone source it
            // would resolve, by label, to the very archive it came from --
            // and BackupStick would rewrite that archive from the cache.
            // BackupStick refuses too; this keeps the offer from ever
            // appearing on an empty stick's card.
            if (infrastructure::local::isBrowsedBackupRoot(pathFromQString(other.key()))) {
                continue;
            }
            StickBackupAdviceInput::PeerStick peer;
            peer.mountPoint = other.key().toStdString();
            peer.label = other.value().stickLabel;
            peer.stickIdentifier = other.value().stickIdentifier;
            peer.fingerprint = other.value().fingerprint;
            peer.databaseFingerprints = other.value().databaseFingerprints;
            peer.catalogModifiedAtUnix = other.value().catalogModifiedAtUnix;
            peer.usedBytes = other.value().usedBytes;
            input.peers.push_back(std::move(peer));
        }

        const StickBackupAdvice result = application::adviseStickBackup(input);
        QVariantMap map;
        map["state"] = QString::fromUtf8(std::string(application::toString(result.state)).c_str());
        map["matchedBy"] = QString::fromUtf8(std::string(application::toString(result.matchedBy)).c_str());
        map["backupPath"] = pathToQString(result.backupPath);
        map["backupLabel"] = QString::fromStdString(result.backupLabel);
        map["backupCreatedAt"] = isoTime(result.backupCreatedAtUnix);
        map["trackOverlap"] = result.trackOverlap;
        map["cueOverlap"] = result.cueOverlap;
        map["detail"] = QString::fromStdString(result.detail);
        map["cloneSource"] = sourceToVariant(result.cloneSource);
        QVariantList cloneSources;
        for (const auto &source : result.cloneSources) {
            cloneSources << sourceToVariant(source);
        }
        map["cloneSources"] = cloneSources;
        map["updateSource"] = sourceToVariant(result.updateSource);
        map["diverged"] = result.diverged;
        map["cuesPending"] = cuesPendingFor(input, result);
        advice[it.key()] = map;
    }
    m_advice = std::move(advice);
    emit adviceChanged();
}

}  // namespace seabass::gui
