// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <QGuiApplication>
#include <QIcon>
#include <QQmlApplicationEngine>
#include <QQuickWindow>
#include <QSettings>
#include <QStandardPaths>
#include <QThreadPool>

#include <memory>

#include "gui/async_request.hpp"
#include "gui/process_end.hpp"
#include "gui/qt_workarounds.hpp"

#include "gui/app_color_scheme.hpp"
#include "gui/style_color_scheme.hpp"
#include "gui/controls_style.hpp"
#include "gui/cover_image_provider.hpp"
#include "gui/interface_font.hpp"
#include "gui/linux_desktop.hpp"
#include "gui/seabass_settings.hpp"
#include "gui/system_font_metrics.hpp"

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
// under the window -- consistently follow either "Kelp" (this app's own
// always-dark palette) or the system's own light/dark choice.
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
// Returns the useSystemTheme setting it read, so main() can reuse it
// without opening QSettings a second time.
bool exportMaterialPalette()
{
    // Same store AppSettingsController's own QSettings resolves to, and
    // constructed the same way ("seabass", "seabass") instead of as a
    // literal path: the two-argument constructor takes the organization
    // and application names directly, so it does NOT depend on
    // organizationName/applicationName having been set up by the time
    // this runs (they haven't -- this executes before QGuiApplication
    // exists at all), which was the original reason for hardcoding a
    // path here.
    //
    // The hardcoded "~/.config/seabass/seabass.conf" it replaces was
    // correct on Linux but wrong on Windows, where QSettings' native
    // format is the registry (HKCU\Software\seabass\seabass), not an INI
    // file under $HOME. That file therefore never existed on Windows, so
    // this read always fell through to the default, pinning
    // useSystemTheme to false forever and making the Settings toggle a
    // no-op for everything driven from here.
    QSettings settings = seabass::gui::openSeabassSettings();
    const bool useSystemTheme = settings.value("useSystemTheme", false).toBool();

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
    // support customization" for each and draws its own). Material takes
    // them and honours the palette exported above; Fusion was tried and
    // drew light pages from the system palette around the app's dark
    // cards. Material is also what tests/qml's screenshot mode renders.
    // Moved to gui/controls_style.hpp so the QML harness can make the
    // same choice: a suite running under a style the app replaces before
    // it draws anything is testing a different program.
    seabass::gui::applyDefaultControlsStyle();

    return useSystemTheme;
}

}  // namespace

int main(int argc, char **argv)
{
    // Before anything that could make a QML engine: the collector reads
    // its settings when it is created (gui/qt_workarounds.hpp).
    seabass::gui::keepJsCollectorInOneStep();
#ifdef Q_OS_LINUX
    const seabass::gui::SessionStyleVariables sessionStyle;
#endif
    const bool useSystemTheme = exportMaterialPalette();
    // An AppImage's file dialogs: the desktop's own, through the portal.
    seabass::gui::applyAppImagePlatformTheme();
    QGuiApplication app(argc, argv);
    app.setWindowIcon(QIcon(QStringLiteral(":/qt/qml/SeabassGui/qml/icons/seabass_icon.png")));
    // The installed org.kde.seabass.desktop, by name: on Wayland this is the
    // app id a compositor matches the window's icon and taskbar entry by.
    QGuiApplication::setDesktopFileName(QStringLiteral("org.kde.seabass"));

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
    // `Material.theme: ... : Material.Dark` -- the binding that gives the
    // Linux build its always-dark "Kelp" look -- has no effect on any of
    // them. Left alone, FluentWinUI3 simply follows the Windows system
    // colour scheme, so on a light-mode machine the entire app renders
    // light no matter what this app asked for.
    //
    // Qt 6.8+ exposes the colour scheme as a settable style hint, which is
    // what makes a native-looking style honour the app's own preference
    // rather than the OS setting: Dark while Kelp is in force, Unknown
    // ("follow the system") under Match System Theme. Not only here:
    // AppSettingsController makes the same call when Preferences flips the
    // setting, so the controls change with Theme rather than at the next
    // start. Windows only; see gui/style_color_scheme.hpp.
    seabass::gui::applyStyleColorScheme(useSystemTheme);

#if !defined(Q_OS_WIN) && !defined(Q_OS_MACOS)
    // The Linux counterpart of the colour-scheme hint above: KDE's style
    // takes an unstyled Label's ink from the desktop's colour scheme, not
    // from Theme, so on a light scheme page titles and overlay headings
    // were near-black on Kelp's near-black. See gui/app_color_scheme.hpp.
    seabass::gui::applyAppColorScheme(
        useSystemTheme,
        QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation) + QStringLiteral("/seabass"));
#endif

    // On the heap so it can go before the end of main(): see below.
    auto engine = std::make_unique<QQmlApplicationEngine>();
    QObject::connect(
        engine.get(), &QQmlApplicationEngine::objectCreationFailed, &app,
        []() { QCoreApplication::exit(-1); }, Qt::QueuedConnection);
    // Cover art through the cache on the computer: ArtworkImage.qml.
    seabass::gui::registerCoverImageProvider(engine.get());
    engine->loadFromModule("SeabassGui", "Main");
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
    engine.reset();

    // Then the writes, without limit, what they left for this thread, and
    // the reads, briefly: see endProcess().
    return seabass::gui::endProcess(result);
}
