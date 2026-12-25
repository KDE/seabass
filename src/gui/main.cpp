// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <QDir>
#include <QApplication>
#include <QGuiApplication>
#include <QIcon>
#include <QQmlApplicationEngine>
#include <QQuickWindow>
#include <QSettings>
#include <QStandardPaths>
#include <QThreadPool>
#include <QUrl>

#include <memory>

#include "application/prefetch_registry.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/async_request.hpp"
#include "gui/stick_events.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/stick_backup/backup_artwork_lookup.hpp"
#include "infrastructure/local/browsed_backup_file.hpp"
#include "gui/process_end.hpp"
#include "gui/qt_workarounds.hpp"

#include "gui/app_color_scheme.hpp"
#include "gui/style_color_scheme.hpp"
#include "gui/controls_style.hpp"
#include "gui/cover_image_provider.hpp"
#include "gui/row_waveform_image_provider.hpp"
#include "gui/interface_font.hpp"
#include "gui/linux_desktop.hpp"
#include "gui/game_arguments.hpp"
#include "gui/metronome_arguments.hpp"
#include "gui/seabass_settings.hpp"
#include "gui/system_font_metrics.hpp"
#include "gui/update_checker.hpp"
#include "infrastructure/logging/file_operation_log.hpp"
#include "seabass_commit_text.hpp"

namespace
{

// Qt Quick Controls' Material style resolves its palette from these
// environment variables exactly once, the first time a Material-styled
// item is instantiated -- and that includes every Popup-based control
// (Dialog, ComboBox's dropdown, Menu, ToolTip), which does NOT reliably
// inherit Material.theme/accent/etc set as QML attached properties on the
// ApplicationWindow (Popups attach to the window's overlay, not its item
// tree, so that inheritance chain doesn't reach them). Setting the style
// globally here, before QGuiApplication exists, is what actually makes
// every Material-styled surface in the app -- not just the ones directly
// under the window -- consistently follow "Kelp" (this app's own
// always-dark palette). "System" is only exported when
// startupUseSystemTheme() says the system theme is in force, which it
// never does while that choice is hidden from Preferences.
//
// Deliberately only sets THEME + ACCENT/PRIMARY, not BACKGROUND/
// FOREGROUND -- overriding those too caused widespread dark-on-dark and
// light-on-light contrast bugs (disabled-state colors, hint text, row
// alternation and more all broke at once), because Material's style
// implementation derives several other colors *from* its own default
// background/foreground relationship, not just from the two colors
// directly. Standard Material Dark's own background/foreground are close
// enough to "Kelp" for Popups (the only place this env var actually
// matters -- everything else uses Theme.qml's exact palette directly),
// and staying internally consistent matters far more there than an exact
// color match.
//
// Must run before the QGuiApplication is constructed -- Qt Quick
// Controls reads these at first use, effectively at process startup.
// Returns the useSystemTheme it decided, so main() can reuse it without
// opening QSettings a second time.
bool exportMaterialPalette()
{
    // Same store AppSettingsController's own QSettings resolves to
    // (openSeabassSettings(), which needs no organization or application
    // name, so it works before QGuiApplication exists), and the same rule
    // for what it holds: startupUseSystemTheme(). "Match System Theme" is
    // not offered, so a value stored when it was is not applied here
    // either. Reading the stored value directly, as this once did while
    // the controller ignored it, handed a profile that still held true
    // the desktop's colour scheme in KDE's style under Theme's Kelp: on a
    // light desktop, a light window with Kelp's near-white titles on it.
    QSettings settings = seabass::gui::openSeabassSettings();
    const bool useSystemTheme = seabass::gui::startupUseSystemTheme(settings);

    // "Current"/"Abyss" -- this app's own brand colors (see Theme.qml),
    // applied regardless of theme, same as the QML-level Material.accent/
    // primary bindings in Main.qml.
    qputenv("QT_QUICK_CONTROLS_MATERIAL_ACCENT", "#3daee9");
    qputenv("QT_QUICK_CONTROLS_MATERIAL_PRIMARY", "#123a52");
    qputenv("QT_QUICK_CONTROLS_MATERIAL_THEME", useSystemTheme ? "System" : "Dark");

    // Deliberately NOT setting QT_QUICK_CONTROLS_STYLE on Plasma: tried
    // forcing it to "Material" (plus a matching qtquickcontrols2.conf) to
    // fix a separate, narrower issue -- ProgressBar loading KDE's own
    // "org.kde.breeze" style and throwing harmless-but-noisy TypeErrors
    // (breeze's ProgressBar.qml assumes an anchoring context Material's
    // equivalent doesn't set up) -- but forcing the style did NOT fix
    // that (KDE's platform theme integration still overrode it for
    // ProgressBar specifically) and DID visibly break every other
    // control: Buttons rendered as Material's default pill-shaped
    // outlined buttons instead of this app's flat rectangular cards.
    // Net negative, reverted. The ProgressBar warning is left as a
    // known, cosmetic-only, unresolved issue -- see project memory.
    //
    // Windows has no equivalent of KDE's platform-theme integration to
    // auto-select a native-looking style, so with QT_QUICK_CONTROLS_STYLE
    // unset it silently falls back to Qt's plain "Basic" style for every
    // standard control this app uses directly (Button, ComboBox, Dialog,
    // Menu, ProgressBar, ...) -- flat, colorless, looks nothing like the
    // Linux build. Explicitly opt into "FluentWinUI3" (Qt 6.8+, native
    // Windows 11 look, ships in MSYS2's qt6-declarative and already gets
    // bundled by deploy-windows.ps1/windeployqt) there only; Linux keeps
    // its existing KDE-driven auto-selection untouched. Respect an
    // explicit override (e.g. a developer testing a different style) by
    // only setting this if nothing already has.
    //
    // macOS's native "macOS" style refuses the background/contentItem
    // overrides this app's controls are built on (it logs "does not
    // support customization" for each and draws its own), so macOS runs
    // the app's own SeabassStyle. The choice lives in
    // gui/controls_style.hpp so the QML harness can make the same one: a
    // suite running under a style the app replaces before it draws
    // anything is testing a different program.
    seabass::gui::applyDefaultControlsStyle();

    return useSystemTheme;
}

}  // namespace

int main(int argc, char **argv)
{
    // Before anything that could make a QML engine: the collector reads
    // its settings when it is created (gui/qt_workarounds.hpp).
    seabass::gui::keepJsCollectorInOneStep();
    // Qt Multimedia's own FFmpeg prints a stream dump per opened file;
    // silence its info level before any media player exists (#248).
    seabass::gui::quietQtMultimediaStreamDump();
#ifdef Q_OS_LINUX
    const seabass::gui::SessionStyleVariables sessionStyle;
#endif
    seabass::infrastructure::logging::setWriterCommit(seabass::version::buildCommit());
    seabass::gui::RunningBuild::setThisBuildCommit(QString::fromLatin1(seabass::version::buildCommit()));
    const bool useSystemTheme = exportMaterialPalette();
    // An AppImage's file dialogs: the desktop's own, through the portal.
    seabass::gui::applyAppImagePlatformTheme();
    // A QApplication, although the whole interface is Qt Quick: the KDE
    // platform theme offers its own file dialog (Plasma's, a widgets
    // dialog) only to an application with widgets, and QtQuick.Dialogs
    // otherwise falls back to its own non-native one (#222).
    QApplication app(argc, argv);
    seabass::infrastructure::neverWaitOnThisThread();
    // Before any analysis can run lowered (durable_file_write.hpp).
    seabass::infrastructure::startDeferredCloses();
#if defined(Q_OS_WIN)
    // Elsewhere a file that plays can be moved and removed, and plays on.
    seabass::infrastructure::letGoOfFile() = [](const std::string &path) {
        seabass::gui::StickEvents::instance().announceFileGoing(QString::fromStdString(path));
    };
#endif
    // A save waits for the reads of a stick's databases, and they for it.
    seabass::infrastructure::stickReadHold() = [](const std::string &database,
                                                  const seabass::application::CancellationToken &stop) {
        using seabass::application::CancellationToken;
        using seabass::application::PrefetchRegistry;
        return std::make_shared<PrefetchRegistry::Ticket>(PrefetchRegistry::instance().beginRead(
            database, stop, CancellationToken(), seabass::infrastructure::mayWaitOnThisThread()));
    };
    // And one that finds its database changing beside a save tries again.
    seabass::infrastructure::pauseForOwnWrite() = [](const std::string &database, std::chrono::milliseconds pause) {
        return seabass::infrastructure::mayWaitOnThisThread()
            && seabass::application::PrefetchRegistry::instance().pauseWhileWritten(database, pause);
    };
    app.setWindowIcon(QIcon(QStringLiteral(":/qt/qml/SeabassGui/qml/icons/seabass_icon.png")));
    // The installed org.kde.seabass.desktop, by name: on Wayland this is the
    // app id a compositor matches the window's icon and taskbar entry by.
    QGuiApplication::setDesktopFileName(QStringLiteral("org.kde.seabass"));
    // Read copies of stick databases a Seabass that crashed left in the
    // temporary folder (#110): its own are dropped as it closes.
    seabass::infrastructure::removeStaleReadCopies();
    // And what its search of the stick backups for lost covers left (#228).
    seabass::infrastructure::stick_backup::sweepStaleRescueFolders();
    // Audio extracts of a browsed stick backup a crashed Seabass left in
    // the extracts folder (#226): its own are dropped as it closes.
    seabass::infrastructure::local::removeStaleBrowsedBackupExtracts();

#ifdef Q_OS_LINUX
    // Qt Quick's default text renderer draws glyphs from a distance
    // field: resolution independent, but unhinted and not snapped to the
    // pixel grid, so on a fractionally scaled display every other line's
    // baseline lands mid-pixel and the bottom row of every stem is drawn
    // at partial coverage. On screen the letters look shaved off along
    // the baseline (reported on a 2256x1504 panel at Plasma's 1.5
    // scaling, Noto Sans at 11pt).
    //
    // Native rendering rasterises through FreeType instead, with the
    // desktop's own hinting and subpixel antialiasing, and snaps to whole
    // pixels -- the same thing KDE's own Qt Quick apps do, and it makes
    // Seabass's text match every other app on the desktop rather than
    // being the one that looks soft.
    //
    // Linux only for now: this is the platform the problem was seen and
    // measured on, and the distance field renderer has its own reasons to
    // stay the default elsewhere (it is what keeps text sharp under the
    // scaling and animation macOS and Windows do). Widen it when there is
    // a real screenshot from one of those to judge by, not before.
    //
    // Static, and read when a QQuickWindow is constructed, so it has to
    // run before the engine loads Main.qml.
    QQuickWindow::setTextRenderType(QQuickWindow::NativeTextRendering);
#endif

    // The interface font, named explicitly, because "whatever Qt decides"
    // is not a font on every platform. Nothing in this app sets a family
    // on ordinary labels, so they inherit the default one -- which on a
    // Linux desktop is a real family the platform theme supplies, and on
    // Windows was reported as the generic "Sans Serif". A generic name
    // the platform cannot resolve falls back to an application font
    // instead, and the only application font this app loads is the
    // three-glyph symbol subset behind Theme.symbolFamily, which has no
    // Latin coverage whatsoever.
    //
    // That is what the Windows rig measured: every catalog name asking
    // for "Sans Serif" and getting "Seabass Symbols", inking nothing.
    // Not a missing glyph and not a layout fault -- the wrong font on
    // the wrong label, and it would empty every label in the app, not
    // just the ones a test happens to look at.
    //
    // systemFont(GeneralFont) is the platform's own interface font, so
    // this changes nothing where the default already resolved and gives
    // a real family where it did not.
    QFont font = seabass::gui::interfaceFont();
#ifdef Q_OS_LINUX
    // The controls and Theme's own text at one size, also where the
    // platform theme names no small font (linuxFontSizes()).
    seabass::gui::SystemFontMetrics::setCorrectLinuxSizes(true);
    const qreal pointSize = seabass::gui::SystemFontMetrics::platformSizes().general;
    if (pointSize > 0) {
        font.setPointSizeF(pointSize);
    }
#endif
    app.setFont(font);

    // FluentWinUI3 (opted into above) draws native Windows 11 controls and
    // deliberately ignores the Material attached properties, so Main.qml's
    // `Material.theme: ... : Material.Dark` has no effect on any of
    // them. Left alone, FluentWinUI3 simply follows the Windows system
    // colour scheme, so on a light-mode machine the entire app renders
    // light no matter what this app asked for.
    //
    // Qt 6.8+ exposes the colour scheme as a settable style hint, which is
    // what makes a native-looking style honour the app's own preference
    // rather than the OS setting: Dark while Kelp is in force, which is
    // always while Match System Theme is hidden (Unknown, "follow the
    // system", only under it). AppSettingsController makes the same call
    // if the setting is flipped while the app runs. Windows only; see
    // gui/style_color_scheme.hpp.
    seabass::gui::applyStyleColorScheme(useSystemTheme);

#if !defined(Q_OS_WIN) && !defined(Q_OS_MACOS)
    // The Linux counterpart of the colour-scheme hint above: KDE's style
    // takes its grounds and an unstyled Label's ink from the colour scheme
    // it is handed, not from Theme, so this hands it Kelp whenever Theme
    // is Kelp. See gui/app_color_scheme.hpp.
    seabass::gui::applyAppColorScheme(
        useSystemTheme,
        QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation) + QStringLiteral("/seabass"));
#endif

    // What a save that crashed left of its copies (#401); a second Seabass's
    // own folders stay.
    seabass::gui::SaveContext::removeStaleCheckpointFolders();

    // On the heap so it can go before the end of main(): see below.
    auto engine = std::make_unique<QQmlApplicationEngine>();
    QObject::connect(
        engine.get(), &QQmlApplicationEngine::objectCreationFailed, &app,
        []() { QCoreApplication::exit(-1); }, Qt::QueuedConnection);
    // Cover art through the cache on the computer: ArtworkImage.qml.
    seabass::gui::registerCoverImageProvider(engine.get());
    // The largest zoom stop's row waveforms, drawn off the GUI thread and
    // kept on the computer: qml/common/RowWaveformUrl.js.
    seabass::gui::registerRowWaveformImageProvider(engine.get());
    // `seabass --metronome [file]`: the robot that jumps to a track's
    // beat, in place of the app's own window. It reads the one file and
    // opens no stick. The file is a path, from here if it is a relative
    // one, or a file: address; one that starts with a dash is named
    // after a "--".
    const seabass::gui::MetronomeArguments metronome = seabass::gui::parseMetronomeArguments(app.arguments());
    if (seabass::gui::parseGameArguments(app.arguments()).justPlay) {
        // `seabass --justplay`: only the game, no stick or library code.
        engine->loadFromModule("SeabassGui", "GameWindow");
    } else if (metronome.metronome) {
        QUrl file;
        if (!metronome.file.isEmpty()) {
            file = QUrl::fromUserInput(metronome.file, QDir::currentPath(), QUrl::AssumeLocalFile);
        }
        engine->setInitialProperties({{QStringLiteral("firstFile"), file}});
        engine->loadFromModule("SeabassGui", "MetronomeWindow");
    } else {
        engine->loadFromModule("SeabassGui", "Main");
    }
#ifdef Q_OS_LINUX
    // Not for the programs Seabass starts.
    sessionStyle.restore();
#endif

    int result = app.exec();

    // The pages first, and with them every controller: each cancels the
    // reads it is still waiting for (AsyncRequest) without waiting for
    // them, since they are all waited for once, together, at the end. A
    // controller running a write either waits for it here (a stick
    // backup, a clone, a restore) or hands it on to the global pool's
    // wait below (finishWriteDetached()); none is dropped.
    seabass::gui::AsyncWorkers::instance().beginShutdown();
    // Before the pages go: a save or a restore still waiting for the
    // background reads on its stick ends now, with nothing written, so
    // the controller that waits for it in its destructor is not left
    // waiting on a read or a stick that may never let go (#229).
    seabass::application::PrefetchRegistry::instance().beginShutdown();
    engine.reset();

    // Then the writes, without limit, what they left for this thread, and
    // the reads, briefly: see endProcess().
    return seabass::gui::endProcess(result);
}
