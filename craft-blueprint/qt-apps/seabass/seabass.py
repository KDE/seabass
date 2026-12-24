# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: BSD-2-Clause

import os
import re
from pathlib import Path

import info
import utils
from CraftCore import CraftCore

# Craft moved its platform, compiler and architecture tests off
# CraftCore.compiler itself onto CraftCore.compiler.platform / .compiler /
# .architecture (craft 3ebd7879, 2026-10-12; the Invent runners have had it
# since 2026-10-24, and "'CraftCompiler' object has no attribute 'isLinux'"
# failed every Windows and AppImage build until this). The Mac's Craft roots
# that make the universal .dmg are older, so both spellings are answered.
def _platform():
    compiler = CraftCore.compiler
    return compiler.platform if hasattr(compiler.platform, "isLinux") else compiler


class subinfo(info.infoclass):
    def setTargets(self):
        self.displayName = "Seabass"
        self.description = "Syncs cue points between rekordbox and Denon Engine DJ libraries"
        self.webpage = "https://invent.kde.org/multimedia/seabass"
        self.svnTargets["master"] = "https://invent.kde.org/multimedia/seabass.git|master"
        self.defaultTarget = "master"

    def setDependencies(self):
        self.buildDependencies["dev-utils/cmake"] = None
        self.buildDependencies["dev-utils/ninja"] = None
        # Needed to compile QML's shader effects; not confirmed whether
        # qtdeclarative already pulls this in transitively, listed
        # explicitly to be safe.
        self.buildDependencies["libs/qt6/qtshadertools"] = None
        self.runtimeDependencies["libs/qt/qtbase"] = None
        # Quick, QuickControls2, QuickLayouts and QuickDialogs2 are all
        # part of this one module in Qt6 -- confirmed directly, none of
        # them exist as separate Craft blueprints the way they might on
        # a system package manager.
        self.runtimeDependencies["libs/qt/qtdeclarative"] = None
        self.runtimeDependencies["libs/qt/qtmultimedia"] = None
        self.runtimeDependencies["libs/qt/qtsvg"] = None
        # Seabass's own decoder links FFmpeg's libraries itself
        # (SEABASS_FFMPEG_DECODER, ffmpeg_pcm_source.hpp). They are in the
        # root already, by way of qtmultimedia; named here so that a change
        # in that recipe cannot take them away unnoticed. A published build
        # refuses to configure without them.
        self.runtimeDependencies["libs/ffmpeg"] = None
        self.runtimeDependencies["libs/zlib"] = None
        self.runtimeDependencies["libs/libsdl3"] = None
        self.runtimeDependencies["libs/sqlite"] = None
        # Loaded via LoadLibrary/dlopen at runtime, never linked (see
        # sqlcipher_dyn.hpp in Seabass's own source for why) -- listed
        # as a runtime dependency for exactly that reason, so Craft's
        # packaging step still bundles the DLL even though nothing in
        # the CMake build itself links against it.
        # SQLCipher 4, because rekordbox writes that format; Craft's own
        # libs/sqlcipher is 3.4.2, which cannot read it (see
        # craft-blueprint/libs/sqlcipher4).
        self.runtimeDependencies["libs/sqlcipher4"] = None
        # Optional: Seabass's own CMakeLists.txt falls back to
        # application::NullTrackMetadataProbe when TagLib isn't found.
        self.runtimeDependencies["libs/taglib"] = None
        if _platform().isLinux:
            # The AppImage cannot use the system's Plasma integration, so it
            # carries KDE's desktop style itself -- the look the app has on a
            # Plasma desktop. The app selects it there when APPIMAGE is set
            # (see src/gui/linux_desktop.hpp). Same set NeoChat, Tokodon and
            # Marknote bundle.
            self.runtimeDependencies["kde/frameworks/tier3/qqc2-desktop-style"] = None
            self.runtimeDependencies["kde/plasma/breeze"] = None
            self.runtimeDependencies["kde/frameworks/tier1/breeze-icons"] = None


from Package.CMakePackageBase import CMakePackageBase


class Package(CMakePackageBase):
    def __init__(self, **kwargs):
        super().__init__(**kwargs)
        # CMakePackageBase passes -DBUILD_TESTING=ON by default, which
        # reaches libdjinterop's own vendored CMakeLists.txt (a git
        # submodule) too -- its test suite needs Boost.Filesystem, and
        # Craft only provides the Boost headers, not the compiled
        # library. Confirmed directly: configure failed on exactly this
        # ("libdjinterop's test suite needs Boost.Filesystem..."), and
        # Seabass's own CMakeLists.txt documents this exact flag for it.
        # SEABASS_TESTS=OFF alongside it for the same reason one level
        # up: a packaged release build has no use for building Seabass's
        # own ~90 test binaries either.
        self.subinfo.options.configure.args += ["-DSEABASS_TESTS=OFF", "-DSEABASS_LIBDJINTEROP_TESTS=OFF"]
        # A Craft build is always a package to hand out. For a dev build
        # that is what makes it check for updates as a test build does,
        # where one from a working tree never checks.
        self.subinfo.options.configure.args += ["-DSEABASS_PUBLISHED_BUILD=ON"]
        # Joysticks and gamepads in the game: SDL3 from Craft (libs/libsdl3,
        # a pinned version and checksum), the same 3.4.16 the Linux tarball
        # builds. ON, and this is a published build, so a build machine without
        # SDL3 fails at configure (CMakeLists.txt) instead of making a
        # keyboard-only package that says nothing.
        self.subinfo.options.configure.args += ["-DSEABASS_SDL3=ON"]
        # The channel the app reports and checks for updates on, which
        # CMake defaults to "dev". The rule is tools/release-version.sh's
        # (one place, with a test): a release tag names it,
        # releases/<channel>/X.Y.Z; a Seabass/X.Y branch takes it from the
        # version (X.Y.9 and up beta, otherwise stable); anything else is
        # "dev"; SEABASS_RELEASE_CHANNEL overrides on a branch, which is
        # how the universal .dmg is made by hand (docs/releasing.md). CI
        # hands the ref to Craft as CI_COMMIT_TAG and CI_COMMIT_BRANCH.
        # A "dev" package is published (above), so it checks for updates as
        # a test build does.
        channel = self._channelFromRef()
        if channel in ("alpha", "beta", "stable"):
            self.subinfo.options.configure.args += [f"-DSEABASS_RELEASE_CHANNEL={channel}"]

    def _channelFromRef(self):
        """The build channel from the ref. The same rule as
        seabass_channel_from_ref in tools/release-version.sh, written out
        here because a Windows Craft VM has no usable bash: a release tag
        wins, else a valid SEABASS_RELEASE_CHANNEL, else a Seabass/*
        branch (X.Y.9 and up is beta, otherwise stable), else dev."""
        env = os.environ
        tag = env.get("CI_COMMIT_TAG", "")
        branch = env.get("CI_COMMIT_BRANCH", "")
        explicit = env.get("SEABASS_RELEASE_CHANNEL", "")
        channel = "dev"
        if tag.startswith("releases/"):
            channel = tag.split("/")[1]
        elif explicit in ("dev", "alpha", "beta", "stable"):
            channel = explicit
        else:
            if explicit:
                CraftCore.log.warning(f"seabass: SEABASS_RELEASE_CHANNEL={explicit} ignored: expected dev, alpha, beta or stable")
            if branch.startswith("Seabass/"):
                cmake = Path(self.sourceDir()) / "CMakeLists.txt"
                found = re.search(r"^project\(seabass VERSION ([0-9][0-9.]*)", cmake.read_text(encoding="utf-8"), re.M) if cmake.is_file() else None
                if found:
                    patch = found.group(1).split(".")[-1]
                    channel = "beta" if patch.isdigit() and int(patch) >= 9 else "stable"
                else:
                    CraftCore.log.warning("seabass: no project(seabass VERSION X.Y.Z in CMakeLists.txt, channel dev")
        CraftCore.log.info(f"seabass: release channel {channel} (tag '{tag}', branch '{branch}')")
        return channel

    def preArchive(self):
        # libOpenGL.so.0, which every Qt library here is linked to. linuxdeploy
        # leaves it out on purpose, as something every desktop has, but
        # Ubuntu 26.04's desktop does not install it and the AppImage did not
        # start there.
        # Not a copy of this machine's: libOpenGL only works with the
        # libGLdispatch of its own version, and that one stays the system's.
        # With AlmaLinux's copy Qt could not read the OpenGL version. So an
        # empty library of that name, which brings in the system's libGL.so.1:
        # the same functions are in there. -nostdlib: it needs no glibc.
        # An AppImage without it is not made at all.
        if _platform().isLinux:
            target = Path(self.archiveDir()) / "lib/libOpenGL.so.0"
            utils.createDir(target.parent)
            return utils.system(
                ["gcc", "-shared", "-nostdlib", "-x", "c", "/dev/null", "-Wl,-soname,libOpenGL.so.0"]
                + ["-Wl,--no-as-needed", "-l:libGL.so.1", "-o", str(target)]
            )
        return True

    def createPackage(self):
        # Keep the two real entry points; drop whatever else CMake put
        # in bin/ (test binaries, etc.) out of the packaged installer.
        self.addExecutableFilter(r"(bin|libexec)/(?!(seabass|seabass-cli)).*")
        if _platform().isMacOS:
            self.blacklist_file.append(self.blueprintDir() / "blacklist_mac.txt")
        if _platform().isWindows:
            # The Start menu entries. Craft's NSIS installer makes none
            # unless it is told which executable to point at, and without
            # one the app could only be found by digging bin\seabass.exe
            # out of the install folder (Bart, testing the 0.8 installer).
            # The icon is the one built into the .exe
            # (src/gui/win/app_icon.rc). The uninstaller sits beside it,
            # as it does for most Windows apps; the template's uninstall
            # removes the whole Start menu folder.
            # The installer's own icon, which NSIS also installs beside the
            # program and names as the icon of Seabass's entry in Windows'
            # Apps list. Craft falls back to its own craft.ico without
            # this, so setup.exe and that entry wore Craft's logo (0.7.13).
            # The same .ico the .exe is built with.
            self.defines["icon"] = self.sourceDir() / "src" / "gui" / "win" / "app_icon.ico"
            self.defines["shortcuts"] = [
                {"name": "Seabass", "target": "bin/seabass.exe", "description": self.subinfo.description},
                {"name": "Uninstall Seabass", "target": "uninstall.exe"},
            ]
            # A desktop shortcut too, as a choice on the installer's
            # components page: ticked, so a plain Next-Next-Install gets
            # one, and untickable for whoever does not want it. Same
            # sections as KDE Connect's and LabPlot's installers use.
            self.defines["sections"] = r"""
                Section "Desktop shortcut"
                    CreateShortCut "$DESKTOP\Seabass.lnk" "$INSTDIR\bin\seabass.exe"
                SectionEnd
                """
            # The template's uninstall removes the program, its Start menu
            # folder and its registry entries; these remove what Seabass
            # itself leaves behind, so an uninstall is a clean one. Qt's
            # caches always go. The app's own state -- its settings,
            # QSettings("seabass", "seabass") in HKCU\Software\seabass, and
            # Qt's AppDataLocation for that name (stick history, edit
            # locks) -- goes too, except when the uninstall is silent: that
            # is how the installer clears out the previous version before
            # an upgrade (the template's ExecWait ... /S), and an upgrade
            # keeps the user's settings.
            #
            # ~\Seabass is never touched: it is the user's own, their
            # library backups and metadata, in a folder with the app's name
            # on it (infrastructure/paths/seabass_paths.cpp's localRoot()).
            #
            # $DESKTOP and $LOCALAPPDATA follow the install mode: an
            # all-users install made its desktop shortcut on the public
            # desktop, but Seabass keeps its state per user, under the
            # user's own $LOCALAPPDATA -- hence SetShellVarContext current
            # after the shortcut is gone.
            self.defines["un_sections"] = r"""
                Section "Un.Remove desktop shortcut"
                    Delete "$DESKTOP\Seabass.lnk"
                SectionEnd
                Section "Un.Remove Seabass's own files"
                    SetShellVarContext current
                    RMDir /r "$LOCALAPPDATA\seabass\cache"
                    ${IfNot} ${Silent}
                        RMDir /r "$LOCALAPPDATA\seabass"
                        DeleteRegKey HKCU "Software\seabass"
                    ${EndIf}
                    ; Gone if the cache was all there was in it.
                    RMDir "$LOCALAPPDATA\seabass"
                SectionEnd
                """
            # "Start Seabass" on the installer's last page, ticked: the
            # template has no such option, and @{nsis_include} is the one
            # place a blueprint gets to write before the pages are laid
            # out. Craft's default for that slot is the !addincludedir that
            # @{nsis_include_internal} already writes for the stock script.
            #
            # Started through explorer.exe rather than Exec'd: the
            # installer runs elevated (MULTIUSER_EXECUTIONLEVEL Highest),
            # and Seabass started from it directly would run as
            # administrator, with its settings and files written under
            # those rights. Explorer starts it as the signed-in user.
            self.defines["nsis_include"] = r"""
                !define MUI_FINISHPAGE_RUN
                !define MUI_FINISHPAGE_RUN_TEXT "Start Seabass"
                !define MUI_FINISHPAGE_RUN_FUNCTION StartSeabass
                Function StartSeabass
                    Exec '"$WINDIR\explorer.exe" "$INSTDIR\bin\seabass.exe"'
                FunctionEnd
                """
        return CMakePackageBase.createPackage(self)
