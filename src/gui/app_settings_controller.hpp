// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QObject>
#include <QQmlEngine>
#include <QSettings>

#include <functional>
#include <memory>

namespace seabass::gui
{

template <typename Result>
class LatestAnswer;

// App-level (not per-stick) preferences, persisted via QSettings under the
// user's standard config location. Main.qml binds Material.theme to
// useSystemTheme; ScanPage and DuplicatesPage bind their Rekordbox/Engine
// mode toggle to preferredFormat, so the last-chosen format carries over
// between those pages and across app restarts.
// lastPlaylistName is the playlist last picked on any page with a playlist
// picker -- Browse Library, Clean Up Duplicates, Clean Up Stray Cues, Sync
// Cue Points, Metadata Backup -- and each of them opens on it, so moving
// from one to the next keeps the scope. "" is all tracks.
class AppSettingsController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(bool useSystemTheme READ useSystemTheme WRITE setUseSystemTheme NOTIFY useSystemThemeChanged)
    Q_PROPERTY(QString preferredFormat READ preferredFormat WRITE setPreferredFormat NOTIFY preferredFormatChanged)
    Q_PROPERTY(bool hideStreamingTracks READ hideStreamingTracks WRITE setHideStreamingTracks NOTIFY
                   hideStreamingTracksChanged)
    Q_PROPERTY(bool showPlayCount READ showPlayCount WRITE setShowPlayCount NOTIFY showPlayCountChanged)
    Q_PROPERTY(bool showMyTags READ showMyTags WRITE setShowMyTags NOTIFY showMyTagsChanged)
    Q_PROPERTY(int trackRowSize READ trackRowSize WRITE setTrackRowSize NOTIFY trackRowSizeChanged)
    Q_PROPERTY(double waveformZoomBars READ waveformZoomBars WRITE setWaveformZoomBars NOTIFY waveformZoomBarsChanged)
    Q_PROPERTY(bool showRemainingTime READ showRemainingTime WRITE setShowRemainingTime NOTIFY
                   showRemainingTimeChanged)
    Q_PROPERTY(bool snapCuesToBeat READ snapCuesToBeat WRITE setSnapCuesToBeat NOTIFY snapCuesToBeatChanged)
    // What the Delete key does with Browse's selected tracks: "ask",
    // "remove" (from the playlist shown) or "delete" (from the stick).
    Q_PROPERTY(QString deleteKeyAction READ deleteKeyAction WRITE setDeleteKeyAction NOTIFY deleteKeyActionChanged)
    Q_PROPERTY(QString keyNotation READ keyNotation WRITE setKeyNotation NOTIFY keyNotationChanged)
    // The matching and cue preferences. They are not read from here by the
    // code that acts on them: each setter pushes the trio into
    // domain::MatchingPolicy, which is what the Qt-free layers read --
    // same shape as seabassHomeDirectory pushing into
    // paths::setLocalRootOverride(). These properties exist so QML can
    // show and change them.
    Q_PROPERTY(int exactMatchSeconds READ exactMatchSeconds WRITE setExactMatchSeconds NOTIFY
                   exactMatchSecondsChanged)
    Q_PROPERTY(int compareAudioSeconds READ compareAudioSeconds WRITE setCompareAudioSeconds NOTIFY
                   compareAudioSecondsChanged)
    Q_PROPERTY(bool ignoreCuesAtStart READ ignoreCuesAtStart WRITE setIgnoreCuesAtStart NOTIFY
                   ignoreCuesAtStartChanged)
    Q_PROPERTY(bool correctMp3CueTiming READ correctMp3CueTiming WRITE setCorrectMp3CueTiming NOTIFY
                   correctMp3CueTimingChanged)
    // The two "Beat grids and waveforms" preferences: the
    // same shape, pushed into application::SyncAnalysisPolicy with the
    // experimental gate, which Sync after Rekordbox Export and Sync Cue
    // Points read when they stage a save and Create Engine Library when it
    // starts. Experimental: no effect while experimental features are off;
    // the stored choices stay.
    Q_PROPERTY(bool copyBeatGridsOnSync READ copyBeatGridsOnSync WRITE setCopyBeatGridsOnSync NOTIFY
                   copyBeatGridsOnSyncChanged)
    Q_PROPERTY(bool copyWaveformsOnSync READ copyWaveformsOnSync WRITE setCopyWaveformsOnSync NOTIFY
                   copyWaveformsOnSyncChanged)
    // The tempo range Seabass's own analysis reads a beat in, one of
    // analysisTempoRanges ("low-high"; gui/analysis_settings.hpp), and
    // its two ends for the page to say. A value that is none of the
    // choices is not taken.
    Q_PROPERTY(QString analysisTempoRange READ analysisTempoRange WRITE setAnalysisTempoRange NOTIFY
                   analysisTempoRangeChanged)
    // Off by default: gui/analysis_settings.hpp.
    Q_PROPERTY(bool analysisPreferWholeBpm READ analysisPreferWholeBpm WRITE setAnalysisPreferWholeBpm NOTIFY
                   analysisPreferWholeBpmChanged)
    Q_PROPERTY(bool analysisStaticGridsOnly READ analysisStaticGridsOnly WRITE setAnalysisStaticGridsOnly NOTIFY
                   analysisStaticGridsOnlyChanged)
    Q_PROPERTY(QStringList analysisTempoRanges READ analysisTempoRanges CONSTANT)
    Q_PROPERTY(int analysisTempoLowBpm READ analysisTempoLowBpm NOTIFY analysisTempoRangeChanged)
    Q_PROPERTY(int analysisTempoHighBpm READ analysisTempoHighBpm NOTIFY analysisTempoRangeChanged)
    // Whether this build can decode audio at all. QML gates the
    // "compare audio" row's explanation on it, so a build that cannot
    // do it says so instead of offering a number that does nothing.
    Q_PROPERTY(bool audioComparisonSupported READ audioComparisonSupported CONSTANT)
    Q_PROPERTY(int exactMatchMaxSeconds READ exactMatchMaxSeconds CONSTANT)
    Q_PROPERTY(int compareAudioMaxSeconds READ compareAudioMaxSeconds CONSTANT)
    Q_PROPERTY(QString stickBackupDirectory READ stickBackupDirectory WRITE setStickBackupDirectory NOTIFY
                   stickBackupDirectoryChanged)
    // Where everything Seabass keeps on this computer lives: stick
    // images, anonymized exports, the local cue store, its own
    // bookkeeping. One setting rather than one per feature, because
    // "back up my Seabass data" should have a single answer.
    Q_PROPERTY(QString seabassHomeDirectory READ seabassHomeDirectory WRITE setSeabassHomeDirectory NOTIFY
                   seabassHomeDirectoryChanged)
    Q_PROPERTY(QString lastPlaylistName READ lastPlaylistName WRITE setLastPlaylistName NOTIFY
                   lastPlaylistNameChanged)
    // Seabass is just a music player here (#553): what the home then shows
    // is HomeModel.js's homeShows().
    Q_PROPERTY(bool justPlayer READ justPlayer WRITE setJustPlayer NOTIFY justPlayerChanged)
    // How far somebody new has come: "new" until a stick or a folder with
    // music was there, "ask" from the first folder until it is answered
    // whether Seabass is just a player, then "done". "done" also for
    // everybody who had settings before this one.
    Q_PROPERTY(QString firstSteps READ firstSteps WRITE setFirstSteps NOTIFY firstStepsChanged)
    // This computer's own music folder, once askForMusicFolder() was
    // answered; empty until then, when it has none, or it cannot be read.
    Q_PROPERTY(QString musicFolder READ musicFolder NOTIFY musicFolderChanged)
    // The tool group the home's rail last showed ("explore", "sync",
    // "backup" or "maintain"), so the home opens where it was left. The
    // stick is not remembered: which stick is in changes every time.
    Q_PROPERTY(QString homeGroup READ homeGroup WRITE setHomeGroup NOTIFY homeGroupChanged)
    // The groups homeGroup may be, in the rail's order. The rail's own
    // list is HomeModel.js; tst_HomeRail checks the two are the same.
    Q_PROPERTY(QStringList homeGroupKeys READ homeGroupKeys CONSTANT)
    // Always present (even in a build compiled with SEABASS_EXPERIMENTAL
    // off) so QML can gate the whole Settings section on it.
    Q_PROPERTY(bool experimentalBuildSupported READ experimentalBuildSupported CONSTANT)
#ifdef SEABASS_EXPERIMENTAL_BUILD
    Q_PROPERTY(bool experimentalFeaturesEnabled READ experimentalFeaturesEnabled WRITE setExperimentalFeaturesEnabled
                   NOTIFY experimentalFeaturesEnabledChanged)
#else
    // No WRITE, on purpose: a stable-only build has nothing to toggle,
    // and the getter below is a hardcoded false regardless of anything
    // stored in QSettings from a previous experimental build.
    Q_PROPERTY(bool experimentalFeaturesEnabled READ experimentalFeaturesEnabled CONSTANT)
#endif

public:
    explicit AppSettingsController(QObject *parent = nullptr);
    ~AppSettingsController() override;

    bool useSystemTheme() const { return m_useSystemTheme; }
    void setUseSystemTheme(bool value);

    QString preferredFormat() const { return m_preferredFormat; }
    void setPreferredFormat(const QString &value);

    // Browse Library's own display preference. Streaming tracks
    // (Engine/TIDAL) are excluded from destructive/consequential
    // operations unconditionally regardless of this setting (see
    // domain::Track::streamingSource); this only controls whether they
    // show up at all. Off by default. Tracks are shown (badged) unless
    // the user opts into hiding them.
    bool hideStreamingTracks() const { return m_hideStreamingTracks; }
    void setHideStreamingTracks(bool value);

    // Whether Browse Library shows its Plays column. Off by default: the
    // count is seldom what a DJ is looking for, and seldom right, since
    // each player counts plays its own way and a stick's counters are
    // never brought in step. The track panel keeps its own "Plays" line.
    bool showPlayCount() const { return m_showPlayCount; }
    void setShowPlayCount(bool value);

    // Whether Browse Library shows a My Tags column (#369), for a library
    // that has them. Off by default.
    bool showMyTags() const { return m_showMyTags; }
    void setShowMyTags(bool value);

    // Browse Library's track row size, the zoom slider's stop: 0 Compact,
    // 1 Small, 2 Normal (the default), 3 Large, 4 Extra large. One for
    // every playlist. A stored or set value outside 0..4 is clamped.
    int trackRowSize() const { return m_trackRowSize; }
    void setTrackRowSize(int value);

    // How many bars the zoomed waveform popup shows across its width, as
    // last zoomed (#104): bars, not milliseconds, so it carries between
    // tracks of different tempo. 0 until it has been zoomed (it then
    // opens at 16).
    double waveformZoomBars() const { return m_waveformZoomBars; }
    void setWaveformZoomBars(double bars);

    // Whether the player bar and the popup show the time left ("-2:59 /
    // 4:00") instead of the time played ("1:01 / 4:00"): a click on
    // either time switches both.
    bool showRemainingTime() const { return m_showRemainingTime; }
    void setShowRemainingTime(bool value);

    // Q in the zoomed waveform popup (#102): a hot cue set there goes to the
    // nearest beat of the grid drawn. On until it is switched off.
    bool snapCuesToBeat() const { return m_snapCuesToBeat; }
    void setSnapCuesToBeat(bool value);

    // How KeyBadge.qml renders a musical key everywhere it appears
    // (Browse Library's Key column, Library Statistics' "Tracks per
    // key") -- "camelot" (default, e.g. "6A") or "traditional" (e.g.
    // "F♯m"). Either way the badge's color still comes from the same
    // underlying Camelot wheel position (see Theme.colorForKey()), only
    // the printed label changes.
    QString keyNotation() const { return m_keyNotation; }
    void setKeyNotation(const QString &value);

    // What the Delete key does with Browse's selected tracks while a
    // playlist is shown: "ask" (default), "remove" or "delete".
    QString deleteKeyAction() const { return m_deleteKeyAction; }
    void setDeleteKeyAction(const QString &value);

    // Two lengths this close are the same recording. Whole seconds
    // because that is the precision the difference has any meaning at:
    // rekordbox and Engine disagree by a second or so about one and the
    // same file, and nobody can reason about 1.5.
    int exactMatchSeconds() const { return m_exactMatchSeconds; }
    void setExactMatchSeconds(int value);

    // The wider window inside which the stored lengths stop being
    // decisive and the audio is compared instead (leading and trailing
    // silence taken off, then the music itself measured). Clamped up to
    // exactMatchSeconds by domain::MatchingPolicy, since a window
    // narrower than the exact one would be a setting that silently
    // never applies.
    int compareAudioSeconds() const { return m_compareAudioSeconds; }
    void setCompareAudioSeconds(int value);

    // Whether a cue inside the first second counts as junk, on
    // everywhere at once -- see domain::isJunkCue.
    bool ignoreCuesAtStart() const { return m_ignoreCuesAtStart; }
    void setIgnoreCuesAtStart(bool value);

    // Whether Engine cue positions on an MP3 are moved onto rekordbox's
    // timeline (#50) -- see domain::MatchingPolicy::correctMp3CueTiming.
    bool correctMp3CueTiming() const { return m_correctMp3CueTiming; }
    void setCorrectMp3CueTiming(bool value);

    // Whether the syncs and Create Engine Library also copy rekordbox's
    // beat grids, and its waveforms, onto the Engine tracks they write --
    // see application::SyncAnalysisPolicy. Both on by default, also where
    // nothing was ever stored; one stored off stays off (#178). The
    // stored choice, which is in force only with experimental features
    // enabled.
    bool copyBeatGridsOnSync() const { return m_copyBeatGridsOnSync; }
    void setCopyBeatGridsOnSync(bool value);
    bool copyWaveformsOnSync() const { return m_copyWaveformsOnSync; }
    void setCopyWaveformsOnSync(bool value);

    QString analysisTempoRange() const { return m_analysisTempoRange; }
    void setAnalysisTempoRange(const QString &value);
    bool analysisPreferWholeBpm() const { return m_analysisPreferWholeBpm; }
    void setAnalysisPreferWholeBpm(bool value);
    bool analysisStaticGridsOnly() const { return m_analysisStaticGridsOnly; }
    void setAnalysisStaticGridsOnly(bool value);
    static QStringList analysisTempoRanges();
    int analysisTempoLowBpm() const;
    int analysisTempoHighBpm() const;

    // Whether audio can actually be decoded HERE, now. Not a
    // compile-time #ifdef: a build with QtMultimedia linked in still
    // decodes nothing when the FFmpeg plugin did not load, and in that
    // case Preferences would otherwise offer a window that quietly does
    // nothing. Asked of the backend once and remembered, since
    // constructing a decoder per binding evaluation is not free.
    static bool audioComparisonSupported();

    // The limits domain::MatchingPolicy clamps to, exposed so the spin
    // boxes cannot offer a number it will silently refuse. They were
    // hardcoded in the QML, which is exactly the drift the constants'
    // own comment claimed to prevent.
    int exactMatchMaxSeconds() const;
    int compareAudioMaxSeconds() const;

    // Where full stick backups (one `<label>.zip` per stick) are kept.
    // Defaults to "<home>/Seabass/backups/full" -- a place the user can find,
    // browse with 7-Zip/unzip and copy elsewhere, deliberately not the
    // hidden app-data directory (see docs/stick-backup-plan.md, "Archive
    // location and identity").
    QString stickBackupDirectory() const { return m_stickBackupDirectory; }
    QString seabassHomeDirectory() const { return m_seabassHomeDirectory; }
    void setSeabassHomeDirectory(const QString &value);
    // The default, so the UI can offer "put it back" without knowing how
    // the path is built.
    Q_INVOKABLE static QString defaultSeabassHomeDirectory();
    // For QML dialog results; see gui/local_file_url.hpp. On this
    // controller because every page already has one.
    Q_INVOKABLE static QString localPathFromUrl(const QString &pathOrUrl);
    // The other direction, for a dialog's currentFolder: "file://" + path
    // is malformed on Windows (see gui/local_file_url.hpp).
    Q_INVOKABLE static QString toLocalFileUrl(const QString &path);
    // <seabassHome>/testdata, where anonymized exports are proposed.
    Q_INVOKABLE QString anonymizedExportDirectory() const;
    void setStickBackupDirectory(const QString &value);
    static QString defaultStickBackupDirectory();

    // Name of the playlist Browse Library last had selected (empty means
    // "All tracks"), so returning to Browse -- whether by navigating back
    // in the same session or relaunching the app -- lands back where the
    // user left off instead of always resetting to "All tracks". ScanPage
    // falls back to "All tracks" itself if this name no longer matches any
    // playlist on the stick currently being browsed.
    QString lastPlaylistName() const { return m_lastPlaylistName; }
    void setLastPlaylistName(const QString &value);
    bool justPlayer() const { return m_justPlayer; }
    void setJustPlayer(bool value);
    QString firstSteps() const { return m_firstSteps; }
    void setFirstSteps(const QString &value);
    QString musicFolder() const { return m_musicFolder; }
    // On a thread of its own: it may be on a network drive that does not
    // answer, and nothing waits for that.
    Q_INVOKABLE void askForMusicFolder();
    // Test seam: asked in place of the disk.
    static void setMusicFolderForTesting(std::function<QString()> find);
    QString homeGroup() const { return m_homeGroup; }
    void setHomeGroup(const QString &value);
    static const QStringList &homeGroupKeys();

    // See docs/experimental-features.md for the convention this backs:
    // new non-trivial features default to hidden behind
    // experimentalFeaturesEnabled until proven, then graduate to
    // stable (an ActionCard just drops its `experimental: true`).
    static constexpr bool experimentalBuildSupported()
    {
#ifdef SEABASS_EXPERIMENTAL_BUILD
        return true;
#else
        return false;
#endif
    }

#ifdef SEABASS_EXPERIMENTAL_BUILD
    bool experimentalFeaturesEnabled() const { return m_experimentalFeaturesEnabled; }
    void setExperimentalFeaturesEnabled(bool value);
#else
    bool experimentalFeaturesEnabled() const { return false; }
#endif

signals:
    void useSystemThemeChanged();
    void preferredFormatChanged();
    void hideStreamingTracksChanged();
    void showPlayCountChanged();
    void showMyTagsChanged();
    void trackRowSizeChanged();
    void waveformZoomBarsChanged();
    void showRemainingTimeChanged();
    void snapCuesToBeatChanged();
    void deleteKeyActionChanged();
    void keyNotationChanged();
    void exactMatchSecondsChanged();
    void compareAudioSecondsChanged();
    void ignoreCuesAtStartChanged();
    void correctMp3CueTimingChanged();
    void copyBeatGridsOnSyncChanged();
    void copyWaveformsOnSyncChanged();
    void analysisTempoRangeChanged();
    void analysisPreferWholeBpmChanged();
    void analysisStaticGridsOnlyChanged();
    void stickBackupDirectoryChanged();
    void seabassHomeDirectoryChanged();
    void lastPlaylistNameChanged();
    void justPlayerChanged();
    void firstStepsChanged();
    void musicFolderChanged();
    void homeGroupChanged();
#ifdef SEABASS_EXPERIMENTAL_BUILD
    void experimentalFeaturesEnabledChanged();
#endif

private:
    QSettings m_settings;
    bool m_useSystemTheme = false;
    QString m_preferredFormat = QStringLiteral("rekordbox");
    bool m_hideStreamingTracks = false;
    bool m_showPlayCount = false;
    bool m_showMyTags = false;
    int m_trackRowSize = 2;
    double m_waveformZoomBars = 0.0;
    bool m_showRemainingTime = false;
    bool m_snapCuesToBeat = true;
    QString m_deleteKeyAction = QStringLiteral("ask");
    QString m_keyNotation = QStringLiteral("camelot");
    int m_exactMatchSeconds = 2;
    int m_compareAudioSeconds = 10;
    bool m_ignoreCuesAtStart = true;
    bool m_correctMp3CueTiming = true;
    // SyncAnalysisPolicy's defaults; the constructor reads the stored ones.
    bool m_copyBeatGridsOnSync = true;
    bool m_copyWaveformsOnSync = true;
    QString m_analysisTempoRange = QStringLiteral("70-180");
    bool m_analysisPreferWholeBpm = false;
    bool m_analysisStaticGridsOnly = false;

    // Pushes the trio into domain::MatchingPolicy, which is where every
    // layer below the GUI actually reads them. One function called by
    // the constructor and by all three setters, so there is no path
    // that stores a preference without applying it.
    void applyMatchingPolicy();
    // The same for the two sync preferences and SyncAnalysisPolicy.
    void applySyncAnalysisPolicy();
    QString m_stickBackupDirectory;
    QString m_seabassHomeDirectory;
    QString m_lastPlaylistName;
    bool m_justPlayer = false;
    QString m_firstSteps;
    QString m_musicFolder;
    std::unique_ptr<LatestAnswer<QString>> m_musicFolderAsk;
    QString m_homeGroup;
#ifdef SEABASS_EXPERIMENTAL_BUILD
    bool m_experimentalFeaturesEnabled = false;
#endif
};

}  // namespace seabass::gui
