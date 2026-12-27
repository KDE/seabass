// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QObject>
#include <QPointer>
#include <QQmlEngine>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <array>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>

#include "gui/async_request.hpp"
#include "gui/edit/changes/cue_pad_change.hpp"
#include "gui/edit/changes/track_field_edit_change.hpp"

namespace seabass::gui
{

class LibraryEditSession;
class PlaybackController;

// The eight hot cue pads of one track (#102): what each library of the stick
// has on them, and what the user changed and has not saved.
//
// Every edit is staged into the stick's edit session as a CuePadChange, one
// per pad: an edit of a pad that has one already is merged with it
// (mergePadEdits()), and goes when the pad is then as the stick has it. The
// session holds the edits and nothing here does, so discarding them, taking
// one back, a failed save or a track shown again all come out right by
// themselves.
//
// The stick is read off the GUI thread, and the pads of a track shown before
// are never taken for this one's. A cue list that does not read shows no pad
// as free: nothing is known then, and nothing can be changed. Read again after
// every save of the stick's session, Undo Last Save too.
//
// Edits are Browse Library's: openStick() is called by that page alone, with
// the stick it shows, and everywhere else the pads are for looking at.
class CuePadController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    // The app's PlaybackController. It says where in the track a press is,
    // and shows the pads not saved over the cues of the track it has loaded.
    // Not needed for `pads`. An object of another type is as none.
    Q_PROPERTY(QObject *player READ player WRITE setPlayer NOTIFY playerChanged)

    // "none" (no track), "refused" (its pads cannot be edited here, nothing
    // was read), "reading", "failed" or "ready".
    Q_PROPERTY(QString state READ state NOTIFY padsChanged)
    // Why no pad can be edited now, and what to do; empty when they can.
    Q_PROPERTY(QString statusText READ statusText NOTIFY padsChanged)
    Q_PROPERTY(bool canEdit READ canEdit NOTIFY padsChanged)
    // readAgain() may help.
    Q_PROPERTY(bool canReadAgain READ canReadAgain NOTIFY padsChanged)
    // Pads 1 to 8, each:
    //   pad            1 to 8
    //   state          "free", "taken", "elsewhere" (only in another library
    //                  than the track is shown from), "loop", "cleared" (not
    //                  saved yet) or "unknown"
    //   name, color    of the cue shown; color empty where the library has none
    //   defaultColor   Engine's own for the pad
    //   ownColor       color is that one, as a cue nobody chose one for gets it
    //   positionMs     on the timeline cues are held on; -1 without a cue
    //   unsaved        an edit of it is staged
    //   change         that edit in words
    //   libraries      a line for each library on the stick: "DeviceLibrary:
    //                  1:02.500", "Engine DJ: no cue", "Not in OneLibrary".
    //                  What the stick has, not what is staged. Where the
    //                  names or colours are not the same, each with the cue's
    //                  name, and a last line for colours
    //   differs        they do not all have it, or not at one place:
    //                  setInEveryLibrary() is worth offering
    //   canEdit        and, where it is false, `refusal`: why
    //   leftAlone      why the last save left the edit of it alone, until its
    //                  next edit or another track
    Q_PROPERTY(QVariantList pads READ pads NOTIFY padsChanged)

    // Pads edited and not saved, of every track of the stick, and as the
    // status line says it ("3 unsaved hot cue changes.").
    Q_PROPERTY(int unsavedCount READ unsavedCount NOTIFY padsChanged)
    Q_PROPERTY(QString unsavedText READ unsavedText NOTIFY padsChanged)
    // Goes up whenever the edits not saved change: for a binding on
    // hasUnsaved().
    Q_PROPERTY(int pendingRevision READ pendingRevision NOTIFY padsChanged)

    // Why the last edit asked for was refused. Empty after one that was not.
    Q_PROPERTY(QString message READ message NOTIFY messageChanged)

public:
    explicit CuePadController(QObject *parent = nullptr);
    ~CuePadController() override;

    QObject *player() const;
    void setPlayer(QObject *player);
    QString state() const;
    QString statusText() const { return whyNotNow(); }
    bool canEdit() const { return m_state == State::Ready && whyNotNow().isEmpty(); }
    bool canReadAgain() const { return m_state == State::Failed; }
    QVariantList pads() const;
    int unsavedCount() const { return static_cast<int>(m_staged.size()); }
    QString unsavedText() const;
    int pendingRevision() const { return m_pendingRevision; }
    QString message() const { return m_message; }

    // The stick Browse Library shows; both empty when it shows none.
    Q_INVOKABLE void openStick(const QString &rekordboxPath, const QString &enginePath);
    // The track whose pads are shown, as its page lists it.
    Q_INVOKABLE void showTrack(const QString &format, const QString &libraryPath, const QString &sourceId,
                               const QString &filePath, const QString &title, const QString &streamingSource = QString());
    Q_INVOKABLE void clearTrack() { showTrack({}, {}, {}, {}, {}); }
    Q_INVOKABLE void readAgain();

    // Each stages one edit of pad 1 to 8. False when it is refused: nothing
    // is staged then, and `message` says why.
    //
    // A new cue at a place of the player, over the one the pad has.
    Q_INVOKABLE bool setAt(int pad, double playerMs);
    // The pad's cue to that place, in the libraries that have it.
    Q_INVOKABLE bool moveTo(int pad, double playerMs);
    Q_INVOKABLE bool clear(int pad);
    Q_INVOKABLE bool rename(int pad, const QString &name);
    // "#RRGGBB", or empty for the pad's own.
    Q_INVOKABLE bool recolor(int pad, const QString &color);
    Q_INVOKABLE bool label(int pad, const QString &name, const QString &color);
    // The cue shown on the pad, at its place and with its name and colour, in
    // every library that lists the track.
    Q_INVOKABLE bool setInEveryLibrary(int pad);
    // A pad that holds a hot cue and a loop (#516, `pair` of `pads`): its
    // loop to the pad `loopTo` names, or only one of the two kept.
    Q_INVOKABLE bool moveLoop(int pad);
    Q_INVOKABLE bool keepHotCue(int pad);
    Q_INVOKABLE bool keepLoop(int pad);
    // The edit of the pad that is not saved goes.
    Q_INVOKABLE bool takeBack(int pad) { return takeBackOn(m_file, pad); }
    Q_INVOKABLE void clearMessage() { setMessage({}); }

    // Whether pads of the track are edited and not saved.
    Q_INVOKABLE bool hasUnsaved(const QString &filePath) const;

    // For the track details, which can show another track than `pads` has. The
    // edits of a track not saved, a map for each: `pad`, and `change` in words.
    Q_INVOKABLE QVariantList unsavedOn(const QString &filePath) const;
    // Why the last save left edits of it alone, a sentence for each: see
    // `leftAlone` of `pads`.
    Q_INVOKABLE QStringList leftAloneOn(const QString &filePath) const;
    // The library's cues of a track, on the timeline cues are held on, as they
    // are with its edits saved.
    Q_INVOKABLE QVariantList withUnsaved(const QString &format, const QString &filePath, const QVariantList &cues) const;
    Q_INVOKABLE bool takeBackOn(const QString &filePath, int pad);

    // Test seams. Run by every read of the stick, on its worker thread,
    // before it reads; and what is asked whether a stick is read-only, no
    // value for "cannot tell". Empty for none and for the real one.
    static void setReadGateForTesting(std::function<void(const QString &filePath)> gate);
    using ReadOnlyProbe = std::function<std::optional<bool>(const std::string &stickRoot)>;
    static void setReadOnlyProbeForTesting(ReadOnlyProbe probe);

signals:
    void playerChanged();
    void padsChanged();
    void messageChanged();
    // A save or Undo Last Save ended that may have changed the cues of a
    // track: a list of the stick's tracks is out of date. `files` are those
    // whose pads it wrote or left alone; none when others can have changed
    // too, and the list is to be read whole.
    void padsSaved(const QStringList &files);

private:
    using Change = std::shared_ptr<const CuePadChange>;
    enum class State
    {
        None,
        Refused,
        Reading,
        Failed,
        Ready,
    };
    struct Read
    {
        StickPathIndex index;
        TrackRows rows;
        TrackPads pads;
        // Why the stick itself could not be read, a phrase.
        QString error;
        bool readOnly = false;
    };

    void attachSession();
    // Reads the track shown, or says why it is not.
    void read();
    void take(Read &&read);
    // Why this track's pads can never be edited here; empty when they can.
    QString whyNotHere() const;
    // That, or why they cannot be edited at this moment.
    QString whyNotNow() const;
    QString whyNot(int pad) const;
    // The pad a pair's loop goes to (#516): free in every library, with no
    // edit staged and no loop going there; 0 for none.
    int loopTo(int pad) const;
    // The pad a staged MoveLoop of another pad takes; 0 for none.
    int loopComingFrom(int pad) const;
    // Why the loop of pad `pad` has no pad to go to, and which pads can be
    // freed where: some look free in the bar and are not (#516).
    QString noFreePadText(int pad) const;
    // The edits staged in the session, as it has them now.
    void takeStaged();
    void tellPlayer();
    Change stagedOn(int pad) const { return stagedOn(m_file, pad); }
    Change stagedOn(const QString &file, int pad) const;
    // Those of a file, as PlaybackController::setStagedPads() takes them.
    QVariantList stagedPads(const QString &file) const;
    QVariantMap padMap(int pad) const;
    // The cue shown on a pad with its edit applied, in the library the track
    // is shown from, else in the first that has one.
    struct Shown
    {
        QString state;
        std::optional<domain::CuePoint> cue;
        // As Engine has it, where every pad has a colour.
        bool engines = false;
    };
    Shown shown(int pad) const;
    // Whether its colour is Engine's own for the pad, and nobody chose it.
    bool hasOwnColour(int pad, const Shown &is) const;
    std::optional<double> placeAt(double playerMs, QString &why) const;
    bool stage(const PadEdit &edit);
    bool refuse(const QString &why);
    void setMessage(const QString &message);

    QPointer<PlaybackController> m_player;
    QPointer<LibraryEditSession> m_session;
    QString m_rekordboxPath;
    QString m_enginePath;

    QString m_format;
    QString m_libraryPath;
    QString m_sourceId;
    QString m_file;
    QString m_title;
    QString m_streamingSource;

    State m_state = State::None;
    // Why nothing was read here (whyNotHere()), and why a read failed: whole
    // texts.
    QString m_refusal;
    QString m_failure;
    bool m_readOnly = false;
    // The stick's catalogs, kept for the next track until something may have
    // changed them.
    StickPathIndex m_index;
    TrackRows m_rows;
    // What the stick has. Kept while the same track is read again.
    std::optional<std::array<PadHeld, 8>> m_held;

    // By change id: those of the session, and those just saved, shown until
    // the stick is read again.
    std::map<QString, Change> m_staged;
    std::map<QString, Change> m_saved;
    std::map<QString, QString> m_leftAlone;
    int m_pendingRevision = 0;
    // The files whose edits the save under way took, or left alone.
    QStringList m_savedFiles;
    // A save took edits of the loaded track: they stay over the player's cues
    // until it has read them itself (PlaybackController::rowReadAgain()).
    bool m_playerReads = false;
    QString m_message;

    AsyncRequest<Read> m_request{this, nullptr};
};

}  // namespace seabass::gui
