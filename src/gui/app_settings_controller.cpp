// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/sync_analysis_policy.hpp"
#include "domain/matching_policy.hpp"
#ifdef SEABASS_HAVE_QT_AUDIO
#include "infrastructure/audio/qt_multimedia_silence_probe.hpp"
#endif
#include "gui/analysis_settings.hpp"
#include "gui/app_color_scheme.hpp"
#include "gui/latest_answer.hpp"
#include "gui/local_file_url.hpp"
#include "gui/style_color_scheme.hpp"
#include "gui/seabass_settings.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "app_settings_controller.hpp"

#include <algorithm>
#include <cmath>
#include "gui/qt_path.hpp"

#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>

namespace seabass::gui
{

namespace
{
// A stored value that is none of the answers asks.
QString knownDeleteKeyAction(const QString &value)
{
    const bool known = value == QLatin1String("remove") || value == QLatin1String("delete");
    return known ? value : QStringLiteral("ask");
}

const QStringList &firstStepKeys()
{
    static const QStringList keys = {QStringLiteral("new"), QStringLiteral("ask"), QStringLiteral("done")};
    return keys;
}

// Whether Seabass ran here before: anything of its own is stored. Without
// the fallbacks, which on a Mac are every program's common settings.
bool hasOwnSettings(QSettings &settings)
{
    const bool fallbacks = settings.fallbacksEnabled();
    settings.setFallbacksEnabled(false);
    const bool any = !settings.allKeys().isEmpty();
    settings.setFallbacksEnabled(fallbacks);
    return any;
}
}  // namespace

QString AppSettingsController::defaultStickBackupDirectory()
{
    return pathToQString(infrastructure::paths::localFullBackupsDir());
}

AppSettingsController::AppSettingsController(QObject *parent)
    : QObject(parent), m_settings(openSeabassSettings())
{
    const bool hadSettings = hasOwnSettings(m_settings);
    // Not applied while "Match System Theme" is hidden from the
    // preferences: someone who switched it on before gets the app's own
    // palette like everyone else. The stored value is left in place for
    // the day the setting comes back. The same rule main() applies to the
    // style before any QML loads (gui/seabass_settings.hpp).
    m_useSystemTheme = startupUseSystemTheme(m_settings);
    m_preferredFormat = m_settings.value("preferredFormat", "rekordbox").toString();
    m_hideStreamingTracks = m_settings.value("hideStreamingTracks", false).toBool();
    m_showPlayCount = m_settings.value("showPlayCount", false).toBool();
    m_showMyTags = m_settings.value("showMyTags", false).toBool();
    m_trackRowSize = std::clamp(m_settings.value("trackRowSize", 2).toInt(), 0, 4);
    m_waveformZoomBars = std::max(0.0, m_settings.value("waveformZoomBars", 0.0).toDouble());
    m_showRemainingTime = m_settings.value("showRemainingTime", false).toBool();
    m_snapCuesToBeat = m_settings.value("snapCuesToBeat", true).toBool();
    m_keyNotation = m_settings.value("keyNotation", "camelot").toString();
    m_deleteKeyAction = knownDeleteKeyAction(m_settings.value("deleteKeyAction", "ask").toString());
    // A stored value that is none of the choices reads as the default,
    // so the page shows the range that is in force.
    m_analysisTempoRange = m_settings.value(QLatin1String(AnalysisTempoRangeKey), defaultAnalysisTempoRange()).toString();
    if (!analysisTempoRangeChoices().contains(m_analysisTempoRange)) {
        m_analysisTempoRange = defaultAnalysisTempoRange();
    }
    m_analysisPreferWholeBpm = m_settings.value(QLatin1String(AnalysisPreferWholeBpmKey), false).toBool();
    m_analysisStaticGridsOnly = m_settings.value(QLatin1String(AnalysisStaticGridsOnlyKey), false).toBool();
    m_exactMatchSeconds = m_settings.value("music/exactMatchSeconds",
                                            static_cast<int>(domain::MatchingPolicy::DefaultExactMatchSeconds))
                              .toInt();
    m_compareAudioSeconds = m_settings.value("music/compareAudioSeconds",
                                              static_cast<int>(domain::MatchingPolicy::DefaultCompareAudioSeconds))
                                .toInt();
    m_ignoreCuesAtStart =
        m_settings.value("music/ignoreCuesAtStart", domain::MatchingPolicy::DefaultIgnoreCuesAtStart).toBool();
    m_correctMp3CueTiming =
        m_settings.value("music/correctMp3CueTiming", domain::MatchingPolicy::DefaultCorrectMp3CueTiming).toBool();
    // Before anything can scan. MatchingPolicy clamps, so a hand-edited
    // settings file cannot put a wider window into effect than the page
    // would allow, and the members are read back from it so the page
    // shows what is actually in force rather than what was typed.
    applyMatchingPolicy();
    m_copyBeatGridsOnSync = m_settings
                                .value("music/copyBeatGridsToEngine",
                                       application::SyncAnalysisPolicy::DefaultCopyBeatGrids)
                                .toBool();
    m_copyWaveformsOnSync = m_settings
                                .value("music/copyWaveformsToEngine",
                                       application::SyncAnalysisPolicy::DefaultCopyWaveforms)
                                .toBool();
    applySyncAnalysisPolicy();
    m_stickBackupDirectory = m_settings.value("stickBackupDirectory", defaultStickBackupDirectory()).toString();
    if (m_stickBackupDirectory.isEmpty()) {
        m_stickBackupDirectory = defaultStickBackupDirectory();
    }
    m_seabassHomeDirectory = m_settings.value("seabassHomeDirectory", defaultSeabassHomeDirectory()).toString();
    if (m_seabassHomeDirectory.isEmpty()) {
        m_seabassHomeDirectory = defaultSeabassHomeDirectory();
    }
    infrastructure::paths::setLocalRootOverride(pathFromQString(m_seabassHomeDirectory));
    m_lastPlaylistName = m_settings.value("lastPlaylistName", "").toString();
    m_justPlayer = m_settings.value("justPlayer", false).toBool();
    m_firstSteps = m_settings.value("firstSteps", hadSettings ? QStringLiteral("done") : QStringLiteral("new")).toString();
    if (!firstStepKeys().contains(m_firstSteps)) {
        m_firstSteps = QStringLiteral("done");
    }
    // Kept at once: other settings are stored before anything is chosen.
    if (m_settings.value("firstSteps").toString() != m_firstSteps) {
        m_settings.setValue("firstSteps", m_firstSteps);
    }
    // Checked as setHomeGroup checks it: a settings file edited by hand
    // or written by another build can hold anything, and every reader of
    // homeGroup may rely on it being one of the groups.
    m_homeGroup = m_settings.value("homeGroup").toString();
    if (!homeGroupKeys().contains(m_homeGroup)) {
        m_homeGroup = homeGroupKeys().constFirst();
    }
#ifdef SEABASS_EXPERIMENTAL_BUILD
    // On by default, on master and on the release train (Seabass/X.Y) alike:
    // a train's test releases ship with it on, so testers see what is being
    // built (Sebastian, 2026-11-23). A stored setting wins over the default.
    m_experimentalFeaturesEnabled = m_settings.value("experimentalFeaturesEnabled", true).toBool();
#endif
    // Again now the gate is known: the copy of rekordbox's analysis is
    // experimental.
    applySyncAnalysisPolicy();
}

void AppSettingsController::setUseSystemTheme(bool value)
{
    if (m_useSystemTheme == value) {
        return;
    }
    m_useSystemTheme = value;
    m_settings.setValue("useSystemTheme", value);
    // The controls' style follows now, not at the next start: Theme
    // repaints on the signal below, and a style still inking Kelp's
    // near-white over a light system Theme is unreadable (KDE's style on
    // Linux, gui/app_color_scheme.hpp), as is FluentWinUI3 still forced
    // dark under it (Windows, gui/style_color_scheme.hpp). Each does
    // nothing on the other's platform.
    applyAppColorScheme(value);
    applyStyleColorScheme(value);
    emit useSystemThemeChanged();
}

void AppSettingsController::setPreferredFormat(const QString &value)
{
    if (m_preferredFormat == value) {
        return;
    }
    m_preferredFormat = value;
    m_settings.setValue("preferredFormat", value);
    emit preferredFormatChanged();
}

void AppSettingsController::setHideStreamingTracks(bool value)
{
    if (m_hideStreamingTracks == value) {
        return;
    }
    m_hideStreamingTracks = value;
    m_settings.setValue("hideStreamingTracks", value);
    emit hideStreamingTracksChanged();
}

void AppSettingsController::setShowPlayCount(bool value)
{
    if (m_showPlayCount == value) {
        return;
    }
    m_showPlayCount = value;
    m_settings.setValue("showPlayCount", value);
    emit showPlayCountChanged();
}

void AppSettingsController::setShowMyTags(bool value)
{
    if (m_showMyTags == value) {
        return;
    }
    m_showMyTags = value;
    m_settings.setValue("showMyTags", value);
    emit showMyTagsChanged();
}

void AppSettingsController::setTrackRowSize(int value)
{
    value = std::clamp(value, 0, 4);
    if (m_trackRowSize == value) {
        return;
    }
    m_trackRowSize = value;
    m_settings.setValue("trackRowSize", value);
    emit trackRowSizeChanged();
}

void AppSettingsController::setWaveformZoomBars(double bars)
{
    bars = std::isfinite(bars) ? std::max(0.0, bars) : 0.0;
    if (m_waveformZoomBars == bars) {
        return;
    }
    m_waveformZoomBars = bars;
    m_settings.setValue("waveformZoomBars", bars);
    emit waveformZoomBarsChanged();
}

void AppSettingsController::setShowRemainingTime(bool value)
{
    if (m_showRemainingTime == value) {
        return;
    }
    m_showRemainingTime = value;
    m_settings.setValue("showRemainingTime", value);
    emit showRemainingTimeChanged();
}

void AppSettingsController::setSnapCuesToBeat(bool value)
{
    if (m_snapCuesToBeat == value) {
        return;
    }
    m_snapCuesToBeat = value;
    m_settings.setValue("snapCuesToBeat", value);
    emit snapCuesToBeatChanged();
}

bool AppSettingsController::audioComparisonSupported()
{
#ifdef SEABASS_HAVE_QT_AUDIO
    // Asked once. QAudioDecoder::isSupported() goes to the plugin
    // registry, and this backs a QML binding.
    static const bool available = infrastructure::audio::QtMultimediaSilenceProbe::decodingAvailable();
    return available;
#else
    return false;
#endif
}

int AppSettingsController::exactMatchMaxSeconds() const
{
    return static_cast<int>(domain::MatchingPolicy::MaxExactMatchSeconds);
}

int AppSettingsController::compareAudioMaxSeconds() const
{
    return static_cast<int>(domain::MatchingPolicy::MaxCompareAudioSeconds);
}

void AppSettingsController::applyMatchingPolicy()
{
    domain::MatchingPolicy::set(m_exactMatchSeconds, m_compareAudioSeconds, m_ignoreCuesAtStart);
    domain::MatchingPolicy::setCorrectMp3CueTiming(m_correctMp3CueTiming);
    // Read back, never assumed. set() clamps both numbers (and raises
    // the wider window to the exact one when it was left below it), so
    // storing what was asked for would leave the page showing a value
    // nothing in the app is using -- a counter that reports confidently
    // and is wrong.
    m_exactMatchSeconds = static_cast<int>(domain::MatchingPolicy::exactMatchSeconds());
    m_compareAudioSeconds = static_cast<int>(domain::MatchingPolicy::compareAudioSeconds());
    m_ignoreCuesAtStart = domain::MatchingPolicy::ignoreCuesAtStart();
    m_correctMp3CueTiming = domain::MatchingPolicy::correctMp3CueTiming();
}

void AppSettingsController::setExactMatchSeconds(int value)
{
    if (m_exactMatchSeconds == value) {
        return;
    }
    m_exactMatchSeconds = value;
    applyMatchingPolicy();
    m_settings.setValue("music/exactMatchSeconds", m_exactMatchSeconds);
    emit exactMatchSecondsChanged();
    // Raising the exact window can push the wider one up with it (it is
    // never allowed below), so the page has to hear about both.
    m_settings.setValue("music/compareAudioSeconds", m_compareAudioSeconds);
    emit compareAudioSecondsChanged();
}

void AppSettingsController::setCompareAudioSeconds(int value)
{
    if (m_compareAudioSeconds == value) {
        return;
    }
    m_compareAudioSeconds = value;
    applyMatchingPolicy();
    m_settings.setValue("music/compareAudioSeconds", m_compareAudioSeconds);
    emit compareAudioSecondsChanged();
}

void AppSettingsController::setIgnoreCuesAtStart(bool value)
{
    if (m_ignoreCuesAtStart == value) {
        return;
    }
    m_ignoreCuesAtStart = value;
    applyMatchingPolicy();
    m_settings.setValue("music/ignoreCuesAtStart", m_ignoreCuesAtStart);
    emit ignoreCuesAtStartChanged();
}

void AppSettingsController::setCorrectMp3CueTiming(bool value)
{
    if (m_correctMp3CueTiming == value) {
        return;
    }
    m_correctMp3CueTiming = value;
    applyMatchingPolicy();
    m_settings.setValue("music/correctMp3CueTiming", m_correctMp3CueTiming);
    emit correctMp3CueTimingChanged();
}

void AppSettingsController::applySyncAnalysisPolicy()
{
    // The user's two choices as stored, and the experimental gate beside
    // them: with Experimental off (or a build without it) every workflow
    // reads both off, and the choices come back when it is switched on.
    // Not read back into the members, which would forget the choices.
    application::SyncAnalysisPolicy::set(m_copyBeatGridsOnSync, m_copyWaveformsOnSync);
    application::SyncAnalysisPolicy::setExperimentalEnabled(experimentalFeaturesEnabled());
}

void AppSettingsController::setCopyBeatGridsOnSync(bool value)
{
    if (m_copyBeatGridsOnSync == value) {
        return;
    }
    m_copyBeatGridsOnSync = value;
    applySyncAnalysisPolicy();
    m_settings.setValue("music/copyBeatGridsToEngine", m_copyBeatGridsOnSync);
    emit copyBeatGridsOnSyncChanged();
}

void AppSettingsController::setCopyWaveformsOnSync(bool value)
{
    if (m_copyWaveformsOnSync == value) {
        return;
    }
    m_copyWaveformsOnSync = value;
    applySyncAnalysisPolicy();
    m_settings.setValue("music/copyWaveformsToEngine", m_copyWaveformsOnSync);
    emit copyWaveformsOnSyncChanged();
}

void AppSettingsController::setAnalysisTempoRange(const QString &value)
{
    if (m_analysisTempoRange == value || !analysisTempoRangeChoices().contains(value)) {
        return;
    }
    m_analysisTempoRange = value;
    m_settings.setValue(QLatin1String(AnalysisTempoRangeKey), value);
    emit analysisTempoRangeChanged();
}

void AppSettingsController::setAnalysisPreferWholeBpm(bool value)
{
    if (m_analysisPreferWholeBpm == value) {
        return;
    }
    m_analysisPreferWholeBpm = value;
    m_settings.setValue(QLatin1String(AnalysisPreferWholeBpmKey), value);
    emit analysisPreferWholeBpmChanged();
}

void AppSettingsController::setAnalysisStaticGridsOnly(bool value)
{
    if (m_analysisStaticGridsOnly == value) {
        return;
    }
    m_analysisStaticGridsOnly = value;
    m_settings.setValue(QLatin1String(AnalysisStaticGridsOnlyKey), value);
    emit analysisStaticGridsOnlyChanged();
}

QStringList AppSettingsController::analysisTempoRanges()
{
    return analysisTempoRangeChoices();
}

int AppSettingsController::analysisTempoLowBpm() const
{
    return static_cast<int>(tempoRangeOf(m_analysisTempoRange).lowestBpm);
}

int AppSettingsController::analysisTempoHighBpm() const
{
    return static_cast<int>(tempoRangeOf(m_analysisTempoRange).highestBpm);
}

void AppSettingsController::setDeleteKeyAction(const QString &value)
{
    const QString action = knownDeleteKeyAction(value);
    if (m_deleteKeyAction == action) {
        return;
    }
    m_deleteKeyAction = action;
    m_settings.setValue("deleteKeyAction", action);
    emit deleteKeyActionChanged();
}

void AppSettingsController::setKeyNotation(const QString &value)
{
    if (m_keyNotation == value) {
        return;
    }
    m_keyNotation = value;
    m_settings.setValue("keyNotation", value);
    emit keyNotationChanged();
}

QString AppSettingsController::localPathFromUrl(const QString &pathOrUrl)
{
    return seabass::gui::localPathFromUrl(pathOrUrl);
}

QString AppSettingsController::toLocalFileUrl(const QString &path)
{
    return seabass::gui::toLocalFileUrl(path.toStdString());
}

void AppSettingsController::setStickBackupDirectory(const QString &value)
{
    const QString local = seabass::gui::localPathFromUrl(value);
    QString effective = local.isEmpty() ? defaultStickBackupDirectory() : local;
    if (m_stickBackupDirectory == effective) {
        return;
    }
    m_stickBackupDirectory = effective;
    m_settings.setValue("stickBackupDirectory", effective);
    emit stickBackupDirectoryChanged();
}

QString AppSettingsController::defaultSeabassHomeDirectory()
{
    // Asked of the paths module rather than rebuilt here, so the app and
    // everything Qt-free agree on one answer.
    infrastructure::paths::setLocalRootOverride({});
    return pathToQString(infrastructure::paths::localRoot());
}

QString AppSettingsController::anonymizedExportDirectory() const
{
    return pathToQString(pathFromQString(m_seabassHomeDirectory) / "testdata");
}

void AppSettingsController::setSeabassHomeDirectory(const QString &value)
{
    const QString local = seabass::gui::localPathFromUrl(value);
    const QString effective = local.isEmpty() ? defaultSeabassHomeDirectory() : local;
    if (m_seabassHomeDirectory == effective) {
        return;
    }
    m_seabassHomeDirectory = effective;
    m_settings.setValue("seabassHomeDirectory", effective);
    // Applied immediately: everything Qt-free resolves its paths through
    // localRoot(), so a setting that only took effect after a restart
    // would leave the two halves of the app disagreeing about where the
    // user's data lives.
    infrastructure::paths::setLocalRootOverride(pathFromQString(effective));
    emit seabassHomeDirectoryChanged();
}

void AppSettingsController::setLastPlaylistName(const QString &value)
{
    if (m_lastPlaylistName == value) {
        return;
    }
    m_lastPlaylistName = value;
    m_settings.setValue("lastPlaylistName", value);
    emit lastPlaylistNameChanged();
}

void AppSettingsController::setJustPlayer(bool value)
{
    if (m_justPlayer == value) {
        return;
    }
    m_justPlayer = value;
    m_settings.setValue("justPlayer", value);
    emit justPlayerChanged();
    // Chosen, here or in Preferences: nothing left to ask.
    setFirstSteps(QStringLiteral("done"));
}

void AppSettingsController::setFirstSteps(const QString &value)
{
    if (!firstStepKeys().contains(value) || m_firstSteps == value) {
        return;
    }
    m_firstSteps = value;
    m_settings.setValue("firstSteps", value);
    emit firstStepsChanged();
}

namespace
{

std::function<QString()> &musicFolderForTesting()
{
    static std::function<QString()> find;
    return find;
}

QString findMusicFolder()
{
    const QString path = QStandardPaths::writableLocation(QStandardPaths::MusicLocation);
    const QFileInfo folder(path);
    // A computer without a music folder names the home folder instead.
    if (path.isEmpty() || !folder.isDir() || !folder.isReadable()
        || QDir::cleanPath(path) == QDir::cleanPath(QDir::homePath())) {
        return {};
    }
    return QDir::cleanPath(path);
}

}  // namespace

AppSettingsController::~AppSettingsController() = default;

void AppSettingsController::setMusicFolderForTesting(std::function<QString()> find)
{
    musicFolderForTesting() = std::move(find);
}

void AppSettingsController::askForMusicFolder()
{
    if (!m_musicFolderAsk) {
        m_musicFolderAsk = std::make_unique<LatestAnswer<QString>>(this, AskKind::Folders, [this](QString &&folder) {
            if (m_musicFolder != folder) {
                m_musicFolder = folder;
                emit musicFolderChanged();
            }
        });
    }
    const auto forTesting = musicFolderForTesting();
    m_musicFolderAsk->ask(forTesting ? forTesting : std::function<QString()>(findMusicFolder));
}

const QStringList &AppSettingsController::homeGroupKeys()
{
    // The first is the default.
    static const QStringList keys = {QStringLiteral("explore"), QStringLiteral("sync"), QStringLiteral("backup"),
                                     QStringLiteral("maintain")};
    return keys;
}

void AppSettingsController::setHomeGroup(const QString &value)
{
    // One of the four groups or nothing: a stored value nobody recognises
    // would leave the home with no group selected.
    if (!homeGroupKeys().contains(value) || m_homeGroup == value) {
        return;
    }
    m_homeGroup = value;
    m_settings.setValue("homeGroup", value);
    emit homeGroupChanged();
}

#ifdef SEABASS_EXPERIMENTAL_BUILD
void AppSettingsController::setExperimentalFeaturesEnabled(bool value)
{
    if (m_experimentalFeaturesEnabled == value) {
        return;
    }
    m_experimentalFeaturesEnabled = value;
    m_settings.setValue("experimentalFeaturesEnabled", value);
    applySyncAnalysisPolicy();
    emit experimentalFeaturesEnabledChanged();
}
#endif

}  // namespace seabass::gui
