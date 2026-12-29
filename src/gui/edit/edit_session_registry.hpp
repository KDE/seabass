// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QJSEngine>
#include <QObject>
#include <QPointer>
#include <QQmlEngine>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariantMap>

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "application/ports/library_edit_lock_store.hpp"
#include "application/stick_identity.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/stick_read_marks.hpp"

namespace seabass::gui
{

class MediaController;

// Process-wide owner of every LibraryEditSession, keyed by library id,
// and the one place that talks to the edit-lock store. QML reaches it as
// the EditSessionRegistry singleton; controllers via instance().
//
// Also the source of truth for the process guard (anyEditing/anyWriting)
// and for the "Read Only" state of other instances' libraries
// (lockedByOther, refreshed by refreshLocks()).
class EditSessionRegistry : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(bool anyEditing READ anyEditing NOTIFY stateChanged)
    Q_PROPERTY(bool anyWriting READ anyWriting NOTIFY stateChanged)
    Q_PROPERTY(bool anyDirty READ anyDirty NOTIFY stateChanged)
    Q_PROPERTY(QStringList lockedByOther READ lockedByOther NOTIFY locksChanged)
    Q_PROPERTY(QObject *mediaController READ mediaController WRITE setMediaController NOTIFY mediaControllerChanged)
    Q_PROPERTY(seabass::gui::LibraryEditSession *stickRemovedSession READ stickRemovedSession NOTIFY
                   stickRemovedSessionChanged)
    // Set by the window while it is saving in order to quit: the page's
    // own summary dialog stays quiet and the window shows one instead.
    // A stick whose libraries something else wrote since Seabass read them:
    // a player it was in, or rekordbox (#627). {libraryId, label, what,
    // pending}: what changed in words, and how many staged changes were
    // made for the library as it was. Empty when there is none.
    Q_PROPERTY(QVariantMap changedStick READ changedStick NOTIFY changedStickChanged)
    Q_PROPERTY(bool stickAwayExpected READ stickAwayExpected WRITE setStickAwayExpected NOTIFY stickAwayExpectedChanged)
    Q_PROPERTY(bool quitAfterSave READ quitAfterSave WRITE setQuitAfterSave NOTIFY quitAfterSaveChanged)

public:
    static EditSessionRegistry *instance();
    static EditSessionRegistry *create(QQmlEngine *, QJSEngine *);

    // Test seam: a registry over its own lock directory.
    explicit EditSessionRegistry(std::unique_ptr<application::LibraryEditLockStore> store, QObject *parent = nullptr);
    ~EditSessionRegistry() override;

    bool anyEditing() const;
    bool anyWriting() const;
    bool anyDirty() const;
    // Why the stick with that library id must not be ejected now: a save, a
    // backup, a restore or another write has it. Empty when nothing has.
    QString ejectRefusal(const QString &libraryId, const QString &label) const;
    // Every session with changes not saved: {libraryId, stickLabel}, for
    // the window to name after Save on quit.
    Q_INVOKABLE QVariantList dirtySessions() const;
    QStringList lockedByOther() const { return m_lockedByOther; }
    QObject *mediaController() const;
    void setMediaController(QObject *controller);
    LibraryEditSession *stickRemovedSession() const { return m_stickRemovedSession; }
    QVariantMap changedStick() const;
    // The pages of changedStick() close: its staged changes are dropped,
    // and whatever opens next reads the stick again.
    Q_INVOKABLE void dropChangedStick();
    // They stay for now. Save asks again, and writes nothing.
    Q_INVOKABLE void keepChangedStick();
    // The page in front takes its stick away on purpose, for Check and
    // Repair: changedStick() says "repaired" for what differs after that,
    // and only after that. Set by the window.
    bool stickAwayExpected() const { return m_stickAwayExpected; }
    void setStickAwayExpected(bool value);
    // "the rekordbox library and the cue points of 3 tracks have changed
    // on the stick since Seabass read it"
    static QString describe(const StickChange &change);
    bool quitAfterSave() const { return m_quitAfterSave; }
    void setQuitAfterSave(bool value);

    // A page opens its session for its lifetime (refcounted); no lock is
    // taken here -- that happens at the first staged change.
    Q_INVOKABLE seabass::gui::LibraryEditSession *openSession(const QString &libraryId, const QString &stickLabel,
                                                              const QString &rekordboxPath = QString(),
                                                              const QString &enginePath = QString());
    Q_INVOKABLE void closeSession(const QString &libraryId);
    // Lookup without a ref (controllers). Creates an idle session if none
    // exists, so a lazily-editing page (Browse's Add Cue) works too.
    // None for the library on a stick that is where an open page's own was
    // (anotherStickAt()): a controller asks by its page's path, and would
    // stage that page's edits for the wrong stick (#626). Who asks is not
    // known here, so it is so for everyone until those pages are closed.
    Q_INVOKABLE seabass::gui::LibraryEditSession *sessionFor(const QString &libraryId,
                                                             const QString &stickLabel = QString());
    Q_INVOKABLE bool hasSession(const QString &libraryId) const;

    // The library id for any catalog path (PIONEER / Engine Library
    // folder) or stick root, via MediaController's identities -- also for
    // a stick that has since been pulled.
    Q_INVOKABLE QString libraryIdForPath(const QString &anyLibraryPath);
    Q_INVOKABLE QString mountPointForPath(const QString &anyLibraryPath) const;

    // All that is known of the stick at `stickRoot`, from the list; empty
    // for one that is not on it.
    application::StickIdentity stickIdentityAt(const QString &stickRoot) const;
    // The same asked of the system now, not of the list, which hears of a
    // stick going in or out a moment later. Only this stick is asked, and it
    // blocks while that one does not answer: for a thread that may be left
    // behind (application::lookWithin()), and safe there.
    static application::StickIdentity freshStickIdentityAt(const QString &stickRoot);
    // The sticks the pages open in the window read (#626), the pages under
    // the one in front too: `pages` lists {page, path, label}, one for each
    // library a page names. What stick is at a page's place is noted the
    // first time the page is listed there, and kept while the page is open:
    // its rows are that stick's, whatever is plugged in there later.
    Q_INVOKABLE void setOpenPages(const QVariantList &pages);
    // Seabass formatted the drive that was `was`: it has a new number now,
    // and is no other stick for the pages that name it, which go on (#626).
    void driveFormatted(const application::StickIdentity &was);
    // Whether an open page at this library's place was opened for another
    // stick than the one there now. False where the two cannot be told
    // apart: a stick without any number is a known limit.
    Q_INVOKABLE bool anotherStickAt(const QString &anyLibraryPath) const;
    // The first open page's stick that has another in its place now:
    // {label}, as it was when the page opened. Empty when there is none.
    Q_INVOKABLE QVariantMap swappedStick() const;
    using StickIdentityProbe = std::function<application::StickIdentity(const QString &stickRoot)>;
    // Tests: stands in for the stick at a path, which in a test is a
    // folder on the developer's disk. Empty restores the real one.
    static void setStickIdentityProbeForTesting(StickIdentityProbe probe);

    Q_INVOKABLE bool isLockedByOther(const QString &libraryId);
    Q_INVOKABLE QVariantMap lockHolder(const QString &libraryId);
    // "Remove Lock": drops whoever's cookie, then refreshes.
    Q_INVOKABLE void removeLock(const QString &libraryId);

    // Direct write operations (full stick backup/restore/clone, format,
    // ...) take the same cookie for their duration so other instances see
    // the library as busy; false with the holder in lockHolder() when
    // another instance is editing it.
    // Also false, with directWriteRefused(), for a stick backup being
    // browsed: every direct writer -- backup, clone, restore, format,
    // Engine Library creation, pending-file deletion -- passes through
    // here, so this is the one place the read-only rule holds for all of
    // them, whichever page's button led here.
    //
    // Why a direct write was refused. Produced once, here, so no caller
    // has to re-derive it -- and so the "is there anything to show the
    // user" decision is made in one place rather than seven.
    struct Refusal
    {
        enum class Kind { Locked, ReadOnly };
        Kind kind = Kind::Locked;
        QVariantMap holder;  // Locked only, and may still be empty -- see below

        // True only when there is a holder to name. A lock attempt can
        // fail with nobody to report: an unparseable cookie, a lock
        // directory that cannot be written, or the holder releasing
        // between the attempt and the probe. A "locked by another
        // instance" dialog with a blank Held-by line and a Remove Lock
        // button for a lock nobody holds is worse than saying nothing,
        // which is what these paths did before.
        bool showsLockedDialog() const { return kind == Kind::Locked && !holder.isEmpty(); }
        // ReadOnly refusals have already shown their own dialog, from
        // reportReadOnlyRefusal() -- callers show nothing more.
        bool isReadOnly() const { return kind == Kind::ReadOnly; }
    };

    // Takes the direct-write hold, or says why not; nullopt means the
    // write may proceed.
    std::optional<Refusal> enterDirectWrite(const QString &libraryId, const QString &stickLabel);
    Q_INVOKABLE bool tryEnterDirectWrite(const QString &libraryId, const QString &stickLabel);
    // Whether the listed library with this id is a stick backup being
    // browsed -- read-only. Explicit, so a caller refused by
    // tryEnterDirectWrite() can tell this apart from a held lock
    // instead of inferring it from an empty holder.
    Q_INVOKABLE bool isReadOnlyLibrary(const QString &libraryId) const;
    // Emits directWriteRefused() for a read-only library. Used by
    // LibraryEditSession::stage() as well as tryEnterDirectWrite(), so
    // one dialog (Main.qml) shows every such refusal.
    void reportReadOnlyRefusal(const QString &libraryId, const QString &label);
    Q_INVOKABLE void leaveDirectWrite(const QString &libraryId);

    Q_INVOKABLE void refreshLocks();
    Q_INVOKABLE void saveAll();
    Q_INVOKABLE void discardAll();
    Q_INVOKABLE void acknowledgeStickReturned();

    // Session plumbing.
    application::LibraryEditLockStore &lockStore() { return *m_store; }
    const std::string &instanceId() const { return m_instanceId; }
    application::LibraryEditLock lockTemplate(const QString &libraryId, const QString &stickLabel,
                                              const QString &mountPoint) const;
    void sessionStateChanged();
    void reportChangedStick(const QString &libraryId, const QString &stickRoot, const StickChange &change,
                            bool repaired = false);
    // A save wrote to the stick: a comparison still running is not to
    // take that for somebody else's.
    void stickSavedTo(const QString &libraryId);
    // What was read from a stick that is out now; empty for any other.
    std::shared_ptr<const ReadMarks> marksAway(const QString &libraryId) const;
    static QVariantMap holderToVariant(const std::optional<application::LibraryEditLock> &holder);

signals:
    void stateChanged();
    void locksChanged();
    void sessionsChanged();
    void mediaControllerChanged();
    void stickRemovedSessionChanged();
    void changedStickChanged();
    void stickAwayExpectedChanged();
    void quitAfterSaveChanged();
    // Forwarded from every session, for the window's quit flow.
    void saveFinished(const QString &libraryId, const QVariantMap &summary);
    // tryEnterDirectWrite() refused a browsed backup. Main.qml shows it.
    void directWriteRefused(const QString &libraryId, const QString &reason);

private:
    EditSessionRegistry();
    LibraryEditSession *findSession(const QString &libraryId) const;
    LibraryEditSession *ensureSession(const QString &libraryId, const QString &stickLabel);
    // Drops a session nothing needs any more.
    void dropIfIdle(LibraryEditSession *session);
    // The same for one no page has open, when an exact copy of its stick is
    // there now: the copy gets a session of its own (#626).
    void dropIfOfACopy(const QString &libraryId);
    void onStickRemoved(const QString &libraryId, const QString &label);
    void onStickReturned(const QString &libraryId, const QString &identityStrength);
    void onStickGone(const QString &stickRoot);
    void compareReturnedStick(const QString &libraryId);

    std::unique_ptr<application::LibraryEditLockStore> m_store;
    std::string m_instanceId;
    std::string m_hostName;
    std::map<QString, LibraryEditSession *> m_sessions;
    std::map<QString, int> m_directWrites;  // libraryId -> nesting count
    QStringList m_lockedByOther;
    QPointer<MediaController> m_mediaController;
    QPointer<LibraryEditSession> m_stickRemovedSession;
    // See setOpenPages().
    struct PageStick
    {
        QPointer<QObject> page;
        QString root;
        QString label;
        application::StickIdentity stick;
        bool formatted = false;  // by Seabass, since: it has another number now
    };
    bool swapped(const PageStick &opened) const;
    std::vector<PageStick> m_pageSticks;
    // What was read from the sticks that are out, by library id, and which
    // comparison of a returned one counts: a later pull or save ends it.
    struct Away
    {
        std::shared_ptr<const ReadMarks> marks;
        bool repaired = false;
    };
    std::map<QString, Away> m_away;
    bool m_stickAwayExpected = false;
    // The pages that show the stick, for StickReadMarks; without any, and
    // without a session, what was read from it is forgotten.
    void notePages(const std::string &stickRoot);
    std::map<QString, int> m_comparison;
    struct ChangedStick
    {
        QString libraryId;
        QString stickRoot;
        StickChange change;
        bool repaired = false;
    };
    std::vector<ChangedStick> m_changedSticks;
    QTimer m_heartbeat;
    bool m_quitAfterSave = false;
};

}  // namespace seabass::gui
