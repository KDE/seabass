// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QObject>
#include <QQmlEngine>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

#include <string>
#include <vector>

#include "domain/beat_grid.hpp"
#include "domain/waveform.hpp"
#include "gui/async_request.hpp"

namespace seabass::gui
{

// The original analysis Analyse again (or Beat Grids & Waveforms, for the
// player's) kept of a track, read back from what is kept for a view of it
// beside the analysis the library holds now: the zoomed waveform's
// "Original" side. Read from the kept bytes alone, in memory, through the
// readers the library's own analysis goes through (rekordbox's .DAT,
// .EXT and .2EX as an AnlzByteSource; Engine's beatData and trackData
// through libdjinterop's decoders), so the original is drawn exactly as
// it was drawn before Analyse again replaced it. Nothing is written, and
// the kept bytes never go near the stick's library.
struct KeptOriginalView
{
    // There is an original kept for the track, of this audio file as it is.
    bool available = false;
    // Why an original that is kept is not shown (it cannot be read, is of
    // the file before it changed, of another row or library, or of
    // another analysis file than the row names), in words for a disabled
    // entry; empty where nothing is kept or it is shown.
    std::string why;
    // For an original shown, what is to be said of its way back, as the
    // rest of its entry ("Original (Engine), <note>"): "cannot go back:"
    // and the reason Restore Engine's Analysis would leave the row
    // (keptEngineRestoreRefusal()), "not known whether it can go back"
    // where that cannot be read, or "not put back by Restore original
    // analysis" for an Engine original no rekordbox record names (Copy
    // Beat Grids' or Analyse again's on a track with nothing of
    // rekordbox's kept). Empty where it goes back with the track's restore.
    // A moment's view: the restore asks again.
    std::string note;
    // "rekordbox" or "engine": whose original it is.
    std::string library;
    // The analysis in the library now is one Seabass wrote, by the rule the
    // restore goes by (rekordbox's: its .DAT's grid is one of the record's
    // seabassGrids or one the stick records as Seabass's,
    // SeabassGridsOnStick). False where that cannot be known (always
    // for Engine): the view then calls it what the library has now.
    bool nowIsSeabass = false;
    // rekordbox's scrolling waveform as it was (PWV7, else PWV3); empty
    // for Engine, whose zoomed waveform is made from the audio file, the
    // same before and after.
    domain::DetailWaveform detail;
    // The grid as it was, on the library's own timeline.
    std::vector<domain::Beat> beats;
    bool beatRateRecorded = true;
};

// The kept original of the track the row `sourceId` of the library at
// `libraryPath` ("rekordbox": its PIONEER folder, "engine": its Engine
// Library folder) is, for its audio file `filePath` (absolute, UTF-8).
// Not available where nothing is kept, what is kept cannot be read, is of
// another file (rekordbox's: another size), of another row (Engine's: the
// id, Track.path and library the restore's writer checks), or holds no
// analysis file the row names (rekordbox's: the set of the row's own
// analysis file is the one shown); `why` says which. Only "rekordbox" and
// "engine": a OneLibrary row plays with no analysis read (the player reads
// rekordbox's and Engine's only), so there is nothing to set it beside. Reads the
// stick: not for the GUI thread. Nothing throws.
KeptOriginalView readKeptOriginalView(const std::string &format, const std::string &libraryPath,
                                      const std::string &sourceId, const std::string &filePath);

// For QML: the zoomed waveform's original side of one track, read off the
// GUI thread. request() starts a read (a new track supersedes the one
// before), release() drops it. Until an answer, and where there is none,
// `available` is false and the popup offers no such side.
class OriginalAnalysisView : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(bool available READ available NOTIFY changed)
    // "rekordbox" or "engine".
    Q_PROPERTY(QString library READ library NOTIFY changed)
    Q_PROPERTY(bool nowIsSeabass READ nowIsSeabass NOTIFY changed)
    // KeptOriginalView::why.
    Q_PROPERTY(QString why READ why NOTIFY changed)
    // KeptOriginalView::note.
    Q_PROPERTY(QString note READ note NOTIFY changed)
    // {columns (three bytes a column, as PlaybackController::detailWaveform
    // hands them), msPerColumn, look}; columns empty for Engine.
    Q_PROPERTY(QVariantMap detail READ detail NOTIFY changed)

public:
    explicit OriginalAnalysisView(QObject *parent = nullptr);

    bool available() const { return m_view.available; }
    QString library() const { return QString::fromStdString(m_view.library); }
    bool nowIsSeabass() const { return m_view.nowIsSeabass; }
    QString why() const { return QString::fromStdString(m_view.why); }
    QString note() const { return QString::fromStdString(m_view.note); }
    QVariantMap detail() const { return m_detail; }

    Q_INVOKABLE void request(const QString &format, const QString &libraryPath, const QString &sourceId,
                             const QString &filePath);
    Q_INVOKABLE void release();
    // The original grid's beats a waveform `widthPx` wide showing
    // `durationMs` draws (beatTicksForDisplay(), as every grid is laid
    // out), moved by `shiftMs` onto the timeline the player plays on, as
    // the player moves the library's grid now (detailWaveform.startMs).
    Q_INVOKABLE QVariantList beatTicksAt(double durationMs, double widthPx, double shiftMs) const;

signals:
    void changed();

private:
    void take(KeptOriginalView view);

    KeptOriginalView m_view;
    QVariantMap m_detail;
    QString m_key;
    AsyncRequest<KeptOriginalView> m_request{this, nullptr};
};

}  // namespace seabass::gui
