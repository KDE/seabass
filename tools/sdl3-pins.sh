# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# Sourced, not run: the SDL3 that a package of Seabass carries inside its
# own programs, for the built-in game's joysticks and gamepads
# (src/gui/game_controller.cpp). One description for every package that
# builds its own (tools/linux-static-sdl3.sh, tools/macos-monterey-dmg.sh).
# The Craft packages (Windows, AppImage) take libs/libsdl3 from
# craft-blueprints-kde instead, which pins the same version and checksum;
# when this changes, check that blueprint still says the same.
#
# Why a package builds its own: a distribution's SDL3 changes its library
# name and its minimum version between releases (Ubuntu 24.04 has none in
# the archive, 26.04 has 3.2), so a program linked to the build image's
# would not start on the next one. Linked in, there is nothing to find at
# run time.
#
# What it is: static, and the joystick and gamepad part of SDL3 only.
# No video, no audio, no rendering, no camera, no GPU, no dialogs (SDL
# still compiles its do-nothing dummy drivers): the game draws through Qt,
# and a second library opening windows or sound devices of its own in the
# same process is the one thing it must not do.
# Linux and macOS read the devices themselves (evdev, IOKit); libudev is
# opened at run time if it is there and the program works without it.
# zlib licence, shipped beside the programs as sdl3-LICENSE.txt.
sdl3_version="3.4.16"
sdl3_url="https://github.com/libsdl-org/SDL/releases/download/release-${sdl3_version}/SDL3-${sdl3_version}.tar.gz"
sdl3_sha256="7322236cd12090c3eb40b9728be4d49c76f66ad17d04369584d4ecad5cf77c68"
# SDL3's own CMake switches, for every static build of it.
sdl3_build_args=(
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON
    -DSDL_SHARED=OFF -DSDL_STATIC=ON
    -DSDL_TESTS=OFF -DSDL_TEST_LIBRARY=OFF -DSDL_EXAMPLES=OFF
    -DSDL_INSTALL_DOCS=OFF -DSDL_DISABLE_INSTALL_DOCS=ON
    -DSDL_VIDEO=OFF -DSDL_AUDIO=OFF -DSDL_RENDER=OFF -DSDL_CAMERA=OFF
    -DSDL_GPU=OFF -DSDL_DIALOG=OFF -DSDL_TRAY=OFF
    -DSDL_JOYSTICK=ON -DSDL_HAPTIC=ON -DSDL_HIDAPI=ON
)
