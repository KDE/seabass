# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: BSD-2-Clause

cmake_minimum_required(VERSION 3.16)
# C, not just CXX - libdjinterop's bundled SQLite/date fallback (used
# when cross-compiling, see the WIN32 branch below) is plain C
# (sqlite3.c). Declaring it here at the top level, rather than relying on
# a subdirectory's own project() call to add it implicitly, avoids a real
# cross-compile gotcha hit while adding Windows support: enabling C only
# from within third_party/libdjinterop's own project() call left
# CMAKE_C_COMPILE_OBJECT unset for the Unix Makefiles generator when
# cross-compiling, breaking the Generate step.
# One version for the whole project, and the only place it is written
# down. A release tag (releases/<channel>/X.Y.Z) has to agree with it --
# tools/release.sh refuses to tag a tree that says something else -- so
# the tag stays a statement about this file rather than a second opinion.
project(seabass VERSION 1.1.8 LANGUAGES CXX C)

# Which shelf this build came off. Set by CI from the release tag; a
# build from a working tree is "dev", and says so in Settings and in the
# version check, because it is not any published release.
set(SEABASS_RELEASE_CHANNEL "dev" CACHE STRING "alpha, beta, stable or dev")
set_property(CACHE SEABASS_RELEASE_CHANNEL PROPERTY STRINGS dev alpha beta stable)

# A package made to be handed out: every place CI packages the app turns
# this on (the Craft blueprint, linux:package, windows:build and
# tools/macos-monterey-dmg.sh). It matters for a "dev" build only. A dev
# package from a Seabass/X.Y pipeline is what testers run, so it checks
# for updates as an alpha or a beta does; a dev build from somebody's
# working tree is no published version and never checks. A tagged build
# is published whatever this says.
option(SEABASS_PUBLISHED_BUILD "A package CI makes to hand out, which checks for updates even as dev" OFF)
if(SEABASS_PUBLISHED_BUILD)
    set(SEABASS_PUBLISHED_BUILD_CXX true)
else()
    set(SEABASS_PUBLISHED_BUILD_CXX false)
endif()

# The commit, for a bug report to be actionable. Not fatal when git is
# absent (a source tarball, a Craft build from an export): the version
# above is what identifies the release, this only sharpens it.
set(SEABASS_GIT_DESCRIBE "")
find_package(Git QUIET)
if(GIT_FOUND AND EXISTS "${CMAKE_SOURCE_DIR}/.git")
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" describe --always --dirty --abbrev=8
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        OUTPUT_VARIABLE SEABASS_GIT_DESCRIBE
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
endif()

configure_file("${CMAKE_SOURCE_DIR}/src/seabass_version.hpp.in"
               "${CMAKE_BINARY_DIR}/generated/seabass_version.hpp" @ONLY)
# The commit gets a header of its own, so a rebuild after the tree moved
# recompiles only the few files that include it. Written here so it
# exists from the first configure on; a dev build also refreshes it at
# build time (seabass_git_describe just below), any other channel keeps
# this configure-time value, which for a release is the tagged commit.
configure_file("${CMAKE_SOURCE_DIR}/src/seabass_commit.hpp.in"
               "${CMAKE_BINARY_DIR}/generated/seabass_commit.hpp" @ONLY)

if(SEABASS_RELEASE_CHANNEL STREQUAL "dev")
    # A dev build directory is configured once and then rebuilt as the
    # working tree moves, so the commit is worked out at build time too,
    # not only at configure time (#320). Always run, but the script
    # writes only when the describe changed, so an unchanged tree
    # rebuilds nothing.
    add_custom_target(seabass_git_describe ALL
        COMMAND "${CMAKE_COMMAND}"
            "-DSEABASS_SOURCE_DIR=${CMAKE_SOURCE_DIR}"
            "-DGIT_EXECUTABLE=${GIT_EXECUTABLE}"
            "-DSEABASS_TEMPLATE=${CMAKE_SOURCE_DIR}/src/seabass_commit.hpp.in"
            "-DSEABASS_OUTPUT_FILE=${CMAKE_BINARY_DIR}/generated/seabass_commit.hpp"
            -P "${CMAKE_SOURCE_DIR}/cmake/write_seabass_commit.cmake"
        BYPRODUCTS "${CMAKE_BINARY_DIR}/generated/seabass_commit.hpp"
        COMMENT "seabass: git describe of the source tree"
        VERBATIM)
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    # MSVC leaves the __cplusplus macro at 199711L regardless of
    # /std:c++<N> unless told otherwise -- a legacy-compatibility default,
    # not a bug -- so every __cplusplus version check anywhere (this
    # project's own code never does one, but vendored third_party/
    # dependencies do, e.g. libdjinterop's config.hpp) sees a C++98
    # compiler even while genuinely compiling as C++23. GCC and Clang
    # report the real value unconditionally, so this has no MINGW
    # counterpart.
    add_compile_options(/Zc:__cplusplus)
    # MSVC's default source-file encoding is the system's own ANSI code
    # page, not UTF-8 (GCC/Clang assume UTF-8 unconditionally, which is
    # why this has no MINGW counterpart either). Every source file in this
    # project is UTF-8, so a non-ASCII byte in a string literal -- an
    # accented name in an SPDX header is a comment and harmless, but
    # path_key_test.cpp's own café/decomposed-form literals are not --
    # gets silently re-decoded through the wrong code page and mangled
    # into a different string before the program ever runs. Confirmed
    # directly: path_key_test failed comparing "café.mp3" against its own
    # decomposed spelling because the *composed* one had already been
    # corrupted into a replacement character at compile time, on a target
    # that (unlike the Qt-linked ones, which get /utf-8 for free from Qt's
    # own CMake integration) had nothing setting the source charset at all.
    add_compile_options(/utf-8)
endif()

# --- vendored dependencies (git submodules under third_party/) ---
#
# .gitmodules itself is intentionally not a tracked file in this repo
# (see .gitignore and scripts/init-submodules.sh for why: KDE Invent,
# our canonical host, rejects any pushed commit containing a file
# literally named .gitmodules). The real submodule config lives in
# cmake/dependency-submodules.txt instead; this step regenerates the
# real .gitmodules from it and initializes the submodules below on
# every configure, so a fresh checkout just works with plain `cmake`.
if(GIT_EXECUTABLE)
    execute_process(
        COMMAND ${CMAKE_COMMAND} -E copy
            ${CMAKE_SOURCE_DIR}/cmake/dependency-submodules.txt
            ${CMAKE_SOURCE_DIR}/.gitmodules
    )
    execute_process(
        COMMAND ${GIT_EXECUTABLE} submodule sync --recursive
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
    execute_process(
        COMMAND ${GIT_EXECUTABLE} submodule update --init --recursive
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        RESULT_VARIABLE _seabass_submodule_result
    )
    if(NOT _seabass_submodule_result EQUAL 0)
        message(FATAL_ERROR "Failed to initialize git submodules -- see scripts/init-submodules.sh")
    endif()
else()
    message(WARNING "git not found -- skipping automatic submodule init; run scripts/init-submodules.sh manually, or ensure third_party/libdjinterop and third_party/kaitai_struct_cpp_stl_runtime are already populated")
endif()

set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_DOC OFF CACHE BOOL "" FORCE)

# libdjinterop ships its own unit tests. We build that library from a
# pinned checkout of its source (third_party/libdjinterop, a submodule)
# rather than linking a system package, and every Engine write in Seabass
# goes through it -- so its suite is coverage of code we ship, and it runs
# with ours. Measured at the pinned 17ea4f70: 14/14.
#
# That is what used to happen, and it was the worst of both: upstream
# gates the test targets on Boost_FOUND alone, never on BUILD_TESTING, so
# with BUILD_TESTING off they were still compiled into `all` while no
# CTestTestfile.cmake was generated for them. Built, so a Boost that is
# headers-only broke `cmake --build` (and on a clean tree took 14 of our
# own tests down with it, unbuilt and reported Not Run); unregistered, so
# they could never pass or fail. See sebasje/seabass#9.
#
# CMAKE_DISABLE_FIND_PACKAGE_Boost is what actually stops them being
# built: upstream's `if (Boost_FOUND)` is the only gate on those targets.
option(SEABASS_LIBDJINTEROP_TESTS "Also build and run libdjinterop's own test suite (needs Boost.Filesystem)" ON)
if(SEABASS_LIBDJINTEROP_TESTS)
    find_package(Boost 1.71.0 QUIET COMPONENTS filesystem system)
    # Boost_FOUND alone is true for a headers-only install, which is the
    # trap upstream falls into; check the components we actually link.
    if(NOT Boost_filesystem_FOUND OR NOT Boost_system_FOUND)
        message(FATAL_ERROR
            "libdjinterop's test suite needs Boost.Filesystem, and only the Boost "
            "headers were found.\n"
            "  Debian/Ubuntu: apt install libboost-filesystem-dev\n"
            "Configure with -DSEABASS_LIBDJINTEROP_TESTS=OFF to build without "
            "libdjinterop's own tests.")
    endif()
    set(BUILD_TESTING ON CACHE BOOL "" FORCE)
else()
    set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(CMAKE_DISABLE_FIND_PACKAGE_Boost ON)
endif()
if(MSVC OR APPLE)
    # DjInterop keeps its private bundled amalgamation under MSVC, for the
    # vcpkg dllimport reason explained at SQLite::SQLite3 below, and on
    # macOS, where the system SQLite is Apple's own build (see the APPLE
    # note at SQLite::SQLite3 below). Everywhere else, MSYS2 included, it
    # uses the same system SQLite3 as the rest of the build: a second
    # copy of every sqlite3_* symbol in one executable makes the link order-dependent, and some targets then fail with
    # "multiple definition of `sqlite3_finalize'".
    set(SYSTEM_SQLITE OFF CACHE BOOL "" FORCE)
    # And every target here and below reads that amalgamation's sqlite3.h,
    # whatever else is on its include path. A target that links ZLIB::ZLIB
    # (or anything else from a prefix that also holds an SQLite built as a
    # DLL: Craft's, vcpkg's) has that prefix's include directory on its
    # path, and where it came before the amalgamation's, <sqlite3.h> was
    # the DLL's header and every sqlite3_* call became a reference to
    # __imp_sqlite3_*. Nothing defines those, and a reference to them
    # does not pull sqlite3.c's object out of a static library either:
    # engine_sample_rates_test failed to link that way on KDE's MSVC CI
    # image, with 634 unresolved __imp_sqlite3_* lines (pipeline
    # 1418408). BEFORE, and not SYSTEM, so it precedes every imported
    # target's include directory.
    include_directories(BEFORE third_party/libdjinterop/ext/sqlite-amalgamation)
endif()
add_subdirectory(third_party/libdjinterop)
# Its connections wait for a lock, as Seabass's own do (the header says why).
set(seabass_djinterop_open_hook "${CMAKE_CURRENT_SOURCE_DIR}/src/infrastructure/engine/djinterop_open_hook.hpp")
if(MSVC)
    target_compile_options(DjInterop PRIVATE
        "$<$<COMPILE_LANGUAGE:CXX>:SHELL:/FI\"${seabass_djinterop_open_hook}\">")
else()
    target_compile_options(DjInterop PRIVATE
        "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include \"${seabass_djinterop_open_hook}\">")
endif()

# System SQLite3, already required to build libdjinterop (Engine's
# library format is itself SQLite), so LocalCueStore reuses it rather
# than vendoring a JSON library for the same job. seabass_core itself
# doesn't use this on MSVC (it compiles libdjinterop's bundled
# amalgamation directly instead, see the MSVC branch below). This
# find_package call runs so local_cue_store_test (which links
# SQLite::SQLite3 directly, see tests/ below) has something to link
# against on Windows too. MSYS2's UCRT64 environment ships a real
# sqlite3 package with proper find_package support, unlike the old
# Ubuntu-hosted mingw cross-compile setup this project used before.
#
# MSVC does not take this path at all. vcpkg's sqlite3 port builds a
# DLL by default, so its headers declare every sqlite3_* symbol
# __declspec(dllimport) -- and vcpkg's toolchain file adds its
# installed/include directory to every target's search path globally,
# ahead of libdjinterop's own PRIVATE include of its bundled amalgamation
# for angle-bracket includes. libdjinterop's own .cpp files (via
# sqlite_modern_cpp.h) see vcpkg's dllimport declarations while the
# amalgamation's sqlite3.c -- compiled straight into DjInterop's own
# target because SYSTEM_SQLITE is OFF above -- defines those same
# symbols as plain (non-dllimport) exports, so the two disagree and
# djinterop.lib's own internal calls fail to link with "unresolved
# external symbol __imp_sqlite3_*" in any executable that links it.
# Compiling the same amalgamation source again here, into a target of
# our own aliased as SQLite::SQLite3, sidesteps vcpkg's sqlite3 (and
# its conflicting header) for every consumer without touching the
# pinned third_party/libdjinterop submodule.
#
# macOS takes the same path, for a different reason. Apple ships its
# own modified build of SQLite in /usr/lib (the amalgamation also
# defaults ENABLE_LOCKING_STYLE to 1 on Apple, so that flag is not the
# difference; Apple's other changes are), and in it a
# connection opened SQLITE_OPEN_READONLY that holds a read transaction
# makes a read-write connection in the same process fail at once with
# SQLITE_IOERR_LOCK ("disk I/O error") instead of waiting for the lock
# and getting SQLITE_BUSY. Every page of Seabass reads a stick's m.db
# read-only, and a save writes it: on Apple's build the save failed
# whenever a read was under way (engine_write_waits_test showed it,
# and a plain two-connection C program against /usr/lib/libsqlite3
# reproduces it; the same program against a stock SQLite waits and
# gets BUSY). Apple's build also spills no page before its own
# cache_spill default of 20000, which is only a difference, not a
# fault. The amalgamation is stock SQLite, compiled as C into the
# build, so the .dmg carries the SQLite that was tested and links
# nothing from /usr/lib/libsqlite3. SQLCipher is never linked, only
# loaded at run time for exportLibrary.db (sqlcipher_dyn.hpp), so no
# file is opened through two SQLite libraries in one process.
if(MSVC OR APPLE)
    # Apple's own libsqlite3 checkpoints a WAL with F_FULLFSYNC
    # (DEFAULT_CKPTFULLFSYNC); the amalgamation does not unless told to.
    # Only WAL checkpoints are affected, and only on Apple.
    set(SEABASS_SQLITE_DEFINITIONS SQLITE_OMIT_LOAD_EXTENSION)
    if(APPLE)
        list(APPEND SEABASS_SQLITE_DEFINITIONS SQLITE_DEFAULT_CKPTFULLFSYNC=1)
    endif()
    add_library(seabass_sqlite3_amalgamation STATIC
        third_party/libdjinterop/ext/sqlite-amalgamation/sqlite3.c)
    target_include_directories(seabass_sqlite3_amalgamation SYSTEM PUBLIC
        third_party/libdjinterop/ext/sqlite-amalgamation)
    target_compile_definitions(seabass_sqlite3_amalgamation PUBLIC ${SEABASS_SQLITE_DEFINITIONS})
    add_library(SQLite::SQLite3 ALIAS seabass_sqlite3_amalgamation)
else()
    find_package(SQLite3 REQUIRED)
endif()

# A test that does not run is a failure, so a missing test dependency
# stops the configure rather than quietly subtracting a target or turning
# a test into a skip. SEABASS_TESTS=OFF is the one way to build without
# the suite, and it is recorded in CMakeCache.txt -- the exception is
# always somebody's stated choice, never an accident of what happened to
# be installed on the machine. The storm lane is the other stated choice:
# minutes of seeded walks that belong to a nightly or a hunt, not to every
# ctest, so it is registered only when asked for (docs/testing.md "The
# storm"). SEABASS_QML_TESTS=OFF is a third: the C++ tests without the
# QML suite, for a pipeline whose QML lane runs elsewhere. The suite's
# harness, seabass_qml_tests, compiles the whole GUI a second time with
# its QML module, so a build that will not run it should not pay for it.
option(SEABASS_GUI "Build the Qt GUI (requires Qt6)" ON)
option(SEABASS_TESTS "Build and run the test suite" ON)
# For the Linux tarball, which runs with the distribution's Qt. QML compiled
# to C++ uses symbols private to the Qt it was built with, and openSUSE's
# refuses the program for them.
option(SEABASS_QML_BYTECODE_ONLY "Compile the app's QML to bytecode, not to C++" OFF)
# Tier 2 test data, fetched on request: SEABASS_FETCH_FIXTURES and
# SEABASS_REAL_ANALYSIS_FIXTURE, see the file.
include(cmake/SeabassFixtures.cmake)
option(SEABASS_QML_TESTS "Build seabass_qml_tests and register the QML suite (tests/qml, qml-shader, qml-storm); needs SEABASS_TESTS and SEABASS_GUI" ON)
option(SEABASS_STORM_TESTS "Also register the storm lane (tests/qml-storm) with ctest; minutes long, for nightlies and hunts" OFF)

# System zlib, used to compress local cue-backup snapshots and full
# metadata backups before they hit disk (see infrastructure/compression/).
find_package(ZLIB REQUIRED)

# Independent ZIP implementations for the stick-backup cross-validation
# test (tests/backup_archive_crossvalidation_test.cpp). Required, not
# optional: that test is the only thing stopping a writer and a reader
# with the same author agreeing with each other and both disagreeing with
# the ZIP specification, and it can only do that against implementations
# that share no code with ours. Absent, it used to exit 77 and count as a
# pass -- a green line that had validated nothing.
#
# SEABASS_REQUIRE_ZIP_TOOLS=OFF is for a machine whose packages are not
# ours to choose, which is KDE's CI images: of unzip and 7z, the
# openSUSE one has no 7z, the Kubuntu one has neither and the Windows one
# has no unzip (pipeline 1418373). Python's zipfile stays required there,
# so the archive is never graded by our own reader alone; the unzip and
# 7z cases run where the tool is and say so where it is not, and this
# file prints which at configure time. Everywhere else the default
# stands, and tools/pre-push-check.sh runs all three.
option(SEABASS_REQUIRE_ZIP_TOOLS "Refuse to configure the tests without unzip and 7z (python3 is required either way)" ON)
find_package(Python3 COMPONENTS Interpreter QUIET)
find_program(UNZIP_EXECUTABLE unzip)
find_program(SEVENZIP_EXECUTABLE NAMES 7z 7zz 7za)
if(SEABASS_TESTS)
    set(_seabass_missing_zip_tools "")
    set(_seabass_absent_zip_tools "")
    if(NOT Python3_Interpreter_FOUND)
        list(APPEND _seabass_missing_zip_tools "python3 (Debian/Ubuntu: python3)")
    endif()
    if(NOT UNZIP_EXECUTABLE)
        list(APPEND _seabass_absent_zip_tools "unzip (Debian/Ubuntu: unzip)")
    endif()
    if(NOT SEVENZIP_EXECUTABLE)
        list(APPEND _seabass_absent_zip_tools "7z (Debian/Ubuntu: p7zip-full)")
    endif()
    if(SEABASS_REQUIRE_ZIP_TOOLS)
        list(APPEND _seabass_missing_zip_tools ${_seabass_absent_zip_tools})
    elseif(_seabass_absent_zip_tools)
        list(JOIN _seabass_absent_zip_tools ", " _seabass_absent_zip_tools_text)
        message(WARNING
            "backup_archive_crossvalidation_test will check our archives against "
            "Python's zipfile but NOT against: ${_seabass_absent_zip_tools_text}. "
            "SEABASS_REQUIRE_ZIP_TOOLS is OFF, so this is allowed.")
    endif()
    if(_seabass_missing_zip_tools)
        list(JOIN _seabass_missing_zip_tools "\n    " _seabass_missing_zip_tools_text)
        message(FATAL_ERROR
            "backup_archive_crossvalidation_test needs independent ZIP "
            "implementations to check our archives against, and these are "
            "missing:\n    ${_seabass_missing_zip_tools_text}\n"
            "To build without any tests at all, configure with -DSEABASS_TESTS=OFF.")
    endif()
endif()

# mkfs.fat and fsck.fat for damage_filesystem_test, which holds the hidden
# damage-filesystem command to "eight bytes and no others". The test
# always runs against a FAT32 volume committed under tests/fixtures, so it
# has nothing to skip on; with these it also damages a volume this
# machine's own mkfs.fat lays out, and has fsck.fat confirm both that the
# damage is seen and that it can be repaired, which is the reason for
# choosing this damage. It used to look the tools up on PATH when it ran
# and exit 77 without them, and both CI Linux jobs recorded it "Skipped"
# (pipeline 1419600).
#
# Required on Linux, where the command exists and the repair it serves is
# run. SEABASS_REQUIRE_FAT_TOOLS=OFF is for a machine without dosfstools
# whose packages are not ours to choose; no CI job needs it today. On
# other systems the default is OFF because the command is Linux only.
# mcopy (mtools) is used when it is here, to put files into the fresh
# volume, and never required: the committed volume has files in it.
#
# Found here rather than by the test because distributions keep them in
# /usr/sbin, which is not on every user's PATH; find_program looks there
# regardless. That was the whole of the skip on KDE's openSUSE image: it
# has both tools and runs its jobs without /usr/sbin on PATH.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(_seabass_require_fat_tools_default ON)
else()
    set(_seabass_require_fat_tools_default OFF)
endif()
option(SEABASS_REQUIRE_FAT_TOOLS "Refuse to configure the tests without mkfs.fat and fsck.fat"
    ${_seabass_require_fat_tools_default})
find_program(MKFS_FAT_EXECUTABLE NAMES mkfs.fat mkfs.vfat)
find_program(FSCK_FAT_EXECUTABLE NAMES fsck.fat fsck.vfat)
find_program(MCOPY_EXECUTABLE mcopy)
if(SEABASS_TESTS AND NOT WIN32)
    set(_seabass_absent_fat_tools "")
    if(NOT MKFS_FAT_EXECUTABLE)
        list(APPEND _seabass_absent_fat_tools "mkfs.fat")
    endif()
    if(NOT FSCK_FAT_EXECUTABLE)
        list(APPEND _seabass_absent_fat_tools "fsck.fat")
    endif()
    if(_seabass_absent_fat_tools)
        list(JOIN _seabass_absent_fat_tools ", " _seabass_absent_fat_tools_text)
        if(SEABASS_REQUIRE_FAT_TOOLS)
            message(FATAL_ERROR
                "damage_filesystem_test needs mkfs.fat and fsck.fat (Debian/Ubuntu "
                "and openSUSE: dosfstools) to damage a FAT32 volume made on this "
                "machine and have fsck confirm it can be repaired, and these are "
                "missing: ${_seabass_absent_fat_tools_text}\n"
                "To build without any tests at all, configure with -DSEABASS_TESTS=OFF.")
        else()
            message(WARNING
                "damage_filesystem_test will damage the committed FAT32 volume "
                "and compare every byte, but NOT make a volume with this "
                "machine's mkfs.fat or have fsck.fat confirm the repair where "
                "the tool is missing. Missing: ${_seabass_absent_fat_tools_text}. "
                "SEABASS_REQUIRE_FAT_TOOLS is OFF, so this is allowed.")
        endif()
    endif()
    if(MKFS_FAT_EXECUTABLE AND NOT MCOPY_EXECUTABLE)
        message(STATUS "damage_filesystem_test: no mcopy (mtools), so the volume it makes here stays empty")
    endif()
endif()

# Only needed by stick_write_lock_test, which spawns a real std::thread to
# prove StickWriteLock actually excludes a concurrent locker.
find_package(Threads REQUIRED)

# TagLib: reads artist/title/duration/bitrate straight out of an audio
# file, for files no catalog references and for catalog rows that left
# fields empty. Required: every package build ships it (Craft's
# libs/taglib, MSYS2, Linux), and a build without it tests an app nobody
# ships -- every caller quietly falls back to NullTrackMetadataProbe,
# and code only a TagLib-less build compiles goes unbuilt everywhere.
#
# find_package(TagLib) only works with TagLib 2.x, which ships a CMake
# config; 1.x (what Debian/Ubuntu's libtag1-dev and MSYS2's
# mingw-w64-ucrt-x86_64-taglib still provide) ships only taglib.pc. The
# CMake config is tried first: TagLib 2.x's own taglib.pc hardcodes
# "-lz" in its Libs line regardless of platform, which pkg-config turns
# into a bare "z" library search -- fine on MSYS2/Linux where a libz.a
# or -lz-compatible zlib exists, but a link error on MSVC/Craft, whose
# zlib import library is named zlib.lib. find_package(TagLib) uses the
# CMake-exported TagLib::tag target instead, which has no such bug.
find_package(TagLib QUIET)
if(NOT TARGET TagLib::tag)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(TAGLIB QUIET IMPORTED_TARGET taglib)
    endif()
endif()
if(NOT TARGET TagLib::tag AND NOT TAGLIB_FOUND)
    message(FATAL_ERROR
        "TagLib not found (neither TagLib 2.x's CMake config nor taglib.pc).\n"
        "  Debian/Ubuntu: apt install libtag1-dev pkg-config\n"
        "  Fedora:        dnf install taglib-devel\n"
        "  MSYS2/UCRT64:  pacman -S mingw-w64-ucrt-x86_64-taglib\n"
        "  vcpkg (MSVC):  vcpkg install taglib:x64-windows\n"
        "  macOS:         brew install taglib")
endif()

add_library(kaitai_cpp_stl_runtime STATIC
    third_party/kaitai_struct_cpp_stl_runtime/kaitai/kaitaistream.cpp
)
target_include_directories(kaitai_cpp_stl_runtime PUBLIC
    third_party/kaitai_struct_cpp_stl_runtime
)
target_compile_definitions(kaitai_cpp_stl_runtime PUBLIC KS_STR_ENCODING_ICONV)
# Optimised even in a Debug build: the generated parsers and this runtime
# are the whole cost of reading a stick's analysis files, and at -O0 that
# read took 6 s of CPU on a 1161-track stick against 0.2 s optimised
# (measured 2026-09-26). Nobody steps through generated code; the reader
# that calls it stays at the build's own level.
set(SEABASS_PARSER_DEBUG_OPTIMISE "$<$<AND:$<CONFIG:Debug>,$<CXX_COMPILER_ID:GNU,Clang,AppleClang>>:-O2>")
target_compile_options(kaitai_cpp_stl_runtime PRIVATE "${SEABASS_PARSER_DEBUG_OPTIMISE}")
if(WIN32)
    # Neither mingw-w64 nor MSVC ship <endian.h> or <byteswap.h>
    # (Linux/BSD-only) -- see third_party/mingw-compat/endian.h for the
    # full explanation (the name predates MSVC support; the shim itself
    # is not mingw-specific). Only this one target needs it (the only
    # place that source file's platform-detection preamble is compiled),
    # and PRIVATE so it doesn't leak onto anything else's include path.
    target_include_directories(kaitai_cpp_stl_runtime PRIVATE third_party/mingw-compat)
endif()
if(MINGW)
    # win-iconv-mingw-w64-dev's iconv() declares its second parameter
    # `const char **` by default (POSIX-2008 style); kaitaistream.cpp
    # (written against glibc's non-const `char **`) passes a plain
    # `char**`, which C++ refuses to implicitly convert. This empties
    # win-iconv's own WINICONV_CONST macro (its documented escape hatch
    # for exactly this) to match glibc's signature instead.
    target_compile_definitions(kaitai_cpp_stl_runtime PRIVATE WINICONV_CONST=)
    # win-iconv-mingw-w64-dev ships iconv.h but (unlike glibc) needs
    # explicitly linking - PUBLIC so it also reaches whatever links this
    # static library's .a (seabass-cli.exe's final link), not just this
    # target's own compilation. Bare "iconv" resolves to libiconv.dll.a
    # (the *import* library for iconv.dll) by mingw ld's default
    # preference, silently making the exe depend on iconv.dll at runtime
    # instead of bundling it - find_library forces the real static
    # libiconv.a instead, for a self-contained portable exe.
    find_library(WIN_ICONV_STATIC_LIB NAMES libiconv.a PATHS /usr/x86_64-w64-mingw32/lib REQUIRED)
    target_link_libraries(kaitai_cpp_stl_runtime PUBLIC ${WIN_ICONV_STATIC_LIB})
elseif(APPLE)
    # macOS ships iconv as its own libiconv rather than inside libc as
    # glibc does, so it has to be linked explicitly.
    find_package(Iconv REQUIRED)
    target_link_libraries(kaitai_cpp_stl_runtime PUBLIC Iconv::Iconv)
elseif(MSVC)
    # MSVC has no iconv() at all (no POSIX C runtime layer providing
    # one), unlike mingw-w64's win-iconv above. libiconv itself (e.g.
    # vcpkg's `libiconv` port) is the direct substitute and needs no
    # source change -- kaitaistream.cpp's `char**` call matches libiconv's
    # own (non-const) signature already, so WINICONV_CONST is a
    # win-iconv-specific escape hatch this branch never needs.
    find_package(Iconv REQUIRED)
    target_link_libraries(kaitai_cpp_stl_runtime PUBLIC Iconv::Iconv)
endif()

# --- rekordbox format parser, generated from specs/*.ksy (see specs/README.md) ---

add_library(rekordbox_format STATIC
    src/infrastructure/rekordbox/generated/rekordbox_pdb.cpp
    src/infrastructure/rekordbox/generated/rekordbox_anlz.cpp
)
target_include_directories(rekordbox_format PUBLIC
    src/infrastructure/rekordbox/generated
)
target_link_libraries(rekordbox_format PUBLIC kaitai_cpp_stl_runtime)
target_compile_options(rekordbox_format PRIVATE "${SEABASS_PARSER_DEBUG_OPTIMISE}")

# --- seabass_core: domain -> application -> infrastructure, shared by ---
# --- both the CLI (src/cli/) and the Qt GUI (src/gui/) composition roots ---

# Standalone drive-measurement library, no Qt and nothing else from this
# tree: src/storageprobe/README.md says how to lift it into another
# project. seabass_core links it; the DJ workload lives in domain/.
add_library(storageprobe STATIC
    src/storageprobe/read_probe.cpp
    src/storageprobe/surface_check.cpp
    src/storageprobe/write_probe.cpp
    src/storageprobe/workload.cpp
    src/storageprobe/walk_tree.cpp
)
target_include_directories(storageprobe PUBLIC src)
target_compile_features(storageprobe PUBLIC cxx_std_17)

# The analysis of a track's audio (beat grid, key, waveform): a library
# of its own with its own build file, C++20 and the standard library and
# nothing from this tree, so another project can carry the directory as
# it is (lib/musicanalyze/README.md). The domain's types for a beat and
# for what an analysis found are its types (domain/beat_grid.hpp,
# domain/audio_analysis.hpp), so whatever includes those needs it. Its
# own test runs with this suite: testing is switched on here already,
# before the directory is read, or its test would not be registered.
# (Registered in its directory and not in this one, it gets none of what
# the end of this file gives every test here: no home of its own and no
# -UNDEBUG. It writes nothing and uses no assert().)
set(MUSICANALYZE_TESTS ${SEABASS_TESTS})
if(SEABASS_TESTS)
    enable_testing()
endif()
add_subdirectory(lib/musicanalyze)

# The MP3 lead-in (#50): the model in domain/ and the reader that fills
# it, with nothing else from this tree, so seabass_taglib's metadata
# probe can read a lead-in without pulling in the whole core.
add_library(seabass_mp3_lead_in STATIC
    src/domain/mp3_lead_in.cpp
    src/infrastructure/audio/mp3_lead_in_reader.cpp
)
target_include_directories(seabass_mp3_lead_in PUBLIC src)

add_library(seabass_core STATIC
    src/domain/audio_levels.cpp
    src/domain/beat_grid.cpp
    src/domain/beat_grid_comparison.cpp
    src/domain/camelot_key.cpp
    src/domain/engine_overview.cpp
    src/domain/hidden_engine_cues.cpp
    src/domain/playlist_order.cpp
    src/domain/playlist_sync.cpp
    src/domain/playlist_tree_order.cpp
    src/domain/tracks_in_no_playlist.cpp
    src/domain/cue_beat_alignment.cpp
    src/domain/cue_origins.cpp
    src/domain/playlist_tracks_deletion.cpp
    src/domain/onelibrary_cue_table.cpp
    src/domain/playlist_diff.cpp
    src/domain/rekordbox_baseline.cpp
    src/domain/playlists_renamed_here.cpp
    src/domain/engine_update_planning.cpp
    src/domain/cross_source_sync_conflict.cpp
    src/domain/disk_usage.cpp
    src/domain/duplicate_cleanup.cpp
    src/domain/library_fingerprint.cpp
    src/application/backup_stick_note.cpp
    src/application/catalog_digest.cpp
    src/application/library_file_name.cpp
    src/application/phased_progress.cpp
    src/application/use_cases/advise_stick_backup.cpp
    src/domain/duplicate_cue_consolidation.cpp
    src/domain/duplicate_cue_shift.cpp
    src/domain/my_tags.cpp
    src/domain/engine_tag_tree.cpp
    src/domain/engine_tag_planning.cpp
    src/domain/filesystem_compatibility.cpp
    src/domain/fuzzy_matcher.cpp
    src/domain/clustered_cue.cpp
    src/domain/junk_cue.cpp
    src/domain/matching_policy.cpp
    src/infrastructure/audio/playback_timeline.cpp
    src/infrastructure/audio/identical_file_alignment_probe.cpp
    src/domain/rekordbox_xml.cpp
    src/domain/library_consistency.cpp
    src/domain/moved_files.cpp
    src/domain/stick_track_matching.cpp
    src/domain/stick_comparison.cpp
    src/domain/stick_pairing.cpp
    src/application/use_cases/compared_library.cpp
    src/domain/imported_track.cpp
    src/domain/track_import_plan.cpp
    src/domain/playlist_file.cpp
    src/domain/library_statistics.cpp
    src/domain/stick_performance.cpp
    src/domain/stick_trouble.cpp
    src/domain/stick_write_speed.cpp
    src/domain/stick_speed_advice.cpp
    src/domain/stick_speed_series.cpp
    src/domain/local_restore.cpp
    src/domain/metadata_backup_plan.cpp
    src/domain/metadata_merge.cpp
    src/domain/metadata_restore.cpp
    src/domain/engine_cue_translation.cpp
    src/domain/sync_planning.cpp
    src/domain/sync_last_check.cpp
    src/domain/cue_offset_repair.cpp
    src/domain/track_matching.cpp
    src/domain/mix_fit.cpp
    src/domain/track_queries.cpp
    src/domain/track_scope.cpp
    src/domain/usb_filesystem.cpp
    src/application/ports/progress_reporter.cpp
    src/application/use_cases/anonymize_library.cpp
    src/infrastructure/benchmark/stick_performance_probe.cpp
    src/infrastructure/benchmark/stick_surface_check.cpp
    src/infrastructure/benchmark/stick_write_probe.cpp
    src/infrastructure/local/stick_performance_history.cpp
    src/infrastructure/local/stick_trouble_history.cpp
    src/infrastructure/local/stick_write_speed_history.cpp
    src/infrastructure/bulk_write_strategy.cpp
    src/infrastructure/durable_file_write.cpp
    src/infrastructure/file_holders.cpp
    src/infrastructure/stick_file_writer.cpp
    src/infrastructure/track_import/verified_file_copy.cpp
    src/infrastructure/track_import/copy_ahead.cpp
    src/infrastructure/paths/shared_read_stream.cpp
    src/infrastructure/rekordbox/anlz_byte_source.cpp
    src/infrastructure/rekordbox/anlz_source_for_root.cpp
    src/infrastructure/local/browsed_backup_root.cpp
    src/infrastructure/local/browsed_backup_file.cpp
    src/application/use_cases/open_stick_backup.cpp
    src/application/use_cases/manage_stick_backups.cpp
    src/infrastructure/stick_backup/archive_anlz_source.cpp
    src/infrastructure/rekordbox/anlz_analysis_merge.cpp
    src/infrastructure/rekordbox/anlz_salvage.cpp
    src/infrastructure/rekordbox/anlz_scan.cpp
    src/infrastructure/rekordbox/anlz_builder.cpp
    src/infrastructure/rekordbox/anlz_player_stub.cpp
    src/infrastructure/rekordbox/anlz_cue_codec.cpp
    src/infrastructure/rekordbox/anlz_legacy_cue_codec.cpp
    src/infrastructure/rekordbox/anlz_file.cpp
    src/infrastructure/rekordbox/pdb_lookup.cpp
    src/infrastructure/rekordbox/anlz_path_index.cpp
    src/infrastructure/rekordbox/cue_list_check.cpp
    src/infrastructure/rekordbox/legacy_memory_list_audit.cpp
    src/infrastructure/rekordbox/empty_export_pdb.cpp
    src/infrastructure/rekordbox/pdb_row_encoding.cpp
    src/infrastructure/rekordbox/pdb_row_writer.cpp
    src/infrastructure/rekordbox/rekordbox_cleanup_writer.cpp
    src/infrastructure/rekordbox/rekordbox_cue_writer.cpp
    src/infrastructure/rekordbox/rekordbox_xml_writer.cpp
    src/infrastructure/rekordbox/export_ext_tags.cpp
    src/infrastructure/rekordbox/kaitai_rekordbox_reader.cpp
    src/infrastructure/rekordbox/rekordbox_beat_grid_reader.cpp
    src/infrastructure/rekordbox/rekordbox_waveform_reader.cpp
    src/infrastructure/rekordbox/rekordbox_settings_fields.cpp
    src/infrastructure/rekordbox/rekordbox_settings_reader.cpp
    src/infrastructure/rekordbox/rekordbox_settings_writer.cpp
    src/infrastructure/rekordbox/rekordbox_library_anonymizer.cpp
    src/infrastructure/engine/libdjinterop_engine_reader.cpp
    src/infrastructure/engine/libdjinterop_engine_library_creator.cpp
    src/infrastructure/engine/engine_artwork.cpp
    src/infrastructure/media/volume_label.cpp
    src/infrastructure/engine/engine_sample_rates.cpp
    src/infrastructure/engine/engine_analysis_state.cpp
    src/infrastructure/engine/engine_import_state.cpp
    src/infrastructure/engine/rekordbox_key_parser.cpp
    src/infrastructure/engine/libdjinterop_beat_grid_reader.cpp
    src/infrastructure/engine/libdjinterop_waveform_reader.cpp
    src/infrastructure/engine/libdjinterop_engine_cue_writer.cpp
    src/infrastructure/engine/engine_blob_check.cpp
    src/infrastructure/engine/engine_playlist_tree.cpp
    src/infrastructure/engine/engine_playlists.cpp
    src/infrastructure/engine/engine_tag_tree.cpp
    src/infrastructure/engine/engine_track_rows.cpp
    src/infrastructure/engine/libdjinterop_engine_cleanup_writer.cpp
    src/infrastructure/engine/libdjinterop_engine_anonymizer.cpp
    src/infrastructure/media/media_factory.cpp
    src/infrastructure/media/stick_root_scan.cpp
    src/infrastructure/paths/read_access.cpp
    src/infrastructure/backup/filesystem_backup_store.cpp
    src/infrastructure/backup/save_room.cpp
    src/infrastructure/backup/stick_space.cpp
    src/infrastructure/backup/stick_write_lock.cpp
    src/infrastructure/cleanup/pending_deletion_manifest.cpp
    src/infrastructure/cleanup/pending_deletion_resolver.cpp
    src/infrastructure/cleanup/stick_containment.cpp
    src/infrastructure/cleanup/pending_deletion_applier.cpp
    src/infrastructure/compression/zlib_compressor.cpp
    src/infrastructure/logging/file_operation_log.cpp
    src/infrastructure/local/local_cue_store.cpp
    src/infrastructure/local/app_data_directory.cpp
    src/infrastructure/local/rekordbox_baseline_file.cpp
    src/infrastructure/local/backup_stick_note_file.cpp
    src/infrastructure/local/rekordbox_baseline_more_file.cpp
    src/infrastructure/local/deleted_tracks_record.cpp
    src/infrastructure/local/recorded_my_tags.cpp
    src/infrastructure/local/analysis_digests.cpp
    src/infrastructure/local/beat_grid_ledger_file.cpp
    src/infrastructure/local/playlist_tracks_children_file.cpp
    src/infrastructure/local/gzip_text.cpp
    src/infrastructure/local/analysis_ledger_file.cpp
    src/infrastructure/local/analysis_ledger_status.cpp
    src/infrastructure/local/kept_engine_analysis_file.cpp
    src/infrastructure/local/kept_rekordbox_analysis_file.cpp
    src/infrastructure/local/engine_folder_marks.cpp
    src/infrastructure/local/engine_tag_marks.cpp
    src/infrastructure/local/cue_origins_file.cpp
    src/infrastructure/local/cue_origins_record.cpp
    src/infrastructure/paths/seabass_paths.cpp
    src/infrastructure/work_counters.cpp
    src/infrastructure/sqlite_settle_copy.cpp
    src/infrastructure/sqlite_hold_shared.cpp
    src/infrastructure/settle_for_put_back.cpp
    src/infrastructure/own_checkpoint.cpp
    src/infrastructure/utc_timestamp.cpp
    src/infrastructure/anonymization_byte_sweep.cpp
    src/infrastructure/anonymization_text_columns.cpp
    src/infrastructure/anonymization_verifier.cpp
    src/infrastructure/zip_archive_reader.cpp
    src/infrastructure/onelibrary/onelibrary_anonymizer.cpp
    src/infrastructure/local/file_library_edit_lock_store.cpp
    src/infrastructure/system/rekordbox_process_detector.cpp
    src/infrastructure/system/process_liveness.cpp
    src/infrastructure/system/available_memory.cpp
    src/infrastructure/system/stick_hardware_info.cpp
    src/infrastructure/system/usb_sysfs.cpp
    src/infrastructure/zip_archive_writer.cpp
    src/infrastructure/hashing/sha256.cpp
    src/infrastructure/undo_fingerprint.cpp
    src/infrastructure/hashing/background_checksum.cpp
    src/infrastructure/hashing/sha512.cpp
    src/infrastructure/hashing/sha1.cpp
    src/infrastructure/stick_backup/posix_archive_file.cpp
    src/infrastructure/stick_backup/zip_format.cpp
    src/infrastructure/stick_backup/zip64_writer.cpp
    src/infrastructure/stick_backup/zip64_reader.cpp
    src/infrastructure/stick_backup/backup_manifest.cpp
    src/infrastructure/stick_backup/backup_artwork_lookup.cpp
    src/infrastructure/stick_backup/archive_journal.cpp
    src/infrastructure/stick_backup/archive_updater.cpp
    src/infrastructure/stick_backup/archive_recovery.cpp
    src/infrastructure/long_paths.cpp
    src/infrastructure/paths/file_times.cpp
    src/infrastructure/paths/online_only.cpp
    src/infrastructure/paths/absence_check.cpp
    src/infrastructure/fs_remove.cpp
    src/infrastructure/no_replace_rename.cpp
    src/infrastructure/paths/stored_name.cpp
    src/infrastructure/stick_backup/stick_tree_walker.cpp
    src/infrastructure/stick_backup/stat_diff.cpp
    src/infrastructure/stick_backup/sqlite_db_set.cpp
    src/infrastructure/stick_backup/not_read_note.cpp
    src/infrastructure/stick_backup/restore_aside_record.cpp
    src/infrastructure/stick_backup/restored_databases.cpp
    src/infrastructure/stick_backup/library_catalog_mtime.cpp
    src/infrastructure/stick_backup/archive_compactor.cpp
    src/infrastructure/stick_backup/archive_vacuum.cpp
    src/infrastructure/stick_backup/restore_path_sanitizer.cpp
    src/infrastructure/engine/engine_restore_check.cpp
    src/application/use_cases/backup_stick.cpp
    src/application/use_cases/archive_refusal.cpp
    src/application/use_cases/archive_rewrite.cpp
    src/application/use_cases/compact_stick_backup.cpp
    src/application/use_cases/vacuum_stick_backup.cpp
    src/application/use_cases/restore_stick_backup.cpp
    src/application/use_cases/restore_library_stamps.cpp
    src/application/use_cases/clone_stick.cpp
    src/application/use_cases/fill_missing_durations.cpp
    src/application/path_key.cpp
    src/application/genre_spelling.cpp
    src/application/playlist_name_rule.cpp
    # Here, not in seabass_edit: StickJobGate's holder installs it (#402).
    src/infrastructure/scratch_database_vfs.cpp
    src/application/prefetch_registry.cpp
    src/application/use_cases/collapse_catalog_rows.cpp
    src/application/use_cases/tracks_to_delete.cpp
    src/application/use_cases/export_rekordbox_xml.cpp
    src/application/use_cases/real_file_sizes.cpp
    src/application/use_cases/fill_file_sizes.cpp
    src/application/use_cases/clean_up_recordings.cpp
    src/application/use_cases/keep_recording.cpp
    src/infrastructure/local/local_keep_recording_files.cpp
    src/infrastructure/file_placement.cpp
    src/application/use_cases/find_accent_respellings.cpp
    src/application/use_cases/find_unreferenced_files.cpp
    src/infrastructure/stick_layout.cpp
    src/application/use_cases/unreferenced_tracks.cpp
    src/application/use_cases/plan_engine_update.cpp
    src/application/use_cases/plan_engine_tags.cpp
    src/application/use_cases/stick_track_keys.cpp
    src/application/use_cases/copy_beat_grids.cpp
    src/application/use_cases/carry_cues_to_new_grid.cpp
    src/application/use_cases/grid_under_taken_cues.cpp
    src/application/use_cases/restored_grid_over_cues.cpp
    src/application/sync_analysis_policy.cpp
    src/application/use_cases/summarize_engine_update.cpp
    src/infrastructure/local/empty_libraries.cpp
    src/infrastructure/local/engine_update_stick_facts.cpp
    src/infrastructure/cleanup/audio_file_walk.cpp
    src/infrastructure/cleanup/unused_files_scan.cpp
    src/infrastructure/local/duration_cache.cpp
    src/infrastructure/local/silence_cache.cpp
    src/infrastructure/local/alignment_cache.cpp
    src/infrastructure/local/mix_cache.cpp
    src/infrastructure/local/metadata_cache.cpp
    src/infrastructure/local/metadata_store.cpp
    src/infrastructure/local/analysis_backup.cpp
    src/infrastructure/local/metadata_analysis_backup.cpp
    src/infrastructure/local/metadata_analysis_restore.cpp
)
# generated/ alongside src/: seabass_version.hpp is written there at
# configure time, and everything that links the core can ask what it is.
target_include_directories(seabass_core PUBLIC src "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(seabass_core PUBLIC rekordbox_format DjInterop ZLIB::ZLIB storageprobe seabass_mp3_lead_in musicanalyze Threads::Threads)

# The production sources the tests kept re-compiling, compiled once.
#
# Measured first, from a full Ninja build's own .ninja_log: 532 s of
# 2340 s of compile CPU went on re-compiling src/ files another test
# target had already compiled -- 466 redundant objects, 22.7% of compile
# time and 20.5% of all build work. Worst offenders zip64_reader.cpp (18
# targets), durable_file_write.cpp (23), work_counters.cpp (31). Linking
# is 11% of the work, so this is a compile-side fix, not a linker one.
#
# Why not just link seabass_core: it is built for the application and
# keeps NDEBUG. Tests need assert() live, hence -UNDEBUG, and that is
# precisely why they were listing these sources by hand.
#
# Only sources seabass_core ALREADY builds are in here, so this target
# needs no include dirs or dependencies beyond the ones mirrored below.
# A source belongs here once two or more test targets need it; one used by
# a single test stays in that test's own list, since moving it would cost
# the same one compile and add a dependency. The archive stack, the
# analysis-file readers and the OneLibrary sources joined on 2026-11-10,
# when a Debug build still compiled zip64_reader.cpp and zip_format.cpp 26
# times each: 251 compiles of these sources went away. The OneLibrary ones
# were left out at first on the belief that they "need SQLCipher"; they
# load it at run time (sqlcipher_dyn.hpp), so what they need is the
# dynamic loader, linked below as seabass_core links it, and nothing of
# Qt. GUI sources are not in here: staying Qt-free is a property this
# target keeps on purpose (see seabass_core's own comment and
# corpus_test); the Qt ones the tests share have libraries of their own
# further down (seabass_gui_*_testing).
#
# STATIC rather than OBJECT: an OBJECT library puts every object into
# every consumer, while a static archive lets the linker take only what
# a test references, so a small domain test does not grow to carry the
# zip writer.
#
# -UNDEBUG explicitly, because the loop near the end of this file that
# applies it automatically matches target NAMES ending in _test/_tests,
# and this is a library. Do not rely on a name to do it.
add_library(seabass_core_testing STATIC
    src/application/path_key.cpp
    src/application/backup_stick_note.cpp
    src/application/genre_spelling.cpp
    src/application/playlist_name_rule.cpp
    src/infrastructure/scratch_database_vfs.cpp
    src/application/prefetch_registry.cpp
    src/application/ports/progress_reporter.cpp
    src/application/phased_progress.cpp
    src/application/use_cases/backup_stick.cpp
    src/application/use_cases/clean_up_recordings.cpp
    src/application/use_cases/keep_recording.cpp
    src/application/use_cases/fill_file_sizes.cpp
    src/application/use_cases/archive_refusal.cpp
    src/application/use_cases/archive_rewrite.cpp
    src/application/use_cases/compact_stick_backup.cpp
    src/application/use_cases/vacuum_stick_backup.cpp
    src/application/use_cases/manage_stick_backups.cpp
    src/application/use_cases/restore_stick_backup.cpp
    src/application/use_cases/restore_library_stamps.cpp
    src/application/use_cases/plan_engine_update.cpp
    src/application/use_cases/plan_engine_tags.cpp
    src/application/use_cases/stick_track_keys.cpp
    src/application/use_cases/collapse_catalog_rows.cpp
    src/application/use_cases/copy_beat_grids.cpp
    src/application/use_cases/carry_cues_to_new_grid.cpp
    src/application/use_cases/grid_under_taken_cues.cpp
    src/application/use_cases/restored_grid_over_cues.cpp
    src/application/sync_analysis_policy.cpp
    src/application/use_cases/summarize_engine_update.cpp
    src/domain/engine_overview.cpp
    src/domain/duplicate_cue_consolidation.cpp
    src/domain/duplicate_cue_shift.cpp
    src/domain/my_tags.cpp
    src/domain/engine_tag_tree.cpp
    src/domain/engine_tag_planning.cpp
    src/domain/clustered_cue.cpp
    src/domain/junk_cue.cpp
    src/domain/local_restore.cpp
    src/domain/matching_policy.cpp
    src/domain/beat_grid.cpp
    src/domain/beat_grid_comparison.cpp
    src/infrastructure/audio/playback_timeline.cpp
    src/domain/metadata_merge.cpp
    src/domain/stick_performance.cpp
    src/domain/stick_write_speed.cpp
    src/domain/stick_speed_advice.cpp
    src/domain/stick_speed_series.cpp
    src/domain/engine_cue_translation.cpp
    src/domain/hidden_engine_cues.cpp
    src/domain/playlist_order.cpp
    src/domain/playlist_sync.cpp
    src/domain/playlist_tree_order.cpp
    src/domain/rekordbox_baseline.cpp
    src/domain/playlists_renamed_here.cpp
    src/domain/engine_update_planning.cpp
    src/domain/tracks_in_no_playlist.cpp
    src/domain/cue_beat_alignment.cpp
    src/domain/cue_origins.cpp
    src/domain/playlist_tracks_deletion.cpp
    src/domain/library_fingerprint.cpp
    src/domain/moved_files.cpp
    src/domain/stick_track_matching.cpp
    src/domain/stick_comparison.cpp
    src/domain/stick_pairing.cpp
    src/application/use_cases/compared_library.cpp
    src/domain/imported_track.cpp
    src/domain/track_import_plan.cpp
    src/domain/playlist_file.cpp
    src/domain/onelibrary_cue_table.cpp
    src/domain/sync_planning.cpp
    src/domain/sync_last_check.cpp
    src/domain/cue_offset_repair.cpp
    src/domain/track_matching.cpp
    src/domain/usb_filesystem.cpp
    src/infrastructure/backup/filesystem_backup_store.cpp
    src/infrastructure/backup/save_room.cpp
    src/infrastructure/backup/stick_space.cpp
    src/infrastructure/utc_timestamp.cpp
    src/infrastructure/backup/stick_write_lock.cpp
    src/infrastructure/benchmark/stick_performance_probe.cpp
    src/infrastructure/benchmark/stick_surface_check.cpp
    src/infrastructure/benchmark/stick_write_probe.cpp
    src/infrastructure/cleanup/pending_deletion_manifest.cpp
    src/infrastructure/cleanup/stick_containment.cpp
    src/infrastructure/durable_file_write.cpp
    src/infrastructure/file_holders.cpp
    src/infrastructure/stick_file_writer.cpp
    src/infrastructure/track_import/verified_file_copy.cpp
    src/infrastructure/track_import/copy_ahead.cpp
    src/infrastructure/paths/shared_read_stream.cpp
    src/infrastructure/engine/libdjinterop_engine_cleanup_writer.cpp
    src/infrastructure/engine/libdjinterop_beat_grid_reader.cpp
    src/infrastructure/engine/libdjinterop_waveform_reader.cpp
    src/infrastructure/engine/libdjinterop_engine_cue_writer.cpp
    src/infrastructure/engine/engine_blob_check.cpp
    src/infrastructure/engine/engine_playlist_tree.cpp
    src/infrastructure/engine/engine_playlists.cpp
    src/infrastructure/engine/engine_tag_tree.cpp
    src/infrastructure/engine/engine_track_rows.cpp
    src/infrastructure/engine/engine_artwork.cpp
    src/infrastructure/media/volume_label.cpp
    src/infrastructure/engine/engine_import_state.cpp
    src/infrastructure/engine/libdjinterop_engine_library_creator.cpp
    src/infrastructure/engine/libdjinterop_engine_reader.cpp
    src/infrastructure/engine/rekordbox_key_parser.cpp
    src/infrastructure/file_placement.cpp
    src/infrastructure/fs_remove.cpp
    src/infrastructure/no_replace_rename.cpp
    src/infrastructure/hashing/sha256.cpp
    src/infrastructure/undo_fingerprint.cpp
    src/infrastructure/hashing/background_checksum.cpp
    src/infrastructure/hashing/sha512.cpp
    src/infrastructure/hashing/sha1.cpp
    src/infrastructure/local/app_data_directory.cpp
    src/application/library_file_name.cpp
    src/infrastructure/local/browsed_backup_root.cpp
    src/infrastructure/local/browsed_backup_file.cpp
    src/infrastructure/local/rekordbox_baseline_file.cpp
    src/infrastructure/local/backup_stick_note_file.cpp
    src/infrastructure/local/rekordbox_baseline_more_file.cpp
    src/infrastructure/local/deleted_tracks_record.cpp
    src/infrastructure/local/recorded_my_tags.cpp
    src/infrastructure/local/analysis_digests.cpp
    src/infrastructure/local/beat_grid_ledger_file.cpp
    src/infrastructure/local/playlist_tracks_children_file.cpp
    src/infrastructure/local/gzip_text.cpp
    src/infrastructure/local/analysis_ledger_file.cpp
    src/infrastructure/local/analysis_ledger_status.cpp
    src/infrastructure/local/kept_engine_analysis_file.cpp
    src/infrastructure/local/kept_rekordbox_analysis_file.cpp
    src/infrastructure/local/engine_folder_marks.cpp
    src/infrastructure/local/engine_tag_marks.cpp
    src/infrastructure/local/cue_origins_file.cpp
    src/infrastructure/local/cue_origins_record.cpp
    src/infrastructure/long_paths.cpp
    src/infrastructure/paths/file_times.cpp
    src/infrastructure/paths/online_only.cpp
    src/infrastructure/paths/absence_check.cpp
    src/infrastructure/paths/seabass_paths.cpp
    src/infrastructure/rekordbox/anlz_cue_codec.cpp
    src/infrastructure/rekordbox/anlz_analysis_merge.cpp
    src/infrastructure/rekordbox/anlz_file.cpp
    src/infrastructure/rekordbox/anlz_legacy_cue_codec.cpp
    src/infrastructure/rekordbox/anlz_path_index.cpp
    src/infrastructure/rekordbox/cue_list_check.cpp
    src/infrastructure/rekordbox/legacy_memory_list_audit.cpp
    src/infrastructure/rekordbox/pdb_lookup.cpp
    src/infrastructure/rekordbox/empty_export_pdb.cpp
    src/infrastructure/rekordbox/pdb_row_encoding.cpp
    src/infrastructure/rekordbox/pdb_row_writer.cpp
    src/infrastructure/anonymization_text_columns.cpp
    src/infrastructure/rekordbox/rekordbox_cue_writer.cpp
    src/infrastructure/stick_backup/archive_compactor.cpp
    src/infrastructure/stick_backup/archive_vacuum.cpp
    src/infrastructure/stick_backup/backup_manifest.cpp
    src/infrastructure/stick_backup/posix_archive_file.cpp
    src/infrastructure/stick_backup/restore_path_sanitizer.cpp
    src/infrastructure/paths/stored_name.cpp
    src/infrastructure/stick_backup/stick_tree_walker.cpp
    src/infrastructure/work_counters.cpp
    src/infrastructure/sqlite_settle_copy.cpp
    src/infrastructure/sqlite_hold_shared.cpp
    src/infrastructure/settle_for_put_back.cpp
    src/infrastructure/own_checkpoint.cpp
    src/infrastructure/engine/engine_analysis_state.cpp
    src/infrastructure/onelibrary/onelibrary_cue_writer.cpp
    # The read copies it makes are named after their process
    # (database_read_copy.hpp).
    src/infrastructure/system/process_liveness.cpp
    src/infrastructure/system/available_memory.cpp
    src/infrastructure/onelibrary/empty_export_library.cpp
    src/infrastructure/onelibrary/onelibrary_key.cpp
    src/infrastructure/hashing/sha512.cpp
    src/infrastructure/onelibrary/onelibrary_reader.cpp
    src/infrastructure/onelibrary/sqlcipher_dyn.cpp
    src/infrastructure/rekordbox/anlz_byte_source.cpp
    src/infrastructure/rekordbox/anlz_source_for_root.cpp
    src/infrastructure/rekordbox/export_ext_tags.cpp
    src/infrastructure/rekordbox/kaitai_rekordbox_reader.cpp
    src/infrastructure/stick_backup/archive_anlz_source.cpp
    src/infrastructure/stick_backup/archive_journal.cpp
    src/infrastructure/stick_backup/archive_recovery.cpp
    src/infrastructure/stick_backup/archive_updater.cpp
    src/infrastructure/stick_backup/library_catalog_mtime.cpp
    src/infrastructure/stick_backup/sqlite_db_set.cpp
    src/infrastructure/stick_backup/not_read_note.cpp
    src/infrastructure/stick_backup/restore_aside_record.cpp
    src/infrastructure/stick_backup/restored_databases.cpp
    src/infrastructure/stick_backup/stat_diff.cpp
    src/infrastructure/stick_backup/zip64_reader.cpp
    src/infrastructure/stick_backup/zip64_writer.cpp
    src/infrastructure/stick_backup/zip_format.cpp
    src/infrastructure/zip_archive_reader.cpp
    src/infrastructure/zip_archive_writer.cpp
)
target_include_directories(seabass_core_testing PUBLIC src)
target_link_libraries(seabass_core_testing PUBLIC rekordbox_format DjInterop ZLIB::ZLIB storageprobe seabass_mp3_lead_in musicanalyze Threads::Threads)

# COMPILE_LANGUAGE:CXX-gated: this target also compiles sqlite3.c (below,
# MSVC and macOS) as a plain C file, and both of these are C++-only. The
# forced include in particular does not merely not-apply to a C file --
# msvc_assert_no_dialog.hpp pulls in <yvals_core.h>, and cl.exe's C
# frontend refuses that STL header outright ("STL1003: Unexpected
# compiler, expected C++ compiler"), which looks nothing like what
# these two options are for and cost a rebuild to trace.
set(SEABASS_TESTING_LIBRARY_OPTIONS
    "$<$<COMPILE_LANGUAGE:CXX>:$<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>>"
    "$<$<AND:$<CXX_COMPILER_ID:MSVC>,$<COMPILE_LANGUAGE:CXX>>:/FI${CMAKE_SOURCE_DIR}/tests/msvc_assert_no_dialog.hpp>")
target_compile_options(seabass_core_testing PRIVATE ${SEABASS_TESTING_LIBRARY_OPTIONS})
# Defined whatever SEABASS_TESTS says, because the MSVC and link settings
# below are shared with seabass_core, but built only when a test needs it:
# a package build (-DSEABASS_TESTS=OFF) compiled all of it for nothing.
if(NOT SEABASS_TESTS)
    set_target_properties(seabass_core_testing PROPERTIES EXCLUDE_FROM_ALL ON)
endif()

if(MSVC OR APPLE)
    # See the SYSTEM_SQLITE note above - same bundled amalgamation
    # libdjinterop uses privately, compiled straight into seabass_core
    # instead of going through find_package(SQLite3). seabass_core_testing
    # compiles several of the same engine/.cpp files (its own comment
    # above promises its needs are "mirrored below"), so it needs the
    # same amalgamation or sqlite3.h is simply not on its include path --
    # confirmed directly: without this, seabass_core_testing fails to
    # build at all on Windows with "Cannot open include file: 'sqlite3.h'".
    target_sources(seabass_core PRIVATE
        third_party/libdjinterop/ext/sqlite-amalgamation/sqlite3.c)
    # The header for whatever links seabass_core, as SQLite::SQLite3 gives
    # it everywhere else: the GUI's cover cache (gui/cover_cache.cpp) and
    # its tests include <sqlite3.h>, and on MSVC failed to build without
    # it. The definitions in seabass_core, one copy, as before.
    target_include_directories(seabass_core PUBLIC
        third_party/libdjinterop/ext/sqlite-amalgamation)
    target_compile_definitions(seabass_core PUBLIC ${SEABASS_SQLITE_DEFINITIONS})

    target_sources(seabass_core_testing PRIVATE
        third_party/libdjinterop/ext/sqlite-amalgamation/sqlite3.c)
    target_include_directories(seabass_core_testing PRIVATE
        third_party/libdjinterop/ext/sqlite-amalgamation)
    target_compile_definitions(seabass_core_testing PRIVATE ${SEABASS_SQLITE_DEFINITIONS})
else()
    # No copy of our own here, MinGW included: tests that #include
    # <sqlite3.h> also link SQLite::SQLite3, and a second copy collides
    # at link time (see SYSTEM_SQLITE above).
    target_link_libraries(seabass_core PUBLIC SQLite::SQLite3)
    target_link_libraries(seabass_core_testing PUBLIC SQLite::SQLite3)
endif()

# --- Read-only detection and filesystem repair: one file with a branch ---
# --- per platform (statvfs/udisks2, statfs/diskutil, GetVolumeInformation ---
# --- /Repair-Volume), so it builds everywhere rather than living in the ---
# --- platform lists below. ---

target_sources(seabass_core PRIVATE
    src/infrastructure/media/filesystem_health.cpp
)

# --- platform-specific removable-media adapters (see media_factory.cpp) ---
# --- -- the only part of seabass_core with no single cross-platform ---
# --- implementation, since "how do I see/mount/eject a USB stick" is ---
# --- genuinely OS-specific (udev+udisksctl on Linux, drive letters + ---
# --- DeviceIoControl on Windows, DiskArbitration+diskutil on macOS). ---

if(WIN32)
    target_sources(seabass_core PRIVATE
        src/infrastructure/media/windows_removable_media_locator.cpp
        src/infrastructure/media/windows_removable_media_monitor.cpp
        src/infrastructure/media/windows_removable_media_mounter.cpp
        src/infrastructure/media/windows_usb_formatter.cpp
        src/infrastructure/process/run_command_windows.cpp
    )
    # SetupAPI and the configuration manager: ejecting a USB drive that
    # calls itself a fixed disk (WindowsRemovableMediaMounter::unmount).
    target_link_libraries(seabass_core PUBLIC setupapi cfgmgr32)
elseif(APPLE)
    target_sources(seabass_core PRIVATE
        src/infrastructure/media/diskutil_media_mounter.cpp
        src/infrastructure/media/macos_disk_arbitration_monitor.cpp
        src/infrastructure/media/macos_disk_description.cpp
        src/infrastructure/media/macos_removable_media_locator.cpp
        src/infrastructure/media/macos_usb_formatter.cpp
        src/infrastructure/process/run_command_posix.cpp
    )
    target_link_libraries(seabass_core PUBLIC
        "-framework CoreFoundation" "-framework DiskArbitration" "-framework IOKit")
else()
    target_sources(seabass_core PRIVATE
        src/infrastructure/media/linux_removable_media_locator.cpp
        src/infrastructure/media/linux_udev_media_monitor.cpp
        src/infrastructure/media/udisksctl_media_mounter.cpp
        src/infrastructure/media/linux_usb_formatter.cpp
        src/infrastructure/process/run_command_posix.cpp
    )
    target_link_libraries(seabass_core PUBLIC udev)
    # volume_label.cpp
    target_link_libraries(seabass_core_testing PUBLIC udev)
endif()

# --- OneLibrary/Device Library Plus (exportLibrary.db) cue writer -- ---
# --- Cross-platform: talks to libsqlcipher at runtime (LoadLibrary/ ---
# --- GetProcAddress on Windows, dlopen/dlsym elsewhere) rather than ---
# --- linking it, specifically to avoid a real symbol collision (see ---
# --- sqlcipher_dyn.hpp's own doc comment) with the plain, unencrypted ---
# --- SQLite3 seabass_core already links above. See ---
# --- docs/onelibrary-format.md. Needs libsqlcipher's runtime library ---
# --- present on the machine actually running seabass (Windows: the ---
# --- mingw-w64-ucrt-x86_64-sqlcipher package's DLL; Linux: the ---
# --- libsqlcipher1 package or equivalent) -- OneLibraryCueWriter's own ---
# --- callers already treat it as a best-effort secondary write target ---
# --- and degrade gracefully if it's missing. ---

target_sources(seabass_core PRIVATE
    src/infrastructure/onelibrary/empty_export_library.cpp
    src/infrastructure/onelibrary/onelibrary_key.cpp
    src/infrastructure/hashing/sha512.cpp
    src/infrastructure/onelibrary/sqlcipher_dyn.cpp
    src/infrastructure/onelibrary/onelibrary_cue_writer.cpp
    src/infrastructure/onelibrary/onelibrary_reader.cpp
)
if(NOT WIN32)
    target_link_libraries(seabass_core PUBLIC ${CMAKE_DL_LIBS})
    target_link_libraries(seabass_core_testing PUBLIC ${CMAKE_DL_LIBS})
endif()

# --- seabass-cli: the terminal composition root ---

add_executable(seabass-cli
    src/cli/console.cpp
    src/cli/terminal_progress_reporter.cpp
    src/cli/main.cpp
    src/cli/damage_filesystem.cpp
    src/cli/undoable_write.cpp
)
target_include_directories(seabass-cli PRIVATE src)
target_link_libraries(seabass-cli PRIVATE seabass_core)
if(WIN32)
    # UTF-8 as the process ANSI code page, as the app has it: without it
    # the arguments in argv arrive in the system's code page, and the rest
    # of the program takes them for UTF-8 (#614). As in
    # src/gui/CMakeLists.txt, MSVC's linker merges the manifest and MinGW
    # gets it through an .rc.
    if(MSVC)
        target_sources(seabass-cli PRIVATE src/gui/win/app.manifest)
    else()
        enable_language(RC)
        target_sources(seabass-cli PRIVATE src/cli/win/seabass_cli.rc)
        set_source_files_properties(src/cli/win/seabass_cli.rc PROPERTIES OBJECT_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/src/gui/win/app.manifest")
    endif()
endif()
if(MINGW)
    # A portable single-file .exe - without these, mingw links
    # libgcc_s_seh-1.dll/libstdc++-6.dll dynamically, which aren't
    # present next to the exe (or anywhere in a real Windows install)
    # unless separately deployed. -static-libgcc/-static-libstdc++
    # aren't enough on their own with the posix-threading mingw
    # variant (required to match Qt's prebuilt win64_mingw binaries,
    # see cmake/mingw-w64-toolchain.cmake). That variant also pulls
    # in libwinpthread-1.dll dynamically unless -static covers it too.
    # MSVC has no equivalent of this branch: its runtime is the
    # near-universally-preinstalled VC++ Redistributable, not a
    # toolchain-specific DLL pair that needs statically absorbing.
    target_link_options(seabass-cli PRIVATE -static-libgcc -static-libstdc++ -static)
endif()
install(TARGETS seabass-cli RUNTIME DESTINATION bin)

# --- seabass: the Qt Quick composition root (opt-in: only built ---
# --- when Qt6 is available, so machines without Qt still get the CLI) ---

# Controls whether the experimental-features opt-in itself (the Settings
# toggle AppSettingsController::experimentalFeaturesEnabled) exists at
# all, not per-feature inclusion of code -- QML has no conditional-
# compilation mechanism, so a feature's own page/controller can't be
# compiled out this way. See docs/experimental-features.md. ON by
# default: the toggle is there (and ticked by default, on master and on a
# release train, see AppSettingsController's constructor); turning this OFF instead
# produces a real "stable-only build" where that opt-in can't be reached
# at all, regardless of anything already stored in QSettings.
option(SEABASS_EXPERIMENTAL "Compile in the experimental-features opt-in (Settings toggle)" ON)

# A test that does not run is a failure, so a missing test dependency
# stops the configure rather than quietly subtracting a target. These two
# options are the only way to build without the GUI or without the QML
# suite, and both are recorded in CMakeCache.txt -- the exception is
# always somebody's stated choice, never an accident of what happened to
# be installed on the machine.

# Test/QuickTest are OPTIONAL_COMPONENTS here for a discovery reason only:
# they're packaged separately from the core Qt6 modules on several distros
# (e.g. Debian/Ubuntu's libqt6quicktest6-dev vs libqt6qml6-dev), and
# find_package(Qt6 COMPONENTS ...) requires every listed component -- in
# the required list they would take Qt6_FOUND down with them and report
# "no Qt" on an install that is only missing the test package. Discovering
# them separately is what lets the check below name the package that is
# actually absent. It is not a licence to continue without them; that
# check is a FATAL_ERROR.
# QuickEffects/QuickShapes are OPTIONAL_COMPONENTS too, for a different
# reason than Test/QuickTest above: MSYS2's Qt6 packaging ships a public
# Qt6QuickEffects/Qt6QuickShapes CMake config, but the official Qt
# installer (and aqtinstall, which fetches the same kits) only ships
# their *Private counterparts -- confirmed by comparing the two
# installs' lib/cmake directories directly, not assumed. Every use below
# is itself guarded on `TARGET Qt6::QuickEffects`/`Qt6::QuickShapes`, so
# an MSVC build built from an official Qt kit just proceeds without
# them (losing MultiEffect/Shape QML types) rather than failing to
# configure at all.
# 6.8, said here rather than only in qt_standard_project_setup below.
# Without a version this call accepts whatever Qt a distribution has and
# the build finds out later, in the worst way: Ubuntu 24.04 ships 6.4.2,
# configure completed cleanly, and 1156 objects in, main.cpp failed with
# "QQmlApplicationEngine has no member named loadFromModule" -- a member
# that arrived in 6.5, in an error that never mentions a version. The
# floor is 6.8 because that is the oldest Qt this project is built and
# tested against: Windows runs 6.8.3, and the Linux CI image ships 6.10.
find_package(Qt6 6.8 QUIET COMPONENTS Core Gui Widgets Qml Quick QuickControls2 QuickLayouts QuickDialogs2 Multimedia Concurrent Svg Network
    OPTIONAL_COMPONENTS Test QuickTest QuickEffects QuickShapes ShaderTools)
# --- SDL3: optional, joystick / gamepad support for the built-in game ---
#
# Without SDL3 everything builds and the game is keyboard-only; the KDE
# CI image has no SDL3 and must keep building. -DSEABASS_SDL3=OFF forces it
# off (CMAKE_DISABLE_FIND_PACKAGE_SDL3 alone does not: the pkg-config
# fallback below still finds a system SDL3). The packages we make
# (Craft blueprint, linux:package, the macOS script) ship SDL3: a published
# build (SEABASS_PUBLISHED_BUILD) with the option ON refuses to configure
# without it, like the FFmpeg decoder below, so no package quietly loses
# its gamepads. A package that wants none says -DSEABASS_SDL3=OFF.
option(SEABASS_SDL3 "Build joystick and gamepad support (needs SDL3)" ON)
set(SEABASS_HAVE_SDL3 OFF)
if(SEABASS_SDL3)
    find_package(SDL3 CONFIG QUIET)
    if(TARGET SDL3::SDL3)
        set(SEABASS_HAVE_SDL3 ON)
    else()
        find_package(PkgConfig QUIET)
        if(PkgConfig_FOUND)
            pkg_check_modules(SEABASS_PKG_SDL3 QUIET IMPORTED_TARGET sdl3)
            if(SEABASS_PKG_SDL3_FOUND)
                add_library(SDL3::SDL3 INTERFACE IMPORTED)
                target_link_libraries(SDL3::SDL3 INTERFACE PkgConfig::SEABASS_PKG_SDL3)
                set(SEABASS_HAVE_SDL3 ON)
            endif()
        endif()
    endif()
endif()
if(SEABASS_SDL3 AND NOT SEABASS_HAVE_SDL3 AND SEABASS_PUBLISHED_BUILD)
    message(FATAL_ERROR
        "A published build (SEABASS_PUBLISHED_BUILD) was asked for with joystick support "
        "(SEABASS_SDL3, on by default), but SDL3 was not found. Give the build SDL3's development "
        "files (Craft: libs/libsdl3; Linux and macOS packages: tools/*sdl3* and the macOS script), "
        "or pass -DSEABASS_SDL3=OFF to make a keyboard-only package on purpose.")
endif()
if(SEABASS_HAVE_SDL3)
    message(STATUS "Game controllers: SDL3 found, joystick support built")
else()
    message(STATUS "Game controllers: SDL3 not used, the game is keyboard-only")
endif()
# --- QtMultimedia duration probe (see TrackDurationProbe) ---
#
# Deliberately its own tiny target rather than sources in seabass_core:
# the core library, seabass-cli and the Qt-free corpus_test must keep
# linking no Qt at all. Only this target sees Qt6::Multimedia, and both
# seabass-cli and the GUI link it when Qt was found. Where it was not,
# callers fall back to application::NullTrackDurationProbe and the build
# is unchanged.
#
# No AUTOMOC: QtMultimediaDurationProbe has no Q_OBJECT of its own (it
# connects with a context object + lambda), so nothing needs moc'ing.
# TagLib-backed metadata probe. Same optional shape as seabass_audio_qt
# below, and independent of it: a build can have either, both or
# neither.
if(TAGLIB_FOUND OR TARGET TagLib::tag)
    add_library(seabass_taglib STATIC
        src/infrastructure/audio/taglib_metadata_probe.cpp
        src/infrastructure/audio/exact_sample_count.cpp
        src/infrastructure/audio/taglib_duration_probe.cpp
        src/infrastructure/audio/taglib_tag_reader.cpp
        src/infrastructure/audio/embedded_artwork.cpp)
    target_include_directories(seabass_taglib PUBLIC src)
    target_link_libraries(seabass_taglib PUBLIC seabass_mp3_lead_in)
    if(TARGET PkgConfig::TAGLIB)
        target_link_libraries(seabass_taglib PUBLIC PkgConfig::TAGLIB)
    else()
        target_link_libraries(seabass_taglib PUBLIC TagLib::tag)
    endif()
    target_compile_definitions(seabass_taglib PUBLIC SEABASS_HAVE_TAGLIB)
    # seabass-cli is declared above this point, so it is linked here
    # rather than at its own definition, same as seabass_audio_qt.
    target_link_libraries(seabass-cli PRIVATE seabass_taglib)
endif()

# The cross-correlation of 40 s windows is the one hot loop of lining
# copies up: built optimised even in a Debug build (GCC and Clang; MSVC's
# Debug run-time checks refuse optimisation), so a scan, and the tests
# that measure real files on a slow CI runner, are not four times slower
# for it. Debugging into it is the price, and so is the coverage lane's
# line counts for this one file, which -O2 blurs. Directory-wide, so it
# reaches every target in this file that compiles it.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(src/domain/audio_alignment.cpp PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Debug>:-O2>")
endif()

# pkg-config may answer for a MinGW tree (an MSYS2 one on PATH) in an MSVC
# build: its headers include MinGW's own float.h and corecrt.h ahead of the
# compiler's (uintptr_t, __declspec(nothrow), __asm__ do not compile) and its
# .a libraries are MinGW code (__stack_chk_guard does not link). For MSVC a
# pkg-config result (the prefix given to pkg_check_modules) counts only when
# an avutil.lib sits in one of its library directories; for any other
# compiler it always counts. Sets RESULT_VAR.
function(seabass_pkg_built_for_compiler prefix result_var)
    if(NOT MSVC)
        set(${result_var} TRUE PARENT_SCOPE)
        return()
    endif()
    foreach(_dir IN LISTS ${prefix}_LIBRARY_DIRS ${prefix}_LIBDIR)
        if(EXISTS "${_dir}/avutil.lib")
            set(${result_var} TRUE PARENT_SCOPE)
            return()
        endif()
    endforeach()
    message(STATUS "${prefix}: pkg-config's FFmpeg (library directories ${${prefix}_LIBRARY_DIRS} ${${prefix}_LIBDIR}) has no avutil.lib: a MinGW FFmpeg, rejected for MSVC")
    set(${result_var} FALSE PARENT_SCOPE)
endfunction()

if(TARGET Qt6::Multimedia)
    # A decoder of our own on FFmpeg's libraries (ffmpeg_pcm_source.hpp),
    # for what an analysis reads: built where pkg-config finds them, and
    # then the one openAnalysisPcmSource() hands out. Without them, or
    # with -DSEABASS_FFMPEG_DECODER=OFF, analysis decodes through Qt
    # Multimedia as before.
    option(SEABASS_FFMPEG_DECODER "Decode for analysis through FFmpeg's libraries directly" ON)
    if(SEABASS_FFMPEG_DECODER)
        find_package(PkgConfig QUIET)
        if(PkgConfig_FOUND)
            # FFmpeg 5.1 at the least: a frame's channel layout as this reads it.
            pkg_check_modules(SEABASS_FFMPEG QUIET IMPORTED_TARGET
                "libavformat>=59.27.100" "libavcodec>=59.37.100" "libavutil>=57.28.100")
        endif()
        if(SEABASS_FFMPEG_FOUND)
            seabass_pkg_built_for_compiler(SEABASS_FFMPEG _seabass_ffmpeg_usable)
            if(NOT _seabass_ffmpeg_usable)
                set(SEABASS_FFMPEG_FOUND FALSE)
                set(_seabass_ffmpeg_rejected TRUE)
            endif()
        endif()
    endif()
    if(SEABASS_FFMPEG_DECODER AND SEABASS_FFMPEG_FOUND)
        add_library(seabass_audio_ffmpeg STATIC
            src/infrastructure/audio/ffmpeg_audio_reader.cpp
            src/infrastructure/audio/ffmpeg_pcm_source.cpp)
        target_include_directories(seabass_audio_ffmpeg PUBLIC src)
        # Qt6::Core for the logging category FFmpeg's own messages are
        # routed into (ffmpeg_audio_reader.cpp, issue #196).
        target_link_libraries(seabass_audio_ffmpeg PUBLIC PkgConfig::SEABASS_FFMPEG Qt6::Core)
        set_target_properties(seabass_audio_ffmpeg PROPERTIES POSITION_INDEPENDENT_CODE ON)
        message(STATUS "Analysis decoder: FFmpeg's libraries (libavformat, libavcodec, libavutil found)")
    else()
        # A package to hand out never loses the decoder by accident: what
        # it would decode through instead is Qt Multimedia's, whose start
        # sometimes never answers and, on a newer FFmpeg, crashes in
        # libswresample. A change in a build image or a packaging recipe
        # that takes FFmpeg's headers away fails here, where it is seen,
        # and not in a DJ's analysis. A package that is to go without says
        # so itself with -DSEABASS_FFMPEG_DECODER=OFF.
        if(_seabass_ffmpeg_rejected)
            set(_seabass_ffmpeg_missing "pkg-config finds a MinGW FFmpeg, which is rejected for MSVC (it has no avutil.lib), and no FFmpeg built for MSVC")
        else()
            set(_seabass_ffmpeg_missing "pkg-config finds no libavformat >= 59.27.100, libavcodec >= 59.37.100 and libavutil >= 57.28.100")
        endif()
        if(SEABASS_PUBLISHED_BUILD AND SEABASS_FFMPEG_DECODER)
            message(FATAL_ERROR
                "A published build (SEABASS_PUBLISHED_BUILD) was asked for with Seabass's own decoder "
                "(SEABASS_FFMPEG_DECODER, on by default), but ${_seabass_ffmpeg_missing}. Give the build "
                "FFmpeg's development files (for MSVC, built for it), or pass -DSEABASS_FFMPEG_DECODER=OFF to "
                "make a package that decodes through Qt Multimedia, knowingly.")
        endif()
        if(SEABASS_FFMPEG_DECODER)
            set(_seabass_decoder_why "${_seabass_ffmpeg_missing}")
        else()
            set(_seabass_decoder_why "switched off with -DSEABASS_FFMPEG_DECODER=OFF")
        endif()
        message(WARNING
            "Analysis decoder: Qt Multimedia's QAudioDecoder (${_seabass_decoder_why}). Its FFmpeg backend has a "
            "start-up race (#154): now and then a decode gives nothing at all, which leaves a track without a "
            "beat grid, and with a newer FFmpeg it crashes in libswresample. Give the build FFmpeg's development "
            "files (libavformat, libavcodec, libavutil >= 5.1) for Seabass's own decoder; the retry that is "
            "in place only covers the stall.")
        unset(_seabass_decoder_why)
        unset(_seabass_ffmpeg_missing)
    endif()
    add_library(seabass_audio_qt STATIC
        src/infrastructure/audio/qt_multimedia_duration_probe.cpp
        src/infrastructure/audio/qt_multimedia_silence_probe.cpp
        src/infrastructure/audio/qt_multimedia_alignment_probe.cpp
        src/infrastructure/audio/qt_multimedia_detail_waveform.cpp
        src/infrastructure/audio/default_output_follower.cpp
        src/infrastructure/audio/player_start_guard.cpp
        src/infrastructure/audio/qt_multimedia_pcm_source.cpp
        # Qt-free arithmetic, but their one caller is each a decoder
        # above, and a static seabass_core listed before this library on
        # a link line could not supply them.
        src/domain/audio_alignment.cpp
        src/domain/audio_detail_waveform.cpp)
    target_include_directories(seabass_audio_qt PUBLIC src)
    target_link_libraries(seabass_audio_qt PUBLIC Qt6::Core Qt6::Multimedia seabass_mp3_lead_in)
    target_compile_definitions(seabass_audio_qt PUBLIC SEABASS_HAVE_QT_AUDIO)
    target_sources(seabass_audio_qt PRIVATE src/infrastructure/audio/analysis_pcm_source.cpp)
    if(TARGET seabass_audio_ffmpeg)
        target_link_libraries(seabass_audio_qt PUBLIC seabass_audio_ffmpeg)
        target_compile_definitions(seabass_audio_qt PUBLIC SEABASS_HAVE_FFMPEG_DECODER)
    endif()
    # seabass-cli is declared above this point, so it is linked here
    # rather than at its own definition.
    target_link_libraries(seabass-cli PRIVATE seabass_audio_qt)
endif()

# Keeping a recording (Own Recordings): a WAV encoded to FLAC through Qt
# Multimedia and checked by decoding it again, its tags and cover written
# with TagLib, the cover scaled with QImage. Its own target, beside
# seabass_audio_qt and not in it: it needs seabass_core (durable writes,
# hashing) and TagLib, which that library stays free of. The ports it
# implements are in src/application/ports, so callers and their tests
# need no Qt.
if(TARGET Qt6::Multimedia AND TARGET Qt6::Gui AND TARGET seabass_taglib)
    add_library(seabass_recording_qt STATIC
        src/infrastructure/audio/wav_pcm_file.cpp
        src/infrastructure/audio/flac_stream_info.cpp
        src/infrastructure/audio/recording_file_steps.cpp
        src/infrastructure/audio/qt_flac_recording_encoder.cpp
        src/infrastructure/audio/taglib_recording_tag_writer.cpp
        src/infrastructure/audio/qt_cover_art_preparer.cpp)
    target_include_directories(seabass_recording_qt PUBLIC src)
    target_link_libraries(seabass_recording_qt PUBLIC seabass_core seabass_taglib Qt6::Core Qt6::Gui Qt6::Multimedia)
    # Whoever links it can keep a recording (KeepRecordingController);
    # without it the page does not offer to.
    target_compile_definitions(seabass_recording_qt PUBLIC SEABASS_HAVE_RECORDING_ENCODER)
    # The check of the written FLAC decodes it through the decoder on
    # FFmpeg's libraries where this build has it (ticket 154), and asks
    # ownDecoderInUse() of seabass_audio_qt, which links that decoder and
    # carries SEABASS_HAVE_FFMPEG_DECODER. PRIVATE: whoever links this
    # gets the libraries on its link line, not SEABASS_HAVE_QT_AUDIO.
    # Neither library links this one back.
    if(TARGET seabass_audio_ffmpeg)
        target_link_libraries(seabass_recording_qt PRIVATE seabass_audio_qt seabass_audio_ffmpeg)
    endif()
endif()

# Diagnostic, not a test, so built with tests off too: what the audio
# alignment makes of each pair of copies, window by window, and which rule
# made a pair unknown (real files, or tests/fixtures/alignment).
if(TARGET seabass_audio_qt)
    add_executable(alignment_dump tools/alignment_dump.cpp)
    target_link_libraries(alignment_dump PRIVATE seabass_audio_qt seabass_core)
endif()

# The two tests of the Qt audio probes sit here, beside the library they
# test, rather than in the suite at the end of the file, so they say
# SEABASS_TESTS themselves: without it a package build (-DSEABASS_TESTS=OFF)
# compiled and linked both, and registered them with ctest.
#
# The real decoder against generated audio. Only where the probe itself
# was built; it refuses to answer without a QCoreApplication, which this
# test is the only place outside the app to create.
if(TARGET seabass_audio_qt AND SEABASS_TESTS)
    add_executable(silence_probe_test tests/silence_probe_test.cpp)
    target_include_directories(silence_probe_test PRIVATE src)
    target_link_libraries(silence_probe_test PRIVATE seabass_audio_qt seabass_core Qt6::Core)
    add_test(NAME silence_probe_test COMMAND silence_probe_test)
    # No display, no audio device: the probe decodes to buffers and
    # never opens an output.
    set_tests_properties(silence_probe_test PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

# Lining up copies of a song with the real decoder, against files the test
# writes (domain/audio_alignment_probe.hpp).
if(TARGET seabass_audio_qt AND SEABASS_TESTS)
    add_executable(alignment_probe_test tests/alignment_probe_test.cpp)
    target_include_directories(alignment_probe_test PRIVATE src)
    target_link_libraries(alignment_probe_test PRIVATE seabass_audio_qt seabass_core Qt6::Core)
    add_test(NAME alignment_probe_test COMMAND alignment_probe_test)
    # Decodes real files and cross-correlates them in a Debug build: cheap
    # here, and given room on a CI runner many times slower per core.
    set_tests_properties(alignment_probe_test PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 300)
endif()

# The probe the app uses against pairs whose truth was established without
# it (tests/fixtures/alignment, tools/make_alignment_fixtures.py). One test
# per shard of pairs, so they run side by side.
if(TARGET seabass_audio_qt AND SEABASS_TESTS)
    add_executable(alignment_fixture_test tests/alignment_fixture_test.cpp)
    target_include_directories(alignment_fixture_test PRIVATE src)
    target_link_libraries(alignment_fixture_test PRIVATE seabass_audio_qt seabass_core Qt6::Core)
    # Each long pair is a shard of its own, so that every test fits ctest's
    # 300 s on a runner thirty times slower than a desktop.
    foreach(_alignment_shard lossless codec loop music long-tail long-cut dj-21 dj-1300 dj-barcut dj-loop dj-insert
                            dj-gap-insert)
        add_test(NAME alignment_fixture_test_${_alignment_shard} COMMAND alignment_fixture_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/alignment ${_alignment_shard})
        set_tests_properties(alignment_fixture_test_${_alignment_shard} PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 300)
    endforeach()
endif()

# The decoder the player uses, against the click MP3s in
# tests/fixtures/mp3-click: proves the player's timeline is the one
# playback_timeline.hpp says it is (#50).
if(TARGET seabass_audio_qt AND SEABASS_TESTS)
    add_executable(qt_decoder_timeline_test tests/qt_decoder_timeline_test.cpp)
    target_include_directories(qt_decoder_timeline_test PRIVATE src)
    target_link_libraries(qt_decoder_timeline_test PRIVATE seabass_mp3_lead_in Qt6::Core Qt6::Multimedia)
    add_test(NAME qt_decoder_timeline_test COMMAND qt_decoder_timeline_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/mp3-click)
    set_tests_properties(qt_decoder_timeline_test PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

# The player itself, from the start of a file and after a seek, against
# that decoder (#109): the position it gives the samples it plays, with
# the start guard PlaybackController puts on it.
if(TARGET seabass_audio_qt AND SEABASS_TESTS)
    add_executable(player_start_timeline_test tests/player_start_timeline_test.cpp)
    target_include_directories(player_start_timeline_test PRIVATE src)
    target_link_libraries(player_start_timeline_test PRIVATE seabass_audio_qt Qt6::Core Qt6::Multimedia)
    add_test(NAME player_start_timeline_test COMMAND player_start_timeline_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/beat-click ${CMAKE_SOURCE_DIR}/tests/fixtures/mp3-click
        ${CMAKE_SOURCE_DIR}/tests/fixtures/alignment)
    set_tests_properties(player_start_timeline_test PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 300)
endif()

# Playback follows the system's default output (#374), on a PipeWire the
# test starts for itself. Only where that can run: Linux with the PipeWire
# programs and pactl.
if(TARGET seabass_audio_qt AND SEABASS_TESTS AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_program(SEABASS_PIPEWIRE pipewire)
    find_program(SEABASS_WIREPLUMBER wireplumber)
    find_program(SEABASS_PIPEWIRE_PULSE pipewire-pulse)
    find_program(SEABASS_PACTL pactl)
    find_program(SEABASS_DBUS_RUN_SESSION dbus-run-session)
    # 0.5 at the least: an older one does not read the setting that keeps
    # the test's WirePlumber off the machine's sound hardware.
    set(_seabass_wireplumber_version "")
    if(SEABASS_WIREPLUMBER)
        execute_process(COMMAND ${SEABASS_WIREPLUMBER} --version OUTPUT_VARIABLE _seabass_wireplumber_version ERROR_QUIET)
        string(REGEX MATCH "[0-9]+\\.[0-9]+\\.[0-9]+" _seabass_wireplumber_version "${_seabass_wireplumber_version}")
    endif()
    if(SEABASS_PIPEWIRE AND _seabass_wireplumber_version VERSION_GREATER_EQUAL 0.5 AND SEABASS_PIPEWIRE_PULSE AND SEABASS_PACTL AND SEABASS_DBUS_RUN_SESSION)
        add_executable(default_output_follower_test tests/default_output_follower_test.cpp)
        target_include_directories(default_output_follower_test PRIVATE src)
        target_link_libraries(default_output_follower_test PRIVATE seabass_audio_qt Qt6::Core Qt6::Gui Qt6::Multimedia)
        add_test(NAME default_output_follower_test COMMAND bash
            ${CMAKE_SOURCE_DIR}/tests/default_output_follower_test.sh $<TARGET_FILE:default_output_follower_test>)
        set_tests_properties(default_output_follower_test PROPERTIES TIMEOUT 1200)
    else()
        message(WARNING "default_output_follower_test is not registered: it needs pipewire, wireplumber 0.5, "
            "pipewire-pulse, pactl and dbus-run-session")
    endif()
endif()

# An Engine track's scrolling waveform made from its audio, on Engine's
# timeline, against the beat-click MP3s in tests/fixtures/beat-click.
if(TARGET seabass_audio_qt AND SEABASS_TESTS)
    add_executable(audio_detail_waveform_test tests/audio_detail_waveform_test.cpp)
    target_include_directories(audio_detail_waveform_test PRIVATE src)
    target_link_libraries(audio_detail_waveform_test PRIVATE seabass_audio_qt seabass_mp3_lead_in Qt6::Core)
    add_test(NAME audio_detail_waveform_test COMMAND audio_detail_waveform_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/beat-click)
    set_tests_properties(audio_detail_waveform_test PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

# Where a restore of a stick backup ZIP spends its time, against a plain copy
# of the same files (issue #341). Not built by default and not a test: build
# it by name, run it with tools/restore-bench.sh.
if(UNIX)
    add_executable(restore_bench EXCLUDE_FROM_ALL tools/restore_bench.cpp)
    target_include_directories(restore_bench PRIVATE src)
    target_link_libraries(restore_bench PRIVATE seabass_core Threads::Threads ZLIB::ZLIB)
endif()

# An exact restore onto a drive that starts to fail half way (#524): needs
# root for the drive, so not part of ctest. Run by tools/restore-failing-drive.sh.
if(UNIX AND NOT APPLE)
    add_executable(restore_failing_drive EXCLUDE_FROM_ALL tools/restore_failing_drive.cpp)
    target_compile_options(restore_failing_drive PRIVATE ${SEABASS_TESTING_LIBRARY_OPTIONS})
    target_include_directories(restore_failing_drive PRIVATE src tests)
    target_link_libraries(restore_failing_drive PRIVATE seabass_core_testing Threads::Threads ZLIB::ZLIB SQLite::SQLite3)
endif()

# Benchmark for a full stick backup (BackupStick::execute), driven by
# tools/backup-bench.sh on a loop-mounted exFAT image. Not part of ctest.
if(UNIX)
    add_executable(backup_bench EXCLUDE_FROM_ALL tools/backup_bench.cpp)
    target_include_directories(backup_bench PRIVATE src)
    target_link_libraries(backup_bench PRIVATE seabass_core Threads::Threads ZLIB::ZLIB)
endif()

# XSPF through QXmlStreamReader and the disk facts of the playlist import:
# Qt lives here, in infrastructure, never in seabass_core. Not under
# SEABASS_TESTS: the app itself reads playlist files.
if(TARGET Qt6::Core)
    add_library(seabass_playlist_file_qt STATIC
        src/infrastructure/playlist_file_reader.cpp
    )
    target_include_directories(seabass_playlist_file_qt PUBLIC src)
    target_link_libraries(seabass_playlist_file_qt PUBLIC seabass_core Qt6::Core)
endif()

if(SEABASS_GUI AND Qt6_FOUND)
    qt_standard_project_setup(REQUIRES 6.8)
    if(WIN32)
        # Needed to compile src/gui/win/app_icon.rc (the .exe's icon
        # resource), not enabled by the top-level project(seabass CXX
        # C) call above since only the Windows GUI build needs it.
        enable_language(RC)
    endif()
    # BUILD_SHARED_LIBS was forced OFF above for our own vendored static
    # libs; shadow it back to ON (non-cache, scoped to this subdirectory)
    # so Qt's QML tooling doesn't assume a static Qt build and go looking
    # for static QML plugin targets that don't exist in this (dynamic)
    # system Qt install.
    set(BUILD_SHARED_LIBS ON)

    # --- seabass_edit: the staged-edit machinery, Qt Core only ---
    #
    # One save's worth of shared state (SaveContext), the loop that
    # applies staged changes (runSaveLoop), the scratch-copy sessions
    # (FormatWriteSession), the catalog scan cache, and one class per
    # kind of staged edit under edit/changes/.
    #
    # Separate from the GUI target on purpose: a change class is the unit
    # a page stages and the save loop applies, so it is also the unit a
    # test has to be able to construct. While these lived as file-local
    # classes inside the controllers, five of the nine editing features
    # could not be driven from a test at all (docs/real-data-testing.md).
    # Qt Core is the whole Qt dependency -- no widgets, no QML, no event
    # loop -- so a plain C++ test links this and stages real work.
    # Keeping the system awake while a stick is written (gui/sleep_inhibitor)
    # asks logind over D-Bus on Linux. Windows uses a power request, which
    # needs nothing beyond kernel32.
    if(UNIX AND NOT APPLE)
        find_package(Qt6 REQUIRED COMPONENTS DBus)
    endif()

    add_library(seabass_edit STATIC
        src/gui/library_catalog_cache.hpp
        src/gui/library_catalog_cache.cpp
        src/gui/onelibrary_cue_writer_adapter.hpp
        src/gui/edit/pending_change.hpp
        src/gui/edit/save_context.hpp
        src/gui/edit/save_context.cpp
        src/gui/edit/stick_trouble_notes.hpp
        src/gui/edit/stick_trouble_notes.cpp
        src/gui/edit/stick_write_costs.cpp
        src/gui/edit/save_loop.hpp
        src/gui/edit/save_loop.cpp
        src/gui/edit/save_activity.hpp
        src/gui/edit/save_activity.cpp
        src/gui/edit/carry_on_check.hpp
        src/gui/edit/carry_on_check.cpp
        src/gui/edit/carry_on_check_sqlite.cpp
        src/gui/edit/track_import_staging.cpp
        src/gui/edit/playlist_import_section.hpp
        src/gui/edit/playlist_import_section.cpp
        src/gui/edit/rekordbox_baseline_ledger.hpp
        src/gui/edit/rekordbox_baseline_ledger.cpp
        src/gui/edit/genres_after_commit.hpp
        src/gui/edit/genres_after_commit.cpp
        src/gui/edit/engine_tag_staging.hpp
        src/gui/edit/engine_tag_staging.cpp
        src/gui/edit/staged_edits_store.hpp
        src/gui/edit/staged_edits_store.cpp
        src/gui/edit/unfinished_restores.hpp
        src/gui/edit/unfinished_restores.cpp
        src/gui/edit/failed_flushes.hpp
        src/gui/edit/failed_flushes.cpp
        src/gui/sleep_inhibitor.hpp
        src/gui/sleep_inhibitor.cpp
        src/gui/edit/format_write_session.hpp
        src/gui/edit/format_write_session.cpp
        src/gui/edit/changes/change_helpers.hpp
        src/gui/edit/changes/change_helpers.cpp
        src/gui/edit/changes/add_cue_change.hpp
        src/gui/edit/changes/add_cue_change.cpp
        src/gui/edit/changes/cleanup_group_change.hpp
        src/gui/edit/changes/moved_tag_links.hpp
        src/gui/edit/changes/moved_tag_links.cpp
        src/gui/edit/changes/cleanup_group_change.cpp
        src/gui/edit/changes/copy_cues_change.hpp
        src/gui/edit/changes/copy_cues_change.cpp
        src/gui/edit/changes/staged_track_check.hpp
        src/gui/edit/changes/staged_track_check.cpp
        src/gui/edit/changes/delete_orphan_change.hpp
        src/gui/edit/changes/delete_orphan_change.cpp
        src/gui/edit/changes/align_playlist_change.cpp
        src/gui/edit/changes/owned_change.hpp
        src/gui/edit/changes/owned_change.cpp
        src/gui/edit/changes/record_rekordbox_baseline_change.hpp
        src/gui/edit/changes/record_rekordbox_baseline_change.cpp
        src/gui/edit/changes/analysis_ledger_record.hpp
        src/gui/edit/changes/analysis_ledger_record.cpp
        src/gui/edit/changes/add_engine_track_change.hpp
        src/gui/edit/changes/add_engine_track_change.cpp
        src/gui/edit/changes/import_track_change.cpp
        src/gui/edit/files_by_place.hpp
        src/gui/edit/files_by_place.cpp
        src/gui/edit/backup_update_overview.hpp
        src/gui/edit/backup_update_overview.cpp
        src/gui/edit/damaged_audio.hpp
        src/gui/edit/damaged_audio.cpp
        src/gui/edit/changes/reanalyse_track_change.hpp
        src/gui/edit/changes/reanalyse_track_change.cpp
        src/gui/edit/changes/kept_analysis_save.hpp
        src/gui/edit/changes/kept_analysis_save.cpp
        src/gui/edit/changes/cue_origins_save.hpp
        src/gui/edit/changes/cue_origins_save.cpp
        src/gui/edit/changes/restore_analysis_change.hpp
        src/gui/edit/changes/restore_analysis_change.cpp
        src/gui/edit/changes/restore_backed_up_analysis_change.hpp
        src/gui/edit/changes/restore_backed_up_analysis_change.cpp
        src/gui/edit/changes/remove_engine_track_change.hpp
        src/gui/edit/changes/remove_engine_track_change.cpp
        src/gui/edit/changes/engine_playlist_changes.hpp
        src/gui/edit/changes/engine_playlist_changes.cpp
        src/gui/edit/changes/engine_tag_tree_change.hpp
        src/gui/edit/changes/engine_tag_tree_change.cpp
        src/gui/edit/changes/engine_membership_change.hpp
        src/gui/edit/changes/engine_membership_change.cpp
        src/gui/edit/changes/playlist_edit_changes.cpp
        src/gui/edit/changes/delete_tracks_change.cpp
        src/gui/edit/changes/analysis_folder_move.cpp
        src/gui/edit/changes/analysis_folder_move.hpp
        src/gui/edit/changes/fix_analysis_folder_change.cpp
        src/gui/edit/changes/fix_analysis_folder_change.hpp
        src/gui/edit/changes/moved_file_changes.cpp
        src/gui/edit/changes/remove_import_leftover_change.hpp
        src/gui/edit/changes/remove_import_leftover_change.cpp
        src/gui/edit/changes/remove_unused_files_change.hpp
        src/gui/edit/changes/remove_unused_files_change.cpp
        src/gui/edit/changes/track_field_edit_change.hpp
        src/gui/edit/changes/track_field_edit_change.cpp
        src/gui/edit/changes/cue_pad_edit.hpp
        src/gui/edit/changes/cue_pad_edit.cpp
        src/gui/edit/changes/cue_pad_change.hpp
        src/gui/edit/changes/cue_pad_change.cpp
        src/gui/edit/changes/track_rows.hpp
        src/gui/edit/changes/edited_file.hpp
        src/gui/edit/changes/edited_file.cpp
        src/gui/edit/changes/track_rows.cpp
        src/gui/edit/changes/level_cue_table_change.cpp
        src/gui/edit/changes/remove_dangling_playlist_entries_change.cpp
        src/gui/edit/changes/repoint_playlist_entries_change.cpp
        src/gui/edit/changes/device_setting_change.hpp
        src/gui/edit/changes/device_setting_change.cpp
        src/gui/edit/changes/merge_cues_change.hpp
        src/gui/edit/changes/merge_cues_change.cpp
        src/gui/edit/changes/restore_backups_change.hpp
        src/gui/edit/changes/restore_backups_change.cpp
        src/gui/edit/changes/restore_metadata_change.hpp
        src/gui/edit/changes/restore_metadata_change.cpp
        src/gui/edit/changes/remove_junk_cue_change.hpp
        src/gui/edit/changes/remove_junk_cue_change.cpp
        src/gui/edit/changes/align_cues_change.hpp
        src/gui/edit/changes/align_cues_change.cpp
        src/gui/edit/changes/put_back_cues_change.hpp
        src/gui/edit/changes/put_back_cues_change.cpp
        src/gui/edit/changes/repair_artwork_change.hpp
        src/gui/edit/changes/repair_artwork_change.cpp
        src/gui/artwork_rescue_sources.hpp
        src/gui/artwork_rescue_sources.cpp
        src/gui/edit/changes/fill_sample_rate_change.hpp
        src/gui/edit/changes/fill_sample_rate_change.cpp
        src/gui/edit/changes/copy_analysis_change.hpp
        src/gui/edit/changes/copy_analysis_change.cpp
        src/gui/edit/changes/mark_rekordbox_imported_change.hpp
        src/gui/edit/changes/mark_rekordbox_imported_change.cpp
        src/gui/edit/changes/repair_issue_change.hpp
        src/gui/edit/changes/repair_issue_change.cpp
        src/gui/edit/changes/sync_plan_change.hpp
        src/gui/edit/changes/sync_plan_change.cpp
        src/gui/edit/changes/cue_offset_repair_change.cpp
    )
    target_include_directories(seabass_edit PUBLIC src)
    # The import reads playlist files (#461, playlist_import_look.cpp).
    target_link_libraries(seabass_edit PUBLIC seabass_playlist_file_qt)
    target_link_libraries(seabass_edit PUBLIC seabass_core Qt6::Core)
    if(UNIX AND NOT APPLE)
        target_link_libraries(seabass_edit PUBLIC Qt6::DBus)
    endif()
    # RepairArtworkChange asks ArtworkRescueSources for a cover, so the
    # sources live here with it: in the GUI's own list, any other user of
    # this library failed to link. TagLib travels with it, PUBLIC, because
    # the embedded-artwork source is behind SEABASS_HAVE_TAGLIB -- compiled
    # without the definition it would drop out without a word.
    if(TARGET seabass_taglib)
        target_link_libraries(seabass_edit PUBLIC seabass_taglib)
    endif()

    # Times a real staged save against a real stick -- the wall-clock half
    # of the write-path work, which the corpus runner's counts cannot
    # answer. Writes only inside <stick>/.seabass-savebench/.
    add_executable(staged_save_bench tools/staged_save_bench.cpp)
    target_include_directories(staged_save_bench PRIVATE src)
    # SQLite::SQLite3 here for the same reason as the libdjinterop_engine_*
    # test targets above: DjInterop's own object files need sqlite3's
    # symbols resolved from somewhere in the final link, and MSVC's linker,
    # unlike MinGW's, does not reliably pull them from seabass_core's own
    # bundled-amalgamation object file through two levels of static-library
    # indirection (staged_save_bench -> seabass_edit -> seabass_core).
    target_link_libraries(staged_save_bench PRIVATE seabass_edit Qt6::Core SQLite::SQLite3)

    # The undo copy of an Analyse again save on a stick built from the
    # 1161-track fixture: what it declares, copies and writes, and where
    # the time goes. Not built by default and not a test.
    if(UNIX)
        add_executable(undo_copy_bench EXCLUDE_FROM_ALL tools/undo_copy_bench.cpp)
        target_include_directories(undo_copy_bench PRIVATE src)
        target_compile_definitions(undo_copy_bench PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
        target_link_libraries(undo_copy_bench PRIVATE seabass_edit Qt6::Core SQLite::SQLite3 ZLIB::ZLIB)
    endif()

    # What the look at export.pdb before a Save after a cut-off one costs
    # (#428). Not built by default and not a test.
    add_executable(export_pdb_check_timing EXCLUDE_FROM_ALL tools/export_pdb_check_timing.cpp)
    target_include_directories(export_pdb_check_timing PRIVATE src)
    target_link_libraries(export_pdb_check_timing PRIVATE seabass_edit)

    # Times a catalog read stage by stage (Tracks, Cues, Full) through the
    # GUI's own cache against a real stick, read-only. The evidence for the
    # progressive read: what a page pays before it can show a track.
    add_executable(catalog_stage_timing tools/catalog_stage_timing.cpp src/gui/library_catalog_cache.cpp)
    target_include_directories(catalog_stage_timing PRIVATE src)
    target_link_libraries(catalog_stage_timing PRIVATE seabass_core Threads::Threads SQLite::SQLite3)

    add_subdirectory(src/gui)
    if(TARGET seabass_audio_qt)
        target_link_libraries(seabass PRIVATE seabass_audio_qt)
    endif()
    if(TARGET seabass_recording_qt)
        target_link_libraries(seabass PRIVATE seabass_recording_qt)
    endif()
    if(TARGET seabass_taglib)
        target_link_libraries(seabass PRIVATE seabass_taglib)
    endif()
    target_compile_definitions(seabass PRIVATE
        $<$<BOOL:${SEABASS_EXPERIMENTAL}>:SEABASS_EXPERIMENTAL_BUILD>)

    # --- QtQuickTest: QML-level UI tests (component behavior, not the ---
    # --- domain/controller logic the C++ tests above already cover) ---
    #
    # Qt6Test_FOUND/Qt6QuickTest_FOUND are set by the OPTIONAL_COMPONENTS
    # find_package call above whether or not they were found.
    # QuickTest only for the QML suite; Test for the C++ tests that link
    # it as well, so SEABASS_QML_TESTS=OFF still needs that one.
    if(SEABASS_TESTS AND NOT (Qt6Test_FOUND AND (Qt6QuickTest_FOUND OR NOT SEABASS_QML_TESTS)))
        message(FATAL_ERROR
            "Qt6 Test/QuickTest not found, so seabass_qml_tests cannot be built and "
            "its QML tests would not run.\n"
            "  Debian/Ubuntu: apt install qt6-declarative-dev libqt6quicktest6-dev\n"
            "  Fedora:        dnf install qt6-qtdeclarative-devel\n"
            "  MSYS2/UCRT64:  pacman -S mingw-w64-ucrt-x86_64-qt6-declarative\n"
            "To build without the QML suite, configure with -DSEABASS_QML_TESTS=OFF "
            "(the C++ tests still need Qt6 Test); without any tests at all, with "
            "-DSEABASS_TESTS=OFF.")
    endif()
    if(SEABASS_TESTS AND SEABASS_QML_TESTS)
        # A separate, test-only "SeabassGui" module registration (URI, and
        # the exact QML files under test, listed again here) rather than
        # reusing seabass's own qt_add_qml_module() call: that one is
        # scoped to the `seabass` executable target, not a separately
        # linkable library, so there's nothing for a second binary to
        # import. Both targets registering the same URI is fine -- they're
        # two independent, self-contained binaries, no shared linkage,
        # same as how every C++ domain test below lists just the .cpp
        # files it needs instead of linking one shared library.
        #
        # Test *.qml files themselves are NOT compiled in here --
        # QUICK_TEST_MAIN scans a real directory for tst_*.qml at run time
        # (see the -input arg on the add_test() call below), so editing/
        # adding a test doesn't need a rebuild, only the components-under-
        # test do.
        qt_add_executable(seabass_qml_tests tests/qml/qml_test_main.cpp tests/qml/storm_fixture.hpp
            tests/qml/engine_grid_fixture.hpp)
        # Must run before qt_add_qml_module() -- it reads this property at
        # call time (see src/gui/CMakeLists.txt's own comment on the exact
        # same ordering requirement for the real seabass target). Set
        # after instead, Theme.qml compiles as a plain (non-singleton)
        # type, and every bare `Theme.xxx` reference elsewhere silently
        # evaluates to undefined rather than erroring -- confusing to
        # track down the first time.
        set_source_files_properties(src/gui/qml/Theme.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
        # Same ordering requirement as Theme.qml above -- must run before
        # qt_add_qml_module() or CamelotWheelPosition silently registers as
        # a plain (non-singleton) type and every `CamelotWheelPosition.x`
        # style access in CamelotWheelPopup.qml goes undefined.
        set_source_files_properties(src/gui/qml/CamelotWheelPosition.qml
            PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
        # And FormatLabels, which was missing here while the real target
        # had it -- so `FormatLabels.label(...)` was not undefined-but-
        # harmless in tests, it was a TypeError on a plain type. Nothing
        # caught it because no test had rendered a component that calls
        # it until tst_UnreferencedFilesNotice did.
        set_source_files_properties(src/gui/qml/FormatLabels.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
        set_source_files_properties(src/gui/qml/CamelotWheelHost.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
        set_source_files_properties(src/gui/qml/ProgressAreas.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
        set_source_files_properties(src/gui/qml/OpenWaveform.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
        set_source_files_properties(src/gui/qml/OpenEdits.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
        set_source_files_properties(src/gui/qml/WindowToast.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
        # The rows' zoom stops: a plain type here left every size undefined.
        set_source_files_properties(src/gui/qml/RowSizes.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)

        # The same module the app registers (see src/gui/CMakeLists.txt's
        # SEABASS_GUI_* lists): every page with its real controller, so
        # tests/qml-live/ can drive the real code against a real stick.
        # The app registers this from src/gui/, so it resolves to
        # qrc:/qt/qml/SeabassGui/qml/icons/... and that is the URL the QML
        # asks for. Registered from the root it would land two directories
        # deeper and every page showing the logo would render a blank box
        # under test while being perfectly fine in the app -- a difference
        # between test and app that is invisible until someone looks at a
        # screenshot and mistrusts it.
        set_source_files_properties(src/gui/qml/icons/seabass_mascot.png
            PROPERTIES QT_RESOURCE_ALIAS qml/icons/seabass_mascot.png)
        set_source_files_properties(src/gui/qml/icons/seabass_icon.png
            PROPERTIES QT_RESOURCE_ALIAS qml/icons/seabass_icon.png)
        set_source_files_properties(src/gui/qml/icons/kde.svg
            PROPERTIES QT_RESOURCE_ALIAS qml/icons/kde.svg)
        set_source_files_properties(src/gui/qml/icons/damaged_audio.svg
            PROPERTIES QT_RESOURCE_ALIAS qml/icons/damaged_audio.svg)
        # Same aliasing, same reason: DonationPage asks for
        # qrc:/qt/qml/SeabassGui/qml/images/sebas.png, which is where the
        # app's own module puts it. Without the alias the portrait is a
        # blank circle under test and perfect in the app, which is the
        # exact failure the comment above describes.
        set_source_files_properties(src/gui/qml/images/sebas.png
            PROPERTIES QT_RESOURCE_ALIAS qml/images/sebas.png)
        foreach(icon IN LISTS SEABASS_GUI_ICONS_FROM_ROOT SEABASS_GUI_FONTS_FROM_ROOT)
            string(REPLACE "src/gui/" "" iconAlias "${icon}")
            set_source_files_properties(${icon} PROPERTIES QT_RESOURCE_ALIAS ${iconAlias})
        endforeach()
        qt_add_qml_module(seabass_qml_tests
            URI SeabassGui
            VERSION 1.0
            QML_FILES
                ${SEABASS_GUI_QML_FILES_FROM_ROOT}
            RESOURCES
                src/gui/qml/icons/seabass_mascot.png
                src/gui/qml/icons/seabass_icon.png
                src/gui/qml/icons/kde.svg
                src/gui/qml/icons/damaged_audio.svg
                src/gui/qml/images/sebas.png
                ${SEABASS_GUI_ICONS_FROM_ROOT}
                ${SEABASS_GUI_FONTS_FROM_ROOT}
            SOURCES
                ${SEABASS_GUI_SOURCES_FROM_ROOT}
        )
        target_link_libraries(seabass_qml_tests PRIVATE
            seabass_core
            seabass_edit
            # ArtworkFixture.writeScatteredBeatWav: a track whose grid
            # shape the metronome's tests know.
            seabass_synth_track
            # The app's controls style, for the same reason the app links
            # it: applyDefaultControlsStyle() asks for SeabassStyle, and a
            # binary that does not carry the module fails every page with
            # "module SeabassStyle is not installed" -- which is what the
            # whole QML suite did the first time this landed. A suite
            # running under a style the app never uses is testing a
            # different program; a suite that cannot find the style at all
            # is testing nothing.
            seabass_styleplugin
            Qt6::QuickTest
            Qt6::Core
            Qt6::Gui
            Qt6::Qml
            Qt6::Quick
            Qt6::QuickControls2
            Qt6::QuickLayouts
            Qt6::QuickDialogs2
            Qt6::Multimedia
            Qt6::Concurrent
            Qt6::Svg
            # The update check, and nothing else: Seabass makes no other
            # network request. See gui/update_checker.hpp.
            Qt6::Network
            # ArtworkFixture builds a small Engine database for the
            # cover-art page's tests.
            SQLite::SQLite3
        )
        # The audio probes, for the same reason the icons are aliased
        # above: what the tests render has to be what the app renders.
        # seabass_audio_qt carries SEABASS_HAVE_QT_AUDIO as a PUBLIC
        # definition, and Preferences draws a "this build cannot decode
        # audio" line when it is absent -- so without this the tests
        # screenshot a warning the real app never shows, and a screenshot
        # nobody can trust is worse than no screenshot.
        if(SEABASS_HAVE_SDL3)
            target_link_libraries(seabass_qml_tests PRIVATE SDL3::SDL3)
            target_compile_definitions(seabass_qml_tests PRIVATE SEABASS_HAVE_SDL3=1)
        endif()
        if(TARGET seabass_audio_qt)
            target_link_libraries(seabass_qml_tests PRIVATE seabass_audio_qt)
        endif()
        if(TARGET seabass_recording_qt)
            target_link_libraries(seabass_qml_tests PRIVATE seabass_recording_qt)
        endif()
        # See the find_package(Qt6 ...) call above for why these two are
        # conditional rather than in the list above.
        if(TARGET Qt6::QuickEffects)
            target_link_libraries(seabass_qml_tests PRIVATE Qt6::QuickEffects)
        endif()
        if(TARGET Qt6::QuickShapes)
            target_link_libraries(seabass_qml_tests PRIVATE Qt6::QuickShapes)
        endif()
        # The generated qmltyperegistrations.cpp #includes each QML_ELEMENT
        # header via <angle brackets> (see e.g. seabass_qmltyperegistrations.cpp
        # in the build dir), resolved against the include path -- src/gui/
        # itself needs to be on it for <system_font_metrics.hpp> to resolve.
        target_include_directories(seabass_qml_tests PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/gui
            ${CMAKE_SOURCE_DIR}/src/gui/edit)
        # Same experimental setting the application target is built with.
        # Without this the QML tests always compiled the stable-only
        # variant of AppSettingsController while the default build of the
        # app ships the experimental one, so no QML test could reach an
        # experimental-gated section of a page -- including the whole
        # "Full stick backups" group on AppSettingsPage.
        target_compile_definitions(seabass_qml_tests PRIVATE
            $<$<BOOL:${SEABASS_EXPERIMENTAL}>:SEABASS_EXPERIMENTAL_BUILD>)
        # ItemViewFixture reads a ListView's private bookkeeping, which is
        # where the Browse wheel crash lived (tst_ScanPageStorm). Optional:
        # a Qt without its private headers builds the suite without it.
        find_package(Qt6 QUIET COMPONENTS QuickPrivate QmlModelsPrivate)
        if(TARGET Qt6::QuickPrivate AND TARGET Qt6::QmlModelsPrivate)
            target_link_libraries(seabass_qml_tests PRIVATE Qt6::QuickPrivate Qt6::QmlModelsPrivate)
            target_compile_definitions(seabass_qml_tests PRIVATE SEABASS_HAVE_QUICK_PRIVATE=1)
        endif()

        # The same shader the app carries, at the same URL -- see
        # src/gui/CMakeLists.txt. BASE drops the src/gui/ this target's
        # root-relative path would otherwise put into it.
        if(Qt6ShaderTools_FOUND)
            qt_add_shaders(seabass_qml_tests "seabass_shaders"
                PREFIX "/seabass"
                BASE src/gui
                FILES src/gui/shaders/track_ring.frag src/gui/shaders/rounded_art.frag)
        endif()
        # Both QML suites want a display; look for the thing that gives
        # them one before either is registered.
        find_program(SEABASS_XVFB_RUN xvfb-run)

        # On Linux these are requirements, not preferences. Without
        # xvfb-run there is no display and every shader-drawn item is
        # simply absent; without Qt6 ShaderTools the shader is not built
        # into the binary at all. Either way the ring, the watermark and
        # the fullscreen player go untested while the suite reports
        # green -- and the tests that would have noticed now ask the
        # platform what it can do, so they take the "nothing is drawn"
        # branch and agree with it. A build that cannot test the shader
        # should say so before the tests run, not after they pass.
        if(UNIX AND NOT APPLE)
            if(NOT SEABASS_XVFB_RUN)
                message(FATAL_ERROR
                    "xvfb-run not found, and SEABASS_QML_TESTS=ON. The QML tests run on a real display so that "
                    "shader-drawn items are actually drawn. Install it (Debian/Ubuntu: xvfb), or configure "
                    "with -DSEABASS_QML_TESTS=OFF if you do not want the QML tests.")
            endif()
            if(NOT Qt6ShaderTools_FOUND)
                message(FATAL_ERROR
                    "Qt6 ShaderTools not found, and SEABASS_QML_TESTS=ON. Without it TrackRing's shader is not "
                    "compiled into the test binary and everything drawn with it silently disappears. "
                    "Install it (Debian/Ubuntu: qt6-shadertools-dev), or configure with -DSEABASS_QML_TESTS=OFF.")
            endif()
        endif()

        # On a real display, not offscreen. The offscreen platform draws
        # no ShaderEffect at all -- silently, the item is simply empty --
        # so every page this project checks by rendering it was checked
        # without the one part of it that needs a GPU, and the tests that
        # noticed had to assert the ABSENCE of the ring rather than the
        # ring. Xvfb with Mesa's software OpenGL costs no GPU, gives the
        # same pixels on every machine, and renders what a user sees.
        #
        # XDG_CONFIG_HOME is redirected because the QML tests build real
        # controllers, and AppSettingsController is backed by QSettings --
        # without this a test could read, or a future one write, the
        # developer's own Seabass settings.
        if(SEABASS_XVFB_RUN)
            # The style is pinned, which it never had to be offscreen:
            # that platform offered no style hint, so every machine got
            # Basic. On a real display the KDE platform theme answers
            # with Breeze, which has its own metrics -- so the same
            # pixel assertions would measure Breeze here and Basic in a
            # container, and a green run on one would say nothing about
            # the other. Override it deliberately (QT_QUICK_CONTROLS_STYLE
            # in the environment) to look at the app in its desktop
            # style; the suite itself compares like with like.
            set(_seabass_qml_test_env
                "QT_QPA_PLATFORM=xcb;QSG_RHI_BACKEND=opengl;LIBGL_ALWAYS_SOFTWARE=1;QT_QUICK_CONTROLS_STYLE=Basic;SEABASS_SHADER_EXPECTED=1;XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/qml-test-config")
        else()
            # No xvfb-run: fall back to offscreen rather than register
            # nothing, and say so loudly. A build that tests every page
            # without a shader is worth having; one that tests no page is
            # not, and a silent gap is how this was missed for months.
            message(WARNING "xvfb-run not found: seabass_qml_tests falls back to the offscreen platform, "
                "where no ShaderEffect draws. The ring, the watermark and anything else shader-drawn "
                "go untested in this build.")
            # No style named here, on purpose. The harness calls
            # gui::applyDefaultControlsStyle(), which is the same
            # function main.cpp calls, so the suite runs under whatever
            # the app would run under on this platform and the two
            # cannot drift apart.
            #
            # Naming one here would defeat that: the shared call returns
            # early when QT_QUICK_CONTROLS_STYLE is already set, so
            # pinning Material for macOS -- which this did for a few
            # hours -- would leave the one platform that most needs the
            # shared code path as the one platform that never runs it.
            #
            # The xcb branch above still pins Basic. That is deliberate
            # and different: Linux leaves the style to KDE's platform
            # integration, so there is no single answer to share, and the
            # suite pins one to compare like with like.
            set(_seabass_qml_test_env "QT_QPA_PLATFORM=offscreen;XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/qml-test-config")
        endif()
        # MSVC only: the offscreen platform's font backend needs pointing
        # at real font files explicitly on Windows, unlike the "windows"
        # platform (which uses DirectWrite directly, no directory needed)
        # or MSYS2's Qt (whose offscreen plugin resolves fonts through the
        # fontconfig it's built against). Without this, EVERY glyph in
        # every QML test renders as a same-width tofu box -- confirmed
        # directly with a screenshot -- which is indistinguishable from
        # the app itself at a glance but silently wrecks every pixel
        # measurement downstream (text width, centering, elision): seven
        # pixel-measurement cases across five pages failed on Windows
        # this way, some by over a hundred pixels, none of them a real
        # layout bug. Confirmed fixed with the same screenshot once this
        # was set. $ENV{SystemRoot} rather than a literal C:/Windows,
        # since that's not guaranteed on every Windows install.
        # Every screenshot case skipped without this, and a skip proves
        # nothing: fourteen of them, one per page, sitting at "SKIP:
        # SEABASS_SCREENSHOT_DIR not set" in every run this project has
        # ever done. They render a page and grab it, so running them
        # catches a page that throws, fails to render or produces an
        # empty grab -- none of which the assertions elsewhere look for.
        # The PNGs are a by-product worth having too: this project's
        # standard for a UI claim is a real offscreen screenshot, and
        # they now exist after every test run rather than only when
        # somebody remembers the variable.
        file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/screenshots")
        list(APPEND _seabass_qml_test_env "SEABASS_SCREENSHOT_DIR=${CMAKE_CURRENT_BINARY_DIR}/screenshots")
        # No lane may see a stick plugged into this computer: the home page
        # under test scans the first one it is given and its Full read
        # writes a duration cache onto the stick (media_factory.cpp).
        list(APPEND _seabass_qml_test_env "SEABASS_IGNORE_REMOVABLE_MEDIA=1")
        if(MSVC)
            list(APPEND _seabass_qml_test_env "QT_QPA_FONTDIR=$ENV{SystemRoot}/Fonts")
        endif()
        if(WIN32)
            # With no console attached, Qt sends log output and QtQuickTest's
            # PASS/FAIL report to OutputDebugString, where ctest never sees
            # it: a failing run looks like an empty log and exit code 1.
            list(APPEND _seabass_qml_test_env "QT_FORCE_STDERR_LOGGING=1")
        endif()

        # One ctest entry per tst_*.qml file, not one for the directory.
        #
        # The suite was a single entry: 1,756 s of linux:build-test's
        # 3,405 s of tests on the 1.0.1 tag, run on one core while the
        # others sat idle, under a TIMEOUT that had to grow with every
        # page (2,400 s, and 3,000 s on Windows, where a Debug build hit
        # it). A failure said "seabass_qml_tests failed" and nothing about
        # which of 99 files, and nothing could run beside it. Each file
        # now runs as its own process, so ctest -j runs them side by side,
        # a failure names its file, and each file has a bound that fits it.
        #
        # QtQuickTest's -input takes a file as well as a directory, on
        # every platform, and resolves a file's imports from its own
        # directory, so a file runs alone exactly as it ran beside the
        # others. The harness (qml_test_main.cpp) makes a fresh settings
        # directory for every process and every entry gets its own
        # SEABASS_HOME (see the loop near the end of this file), so files
        # running at once share no state; the screenshots they save have
        # names of their own.
        #
        # CONFIGURE_DEPENDS: a new tst_*.qml file is picked up by the next
        # build, without anyone remembering to re-run cmake. Nothing is
        # compiled for it, as before.
        #
        # No RESOURCE_LOCK on the display. Each entry starts its own
        # `xvfb-run -a`, and two of them can pick the same free display
        # number; the Xvfb that loses exits with "Server is already
        # active", and xvfb-run -a then moves on to the next number and
        # tries again (the retry loop in Debian/Ubuntu's xvfb-run, read in
        # 2:21.1.12-1ubuntu1.9). The lock this suite took instead made
        # every QML entry wait for every other one, which is the opposite
        # of what splitting them is for.
        #
        # That retry is not in every xvfb-run. On openSUSE Tumbleweed the
        # first twelve entries of a `ctest -j 12` all took :99, and the
        # eleven that lost failed in three seconds with "could not connect
        # to display :99" (KDE CI, pipeline 1418408: 27 entries in all).
        # So each entry also gets a number of its own to start from, with
        # -n: 200, 201, and so on. -a still looks further from there when
        # the number is taken, by a second ctest on the same machine, say.
        #
        # PROCESSORS 1: a file keeps about one core busy, software GL
        # included. Measured on a Linux Debug build (2026-11-10), CPU time
        # over wall time: tst_CueTablePage 47.8 s in 44.0 s, the heaviest;
        # tst_PlaylistSummary 4.2 s in 99.7 s, which spends its time
        # waiting; tst_ArtworkImagePixels 0.5 s in 25.9 s.
        #
        # TIMEOUT: 600 s for a file. The slowest on a Linux Debug build at
        # ctest -j3 (2026-11-10) took 108 s (tst_MatchingPage under
        # org.kde.desktop), then tst_PlaylistSummary at 100 s and
        # tst_RekordboxExportSyncPage at 93 s; the 202 QML entries took
        # 1,810 s together. The old figures for the whole suite, for scale:
        # about 1,020 cases took ~1,940 s on the Windows shakedown laptop's
        # Debug build (2026-09-29), with the scan lifetime cases at ~130 s
        # each the slowest; the Mac ran past 900 s under -j6 (Round 11,
        # 2026-11-01), so a file at five times the Linux figure still fits.
        # A file that needs more is named with its own bound in
        # _seabass_qml_slow_files (as tst_Name=seconds), from a measurement,
        # not a guess. tst_CoverArtPage: 29 s here, but 226 s on Invent's
        # Tumbleweed runner (2026-11-25), and stopped at 600 s there on a
        # run 1.7 times slower overall, two tests from its end.
        set(_seabass_qml_file_timeout 600)
        # tst_OwnRecordings: 237 to 242 s alone in a Linux build without
        # optimization on miro (2026-12-17), and past 600 s beside seven
        # other tests under ctest -j8. Split in two by topic on 2026-12-19
        # (123 s and 157 s there); both keep the bound. Windows sets its
        # own below, and the last entry for a file wins.
        # tst_PlaylistFolderEditing: 350 and 557 s in the Breeze lane under
        # ctest -j6 on miro with its disk busy (2026-12-19). 855 s alone on
        # the Windows laptop (RelWithDebInfo, 2026-12-23, its processor held
        # back by a weak charger), nearly all of it in the cases that copy a
        # stick. Those are in tst_PlaylistFolderMoves, tst_PlaylistFolderMaking
        # and tst_PlaylistFolderNames since: 191, 148 and 165 s alone there at
        # full speed. They keep the bound.
        # tst_LibraryHealthHub, tst_PlaylistNames: 258 and 251 s two at a time
        # on miro, past 600 s beside seven others (2026-12-24).
        set(_seabass_qml_slow_files tst_CoverArtPage=1200 tst_OwnRecordings=1200 tst_OwnRecordingsEdits=1200
            tst_OwnRecordingsPlaylist=1200 tst_OwnRecordingsSaves=1200 tst_PlaylistFolderMaking=1200
            tst_PlaylistFolderMoves=1200 tst_PlaylistFolderNames=1200
            tst_LibraryHealthHub=1200 tst_PlaylistNames=1200)
        set(_seabass_qml_serial_files)
        if(WIN32)
            # Seven files scan a fixture library and are slow in an MSVC
            # Debug build. Measured on the Windows shakedown laptop (two
            # cores, processor at full speed, 2026-11-20), each run alone:
            # tst_StagedScanRequests 406 s, tst_ScanPage 407 s,
            # tst_JunkCuePage 420 s, tst_ScanLifetime 492 s,
            # tst_CueTablePage 512 s, tst_RekordboxExportSyncPage 579 s,
            # and tst_LibraryHealthHub past 600 s. Under the rig's
            # ctest -j6 all seven ran out of time in Round 16 without a
            # case failing.
            #
            # A longer bound alone made it worse (tried the same day, 1800 s
            # each): no longer cut off, the seven ran beside each other
            # for 20 to 40 minutes, each three to four times slower than
            # alone (tst_ScanLifetime 1683 s, tst_LibraryHealthHub 2333 s),
            # two still ran out, the suite took 129 minutes where it had
            # taken 76, and a backup test beside them went past the rig's
            # 900 s.
            #
            # A lock between the seven, so that one runs at a time with
            # short tests in the other slots, was not enough either
            # (2026-11-21, processor at full speed throughout). The three
            # that came last ran with nothing left beside them and took
            # what they take alone (431 to 506 s). The four before them
            # ran beside five other tests on average: tst_ScanPage took
            # 827 s, and tst_CueTablePage, tst_RekordboxExportSyncPage
            # (1200 s) and tst_LibraryHealthHub (2400 s) were cut off,
            # every finished case passing. It is what runs beside them
            # that slows them, whichever tests those are, so on Windows
            # they run with nothing beside them (_seabass_qml_serial_files,
            # below), with a bound of twice the figure alone.
            # tst_CueTablePage was split in two on 2026-12-19, the rest in
            # tst_PlaylistNames; both keep the bound it had.
            list(APPEND _seabass_qml_slow_files
                tst_CueTablePage=1200
                tst_JunkCuePage=1200
                tst_LibraryHealthHub=2400
                tst_PlaylistNames=1200
                tst_RekordboxExportSyncPage=1200
                tst_RekordboxExportSyncRows=1200
                tst_ScanLifetime=1200
                tst_ScanPage=1200
                tst_ScanPageHeld=1200
                tst_ScanPageTracksList=1200
                tst_ScanPagePopup=1200
                tst_ScanPageTracks=1200
                tst_StagedScanRequests=1200)
            # tst_OwnRecordings: 75 cases, most copying a stick, keeping a
            # recording as FLAC and saving; none dominates (the slowest
            # 25 s of 433 s in cases in RelWithDebInfo, 54 s in Debug).
            # Alone on this laptop (2026-12-07): 557 s RelWithDebInfo,
            # 1139 s Debug, so past 600 s in Debug always; 1307 s by
            # 2026-12-19, hence the split. Each half takes about half of
            # that: twice the figure, and alone, as the seven above (#214).
            list(APPEND _seabass_qml_slow_files tst_OwnRecordings=1500 tst_OwnRecordingsEdits=1500
                tst_OwnRecordingsPlaylist=1500 tst_OwnRecordingsSaves=1500)
            # tst_QuitWaitsForSaves: stopped at 600 s on this laptop
            # (RelWithDebInfo, ctest -j2, 2026-12-23) with every case passed,
            # while it deleted its 39 stick copies.
            list(APPEND _seabass_qml_slow_files tst_QuitWaitsForSaves=1200)
            # These wait a fixed time for a cover to load or a scan to end
            # and lost that wait beside five other tests in the same round
            # ("property showing", "property visible", "the scan must
            # end"), while each passes alone in 2 to 38 s. A longer bound
            # does not help a test that fails before its bound, so on
            # Windows they run with nothing beside them.
            # tst_PlaylistSummary and tst_WaveformBeatGrid grab what was
            # drawn and lost that the same way on 2026-11-21 (an empty
            # mosaic, wrong tile colours, no ink where a beat number
            # belongs), having passed in every run before.
            set(_seabass_qml_serial_files
                tst_ArtworkImage
                tst_CueTablePage
                tst_JunkCuePage
                tst_LibraryHealthHub
                tst_OwnRecordings
                tst_OwnRecordingsEdits
                tst_OwnRecordingsPlaylist
                tst_OwnRecordingsSaves
                tst_PlayerBar
                tst_PlaylistNames
                tst_PlaylistSummary
                tst_RekordboxExportSyncPage
                tst_RekordboxExportSyncRows
                tst_ScanLifetime
                tst_ScanPage
                tst_ScanPageHeld
                tst_ScanPageTracksList
                tst_ScanPagePopup
                tst_ScanPageTracks
                tst_StagedScanRequests
                tst_StickProgressBars
                tst_TrackDetailPanel
                tst_WaveformBeatGrid)
        endif()
        # The files with a wall-clock bound in them get the label `timing`
        # as well as `qml` (see the label's own comment near the end of this
        # file): leaving a page within 1 s or 2.5 s while a read cannot stop
        # (the *Requests files), a list open in < 3 s, a summary within the
        # second, a stopped scan under its bound (tst_ScanLifetime), a
        # controller torn down in under half the listing's time, a track
        # shown in < 50 ms (tst_ArtistTracks), a search among 30,000 tracks'
        # My Tags (tst_MyTagViews).
        set(_seabass_qml_timing_files
            tst_ArtistTracks
            tst_BackupAdvisorRequests
            tst_MetadataBackupRequests
            tst_MetadataRestorePage
            tst_MetadataRestoreRequests
            tst_MyTagViews
            tst_PlaylistSummary
            tst_RestoreStickBackupPage
            tst_ScanLifetime
            tst_StickPerformanceRequests
            tst_WriteAndPreviewRequests)

        # seabass_add_qml_test_files(<lane> <dir> LABELS ... ENVIRONMENT ...
        #     [TIMEOUT <s>] [PROCESSORS <n>] [EXCLUDE <tst_name> ...]
        #     [ONLY <tst_name> ...])
        # registers <lane>.<tst_name> for every <dir>/tst_*.qml (or only
        # those ONLY names), on the
        # display xvfb-run gives when there is one, and on whatever the
        # environment names otherwise (offscreen on macOS and Windows).
        function(seabass_add_qml_test_files lane dir)
            cmake_parse_arguments(ARG "" "TIMEOUT;PROCESSORS" "LABELS;ENVIRONMENT;EXCLUDE;ONLY" ${ARGN})
            file(GLOB _files CONFIGURE_DEPENDS "${dir}/tst_*.qml")
            if(NOT _files)
                message(FATAL_ERROR "No tst_*.qml in ${dir}: the ${lane} lane would register nothing.")
            endif()
            foreach(_file IN LISTS _files)
                get_filename_component(_name "${_file}" NAME_WE)
                if(_name IN_LIST ARG_EXCLUDE)
                    continue()
                endif()
                if(ARG_ONLY AND NOT _name IN_LIST ARG_ONLY)
                    continue()
                endif()
                set(_test "${lane}.${_name}")
                if(SEABASS_XVFB_RUN)
                    # A display number of its own to start looking from
                    # (see "No RESOURCE_LOCK on the display", above).
                    # -terminate 10: the display ends itself 10 s after
                    # the test has gone. xvfb-run ends it otherwise, but
                    # not when the run is killed: that left one for good.
                    get_property(_display GLOBAL PROPERTY SEABASS_QML_NEXT_DISPLAY)
                    if(NOT _display)
                        set(_display 200)
                    endif()
                    add_test(NAME ${_test}
                        COMMAND ${SEABASS_XVFB_RUN} -a -n ${_display} -s "-screen 0 1280x1024x24 -terminate 10"
                            $<TARGET_FILE:seabass_qml_tests> -input "${_file}")
                    math(EXPR _display "${_display} + 1")
                    set_property(GLOBAL PROPERTY SEABASS_QML_NEXT_DISPLAY ${_display})
                else()
                    add_test(NAME ${_test} COMMAND seabass_qml_tests -input "${_file}")
                endif()
                set(_labels ${ARG_LABELS})
                if(_name IN_LIST _seabass_qml_timing_files)
                    list(APPEND _labels timing)
                endif()
                set(_timeout ${ARG_TIMEOUT})
                foreach(_slow IN LISTS _seabass_qml_slow_files)
                    if(_slow MATCHES "^${_name}=([0-9]+)$")
                        set(_timeout ${CMAKE_MATCH_1})
                    endif()
                endforeach()
                set_tests_properties(${_test} PROPERTIES
                    ENVIRONMENT "${ARG_ENVIRONMENT}"
                    LABELS "${_labels}"
                    TIMEOUT ${_timeout}
                    PROCESSORS ${ARG_PROCESSORS})
                if(_name IN_LIST _seabass_qml_serial_files)
                    # First in the run as well: at the end they fell in the
                    # hours a laptop left alone slows its processor down
                    # (2026-11-21, nine of them never reached in 2.5 h).
                    set_tests_properties(${_test} PROPERTIES RUN_SERIAL TRUE COST 100000)
                endif()
            endforeach()
        endfunction()

        seabass_add_qml_test_files(seabass_qml_tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/qml"
            LABELS qml
            ENVIRONMENT ${_seabass_qml_test_env}
            TIMEOUT ${_seabass_qml_file_timeout}
            PROCESSORS 1)

        # The lanes under a second style (desktop style, Fluent, and the
        # storm's desktop-style lane) carry the label extra_style besides
        # their own: tools/test-quick.sh leaves them out (-LE extra_style)
        # for the runs between changes, the gate runs everything.
        # The same suite again, under the style the Linux build actually
        # starts with. The pinned lane above compares pixels like with
        # like across machines; this one answers a different question --
        # does the program a Linux user runs behave -- and the two
        # answers have already differed. Under org.kde.desktop the
        # playlist picker's rows came out zero wide and could not be
        # clicked at all, three pages failed to instantiate on a
        # TypeError thrown inside the style's own ComboBox, and none of
        # it was visible from the pinned lane. That is what seabass#18
        # asked for and it stayed open for months because nobody had a
        # lane to run it in.
        #
        # Registered only where the style is installed, so a container
        # without kf6-qqc2-desktop-style skips the lane rather than
        # failing it. One entry per file, as above.
        if(SEABASS_XVFB_RUN)
            find_path(SEABASS_KDE_STYLE_QMLDIR "org/kde/desktop/qmldir"
                HINTS ${QT6_INSTALL_PREFIX}/${QT6_INSTALL_QML} /usr/lib/${CMAKE_LIBRARY_ARCHITECTURE}/qt6/qml
                      /usr/lib/qt6/qml
                NO_CACHE)
            if(SEABASS_KDE_STYLE_QMLDIR)
                # Its own screenshot directory, not the pinned lane's.
                # The two lanes render the same pages under different
                # styles and save under the same names, so sharing one
                # would leave whichever ran last, and a screenshot whose
                # style you cannot tell is not evidence of anything.
                #
                # This lane had none at all, which is the gap that left
                # seabass#45 undecidable: the one lane where a style
                # question can be answered was the one lane that saved
                # no pixels.
                file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/screenshots-desktop-style")
                # Software GL on every frame: 1,425 cases took 913 s on
                # their own on the rig laptop (2026-11-01), past the rig's
                # 900 s, which killed Round 11's run near its end; that was
                # one entry, and is now 99 with the bounds above.
                seabass_add_qml_test_files(seabass_qml_desktop_style_tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/qml"
                    LABELS qml extra_style
                    ENVIRONMENT "QT_QPA_PLATFORM=xcb;QSG_RHI_BACKEND=opengl;LIBGL_ALWAYS_SOFTWARE=1;QT_QUICK_CONTROLS_STYLE=org.kde.desktop;SEABASS_SHADER_EXPECTED=1;XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/qml-desktop-style-config;SEABASS_SCREENSHOT_DIR=${CMAKE_CURRENT_BINARY_DIR}/screenshots-desktop-style;SEABASS_IGNORE_REMOVABLE_MEDIA=1"
                    TIMEOUT ${_seabass_qml_file_timeout}
                    PROCESSORS 1)
            else()
                message(STATUS "org.kde.desktop not found: the desktop-style QML lane is not registered. "
                    "Install kf6-qqc2-desktop-style to run the suite under the style the Linux build ships.")
            endif()
        endif()

        # The same suite under org.kde.breeze, the style Seabass runs in on
        # a Plasma desktop: Plasma's platform theme picks it for a program
        # that is no QApplication, and org.kde.desktop for one that is. Its
        # controls are other files with other sizes than org.kde.desktop's,
        # and four files of the suite failed under it while both lanes
        # above were green (#303).
        #
        # The platform theme is on, as on a Plasma desktop, with a
        # kdeglobals of the lane's own that names Breeze: without one it
        # depended on the machine whether Breeze's widget style was used
        # at all (#168). tst_BreezeLane checks that the lane runs in the
        # style it is named after.
        #
        # Registered only where the style is installed, as above.
        if(SEABASS_XVFB_RUN)
            find_path(SEABASS_BREEZE_STYLE_QMLDIR "org/kde/breeze/qmldir"
                HINTS ${QT6_INSTALL_PREFIX}/${QT6_INSTALL_QML} /usr/lib/${CMAKE_LIBRARY_ARCHITECTURE}/qt6/qml
                      /usr/lib/qt6/qml
                NO_CACHE)
            if(SEABASS_BREEZE_STYLE_QMLDIR)
                set(_seabass_breeze_config "${CMAKE_CURRENT_BINARY_DIR}/qml-breeze-style-config")
                file(MAKE_DIRECTORY "${_seabass_breeze_config}")
                file(WRITE "${_seabass_breeze_config}/kdeglobals" "[KDE]\nwidgetStyle=Breeze\n")
                file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/screenshots-breeze-style")
                seabass_add_qml_test_files(seabass_qml_breeze_style_tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/qml"
                    LABELS qml extra_style
                    ENVIRONMENT "QT_QPA_PLATFORM=xcb;QSG_RHI_BACKEND=opengl;LIBGL_ALWAYS_SOFTWARE=1;QT_QUICK_CONTROLS_STYLE=org.kde.breeze;QT_QPA_PLATFORMTHEME=kde;SEABASS_BREEZE_LANE=1;SEABASS_SHADER_EXPECTED=1;XDG_CONFIG_HOME=${_seabass_breeze_config};SEABASS_SCREENSHOT_DIR=${CMAKE_CURRENT_BINARY_DIR}/screenshots-breeze-style;SEABASS_IGNORE_REMOVABLE_MEDIA=1"
                    TIMEOUT ${_seabass_qml_file_timeout}
                    PROCESSORS 1)
            else()
                message(STATUS "org.kde.breeze not found: the Breeze-style QML lane is not registered. "
                    "Install qqc2-breeze-style to run the suite in the style Seabass has on a Plasma desktop.")
            endif()
        endif()

        # The files that check what FluentWinUI3, the Windows style, does
        # to a dialog's or a popup's sides (#210, #230), again under that
        # style. Windows runs the whole suite under it already; elsewhere
        # no lane did, so those checks passed with or without their fix.
        # Qt ships the style on every platform since 6.8; registered where
        # it is installed, with the pinned lane's environment but for the
        # style, and a config and a screenshot directory of its own.
        if(NOT WIN32)
            find_path(SEABASS_FLUENT_STYLE_QMLDIR "QtQuick/Controls/FluentWinUI3/qmldir"
                HINTS ${QT6_INSTALL_PREFIX}/${QT6_INSTALL_QML} /usr/lib/${CMAKE_LIBRARY_ARCHITECTURE}/qt6/qml
                      /usr/lib/qt6/qml
                NO_CACHE)
            if(SEABASS_FLUENT_STYLE_QMLDIR)
                set(_seabass_qml_fluent_env ${_seabass_qml_test_env})
                list(FILTER _seabass_qml_fluent_env EXCLUDE
                    REGEX "^(QT_QUICK_CONTROLS_STYLE|XDG_CONFIG_HOME|SEABASS_SCREENSHOT_DIR)=")
                file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/screenshots-fluent-style")
                list(APPEND _seabass_qml_fluent_env
                    "QT_QUICK_CONTROLS_STYLE=FluentWinUI3"
                    "XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/qml-fluent-style-config"
                    "SEABASS_SCREENSHOT_DIR=${CMAKE_CURRENT_BINARY_DIR}/screenshots-fluent-style")
                seabass_add_qml_test_files(seabass_qml_fluent_tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/qml"
                    LABELS qml extra_style
                    ENVIRONMENT ${_seabass_qml_fluent_env}
                    TIMEOUT ${_seabass_qml_file_timeout}
                    PROCESSORS 1
                    ONLY tst_BrowseKeepsPlaylistAfterSave tst_BrowseScrollAfterEdits tst_CompareToMenu tst_DialogPlacement tst_EditModeDialogs tst_ExportPlaylist tst_MatchingPage tst_PlayerBar
                         tst_PlaylistPickerCombo tst_PlaylistPickerKeys tst_ScanPage tst_ScanPageHeld
                         tst_ScanPagePopup tst_ScanPageTracks tst_ScanPageTracksList tst_WaveformZoomPopup)
            else()
                message(STATUS "FluentWinUI3 not found: the Fluent-style QML lane is not registered.")
            endif()
        endif()

        # The storm (tests/qml-storm, docs/testing.md "The storm"): the
        # real Main.qml walked through sticks going in and out, pages
        # opened, cancelled and left, reads held or failing, and saves a
        # stick is pulled out of, seed by seed, then quit in a process of
        # its own. Same binary and display as the suite above. Registered
        # only with SEABASS_STORM_TESTS=ON (the nightly and a local hunt;
        # not a push's pipeline, not a bare local ctest), and then ctest
        # runs it with a small default (3 seeds of 150 steps);
        # SEABASS_STORM_SEEDS, SEABASS_STORM_STEPS and
        # SEABASS_STORM_FIRST_SEED in the environment scale it, and
        # -LE storm leaves it out. One entry per file, as above, labelled
        # storm and not qml, so that selecting either label selects one
        # lane. The same lane holds
        # tst_ScanPageStorm.qml, one page's lists wheel-scrolled while
        # their rows change (the Browse crashes of 2026-10-17);
        # SEABASS_PAGE_STORM_SCALE lengthens its walks the same way. The
        # lane takes about eight minutes on Invent's general-runner (half
        # of it that file), so the limit, kept per file now, leaves room for
        # a slow one: at 600 it timed out there on 2026-10-28. Per file on a
        # Linux Debug build (2026-11-10): tst_Storm 165 s, tst_ScanPageStorm
        # 161 s, and 251 s under org.kde.desktop.
        if(NOT SEABASS_STORM_TESTS)
            message(STATUS "SEABASS_STORM_TESTS is OFF: the storm lane (tests/qml-storm) is not registered.")
        elseif(SEABASS_XVFB_RUN)
            seabass_add_qml_test_files(seabass_qml_storm_tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/qml-storm"
                LABELS storm
                ENVIRONMENT ${_seabass_qml_test_env}
                TIMEOUT 1200
                PROCESSORS 1)
            # The page storms again under org.kde.desktop, the style the
            # Linux build ships and the nearest the suite has to the Breeze
            # of Sebastian's Plasma. Under Basic a Menu's list never holds
            # an entry it has scrolled past; under the KDE styles it does,
            # which is how the Add To submenu kept destroyed entries for
            # weeks while this lane was green (2026-11-05). No seed walk:
            # SEABASS_STORM_SEEDS=0 leaves tst_Storm with nothing to do, so
            # this is tst_ScanPageStorm's lists, a few minutes, and tst_Storm
            # is not registered here: an entry that walks no seed would
            # report a pass for a walk nobody took.
            if(SEABASS_KDE_STYLE_QMLDIR)
                file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/screenshots-storm-desktop-style")
                seabass_add_qml_test_files(seabass_qml_storm_desktop_style_tests
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/qml-storm"
                    LABELS storm extra_style
                    ENVIRONMENT "QT_QPA_PLATFORM=xcb;QSG_RHI_BACKEND=opengl;LIBGL_ALWAYS_SOFTWARE=1;QT_QUICK_CONTROLS_STYLE=org.kde.desktop;SEABASS_SHADER_EXPECTED=1;XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/qml-desktop-style-config;SEABASS_SCREENSHOT_DIR=${CMAKE_CURRENT_BINARY_DIR}/screenshots-storm-desktop-style;SEABASS_IGNORE_REMOVABLE_MEDIA=1;SEABASS_STORM_SEEDS=0"
                    TIMEOUT 1200
                    PROCESSORS 1
                    EXCLUDE tst_Storm)
            endif()
        elseif(WIN32)
            # Windows has no xvfb and needs none: the storm runs in a real
            # window on the desktop, as it does on the X server xvfb gives
            # Linux (Sebastian, 2026-09-29), so the environment is the
            # suite's without its offscreen platform -- and with its
            # SEABASS_IGNORE_REMOVABLE_MEDIA=1, without which the storm
            # refuses to start, since it must never see a real stick. A
            # pull is a drive letter going away there, not a rename (see
            # StormFixture::pull and docs/testing.md).
            set(_seabass_storm_env "${_seabass_qml_test_env}")
            list(REMOVE_ITEM _seabass_storm_env "QT_QPA_PLATFORM=offscreen")
            # A seed takes about 290 s here, walk and quit leg, on the
            # 4-core shakedown laptop's Debug build, so the default three
            # need about 15 minutes where Linux needs 2.5: the ten given
            # there cut the third seed off.
            seabass_add_qml_test_files(seabass_qml_storm_tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/qml-storm"
                LABELS storm
                ENVIRONMENT ${_seabass_storm_env}
                TIMEOUT 1800
                PROCESSORS 2)
        endif()

        # What a shader draws, pixel by pixel. Same display as the suite
        # above, kept as its own check because these read back real
        # pixels and are the slowest of the lot.
        if(SEABASS_XVFB_RUN AND Qt6ShaderTools_FOUND)
            seabass_add_qml_test_files(seabass_qml_shader_tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/qml-shader"
                LABELS qml
                ENVIRONMENT "QT_QPA_PLATFORM=xcb;QSG_RHI_BACKEND=opengl;LIBGL_ALWAYS_SOFTWARE=1;QT_QUICK_CONTROLS_STYLE=Basic;SEABASS_SHADER_EXPECTED=1;XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/qml-test-config;SEABASS_IGNORE_REMOVABLE_MEDIA=1"
                TIMEOUT ${_seabass_qml_file_timeout}
                PROCESSORS 1)
        else()
            # A warning, not a status line: without it nothing at all checks
            # what the shader draws, and that should not scroll past unseen.
            message(WARNING "seabass_qml_shader_tests NOT registered: it needs xvfb-run and Qt6 ShaderTools. "
                "What TrackRing's shader draws is untested in this build.")
        endif()
    else()
        message(STATUS "SEABASS_TESTS or SEABASS_QML_TESTS is OFF: seabass_qml_tests is not built "
            "and no QML lane is registered.")
    endif()
elseif(SEABASS_GUI)
    message(FATAL_ERROR
        "Qt6 not found, so neither the seabass GUI nor its QML tests can be built.\n"
        "  Debian/Ubuntu: apt install qt6-base-dev qt6-declarative-dev libqt6quicktest6-dev qt6-multimedia-dev qt6-svg-dev\n"
        "  Point at a non-default prefix with -DCMAKE_PREFIX_PATH=<qt6 prefix>\n"
        "To build only the CLI and the C++ tests, configure with -DSEABASS_GUI=OFF.")
else()
    message(WARNING
        "SEABASS_GUI=OFF: the GUI and its QML suite are not built; ctest covers "
        "the CLI and C++ tests only.")
endif()

# --- domain-layer unit tests (no infrastructure deps, no fixtures needed) ---
#
# Everything from here to the end of the file is the test suite, wrapped in
# one SEABASS_TESTS guard rather than indented, so the guard stays a
# two-line diff and every target below reads the same as it did before.
if(SEABASS_TESTS)

# On Windows the test programs stay without src/gui/win/app.manifest, on
# purpose: without UTF-8 as their ANSI code page, a path made from text by
# mistake fails here, where the app would hide it (#614).
enable_testing()
# #402: the stick job gate's path rule, and the SQLite open for writing it refuses.
add_executable(stick_job_gate_test tests/stick_job_gate_test.cpp)
target_include_directories(stick_job_gate_test PRIVATE src tests)
target_link_libraries(stick_job_gate_test PRIVATE seabass_core SQLite::SQLite3)
add_test(NAME stick_job_gate_test COMMAND stick_job_gate_test)

add_executable(duration_cache_test tests/duration_cache_test.cpp)
target_include_directories(duration_cache_test PRIVATE src)
target_link_libraries(duration_cache_test PRIVATE seabass_core)
add_test(NAME duration_cache_test COMMAND duration_cache_test)

add_executable(fill_missing_durations_test tests/fill_missing_durations_test.cpp)
target_include_directories(fill_missing_durations_test PRIVATE src)
target_link_libraries(fill_missing_durations_test PRIVATE seabass_core)
add_test(NAME fill_missing_durations_test COMMAND fill_missing_durations_test)

add_executable(file_operation_log_test tests/file_operation_log_test.cpp)
target_include_directories(file_operation_log_test PRIVATE src tests)
target_link_libraries(file_operation_log_test PRIVATE seabass_core)
add_test(NAME file_operation_log_test COMMAND file_operation_log_test)

# What the writing half of Clone Stick says speaks of a copy (#641): reads
# the source, needs no build.
if(Python3_Interpreter_FOUND)
    add_test(NAME clone_words_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/clone_words_test.py)
endif()

# A dev build names the commit it was built from, not the one the build
# directory was configured at (#320): after a build, the generated commit
# header must match git describe of the source tree. Skip-free: with no
# git or no .git the expected text is the empty string. Any other channel
# is configured from the tag it releases, so its header keeps the
# configure-time value, passed in here.
if(Python3_Interpreter_FOUND)
    add_test(NAME dev_build_commit_test
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/dev_build_commit_test.py
            --source-dir=${CMAKE_SOURCE_DIR}
            --generated-dir=${CMAKE_BINARY_DIR}/generated
            --channel=${SEABASS_RELEASE_CHANNEL}
            # Named, so an empty describe (no .git) is still an argument.
            --describe=${SEABASS_GIT_DESCRIBE}
            --cmake=${CMAKE_COMMAND}
            --build-dir=${CMAKE_BINARY_DIR})
    # The test runs a build step that may reconfigure a stale build
    # directory: not while other tests run in it.
    set_tests_properties(dev_build_commit_test PROPERTIES RUN_SERIAL TRUE)
endif()

add_executable(alignment_cache_test tests/alignment_cache_test.cpp)
target_include_directories(alignment_cache_test PRIVATE src)
target_link_libraries(alignment_cache_test PRIVATE seabass_core)
add_test(NAME alignment_cache_test COMMAND alignment_cache_test)

# Matching's mix measures on the stick (mix.jsonl): a round trip, and
# stale when the file's size, its mtime or the measure's revision changed.
add_executable(mix_cache_test tests/mix_cache_test.cpp)
target_include_directories(mix_cache_test PRIVATE src tests)
target_link_libraries(mix_cache_test PRIVATE seabass_core)
add_test(NAME mix_cache_test COMMAND mix_cache_test)

# Matching's kick filter and groove order (domain/mix_fit.hpp), on
# measures made up for the purpose.
add_executable(mix_fit_test tests/mix_fit_test.cpp)
target_include_directories(mix_fit_test PRIVATE src tests)
target_link_libraries(mix_fit_test PRIVATE seabass_core)
add_test(NAME mix_fit_test COMMAND mix_fit_test)

add_executable(silence_cache_test tests/silence_cache_test.cpp)
target_include_directories(silence_cache_test PRIVATE src)
target_link_libraries(silence_cache_test PRIVATE seabass_core)
add_test(NAME silence_cache_test COMMAND silence_cache_test)

add_executable(metadata_cache_test tests/metadata_cache_test.cpp)
target_include_directories(metadata_cache_test PRIVATE src)
target_link_libraries(metadata_cache_test PRIVATE seabass_core)
add_test(NAME metadata_cache_test COMMAND metadata_cache_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/mp3-lead-in)

add_executable(metadata_store_test tests/metadata_store_test.cpp)
target_include_directories(metadata_store_test PRIVATE src)
# Links SQLite directly as well: one case writes a database in an
# earlier schema by hand, to prove the store moves it aside.
target_link_libraries(metadata_store_test PRIVATE seabass_core SQLite::SQLite3)
add_test(NAME metadata_store_test COMMAND metadata_store_test)

# Metadata Backup keeps beat grids and waveforms per library and puts them
# back (#149), on copies of fixture sticks.
add_executable(metadata_analysis_backup_test tests/metadata_analysis_backup_test.cpp)
target_include_directories(metadata_analysis_backup_test PRIVATE src tests)
target_link_libraries(metadata_analysis_backup_test PRIVATE seabass_core SQLite::SQLite3)
if(NOT WIN32)
    target_link_libraries(metadata_analysis_backup_test PRIVATE ${CMAKE_DL_LIBS})
endif()
# The fixture copies (some 50 MB each) go under the build folder's test
# scratch, not the system temporary folder.
add_test(NAME metadata_analysis_backup_test COMMAND metadata_analysis_backup_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library
    --scratch ${CMAKE_BINARY_DIR}/test-scratch/metadata_analysis_backup_test)
# Metadata Restore's beat grids and waveforms as a staged change, through
# the save and Undo (#149), on the cue-offsets stick.
if(TARGET seabass_edit)
    add_executable(restore_backed_up_analysis_change_test tests/restore_backed_up_analysis_change_test.cpp)
    target_include_directories(restore_backed_up_analysis_change_test PRIVATE src tests)
    target_link_libraries(restore_backed_up_analysis_change_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop
        SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(restore_backed_up_analysis_change_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME restore_backed_up_analysis_change_test COMMAND restore_backed_up_analysis_change_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/cue-offsets/stick)
endif()

# Not a test: how long a backup run keeps 5,000 tracks' analyses, and at
# what cost in memory and disk (#149). Run by hand.
if(NOT WIN32)
    add_executable(metadata_analysis_backup_benchmark tests/metadata_analysis_backup_benchmark.cpp)
    target_include_directories(metadata_analysis_backup_benchmark PRIVATE src tests)
    target_link_libraries(metadata_analysis_backup_benchmark PRIVATE seabass_core)
endif()

# The same on a whole small stick with rekordbox's real detailed and colour
# waveforms and the audio files: every waveform check compares columns.
add_test(NAME metadata_analysis_backup_detailed_test COMMAND metadata_analysis_backup_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/cue-offsets/stick --detailed
    --scratch ${CMAKE_BINARY_DIR}/test-scratch/metadata_analysis_backup_test)

add_executable(engine_import_probe_compare_test tests/engine_import_probe_compare_test.cpp)
target_include_directories(engine_import_probe_compare_test PRIVATE tools)
add_test(NAME engine_import_probe_compare_test COMMAND engine_import_probe_compare_test)

add_executable(no_em_dashes_test tests/no_em_dashes_test.cpp)
target_compile_definitions(no_em_dashes_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME no_em_dashes_test COMMAND no_em_dashes_test)

add_executable(no_product_name_spelling_test tests/no_product_name_spelling_test.cpp)
target_compile_definitions(no_product_name_spelling_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME no_product_name_spelling_test COMMAND no_product_name_spelling_test)

add_executable(product_names_test tests/product_names_test.cpp)
target_include_directories(product_names_test PRIVATE src)
add_test(NAME product_names_test COMMAND product_names_test)

add_executable(no_plain_checkboxes_test tests/no_plain_checkboxes_test.cpp)
target_compile_definitions(no_plain_checkboxes_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME no_plain_checkboxes_test COMMAND no_plain_checkboxes_test)

add_executable(no_plain_progressbars_test tests/no_plain_progressbars_test.cpp)
target_compile_definitions(no_plain_progressbars_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME no_plain_progressbars_test COMMAND no_plain_progressbars_test)
add_executable(no_unformatted_text_test tests/no_unformatted_text_test.cpp)
target_compile_definitions(no_unformatted_text_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME no_unformatted_text_test COMMAND no_unformatted_text_test)
add_executable(no_qml_multi_arg_test tests/no_qml_multi_arg_test.cpp)
target_compile_definitions(no_qml_multi_arg_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME no_qml_multi_arg_test COMMAND no_qml_multi_arg_test)
add_executable(no_control_hovered_tooltip_test tests/no_control_hovered_tooltip_test.cpp)
target_compile_definitions(no_control_hovered_tooltip_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME no_control_hovered_tooltip_test COMMAND no_control_hovered_tooltip_test)

add_executable(no_silent_toggles_test tests/no_silent_toggles_test.cpp)
target_compile_definitions(no_silent_toggles_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME no_silent_toggles_test COMMAND no_silent_toggles_test)

add_executable(no_plain_dialogs_test tests/no_plain_dialogs_test.cpp)
target_compile_definitions(no_plain_dialogs_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME no_plain_dialogs_test COMMAND no_plain_dialogs_test)

# Every writer of a file in src/ either cannot write an analysis file or
# tells TrackAnalysisCache it did (noteAnalysisFileWritten()): a writer
# that is not listed fails it.
add_executable(analysis_file_writers_test tests/analysis_file_writers_test.cpp)
target_include_directories(analysis_file_writers_test PRIVATE src)
target_compile_definitions(analysis_file_writers_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME analysis_file_writers_test COMMAND analysis_file_writers_test)

add_executable(no_raw_icon_toolbuttons_test tests/no_raw_icon_toolbuttons_test.cpp)
target_compile_definitions(no_raw_icon_toolbuttons_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME no_raw_icon_toolbuttons_test COMMAND no_raw_icon_toolbuttons_test)

# The desktop file and the AppStream metadata, checked by the tools that
# consume them, so a mistake fails here rather than in a software centre
# or in linuxdeploy on CI. --no-net: the screenshots are on the website,
# and the suite must not need a network. Linux only, like the files.
if(UNIX AND NOT APPLE)
    find_program(SEABASS_APPSTREAMCLI appstreamcli)
    find_program(SEABASS_DESKTOP_FILE_VALIDATE desktop-file-validate)
    if(SEABASS_APPSTREAMCLI)
        add_test(NAME appstream_metainfo_test
            COMMAND ${SEABASS_APPSTREAMCLI} validate --pedantic --no-net
                ${CMAKE_CURRENT_SOURCE_DIR}/src/gui/org.kde.seabass.metainfo.xml)
    else()
        message(STATUS "appstreamcli not found: the AppStream metadata is not validated by ctest")
    endif()
    # What tools/release.sh does to that file before every tag.
    if(Python3_Interpreter_FOUND)
        add_test(NAME appstream_release_test
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/appstream_release_test.py)
        if(SEABASS_APPSTREAMCLI)
            set_tests_properties(appstream_release_test PROPERTIES
                ENVIRONMENT "SEABASS_APPSTREAMCLI=${SEABASS_APPSTREAMCLI}")
        endif()
    endif()
    if(SEABASS_DESKTOP_FILE_VALIDATE)
        add_test(NAME desktop_file_test
            COMMAND ${SEABASS_DESKTOP_FILE_VALIDATE}
                ${CMAKE_CURRENT_SOURCE_DIR}/src/gui/org.kde.seabass.desktop)
    else()
        message(STATUS "desktop-file-validate not found: the desktop file is not validated by ctest")
    endif()
endif()

# tools/macos-bundle-check.sh, which refuses a macOS bundle whose binaries
# load anything from outside it, run against fake bundles with a canned
# otool: no Mac is needed, only bash and file(1). Not on Windows: Git's
# bash and file(1) are found there when they are on PATH, but the test's
# fake bundles are built from symbolic links, which Git's bash makes as
# copies, and four of its cases failed on that, not on the script.
find_program(SEABASS_BASH bash)
find_program(SEABASS_FILE file)
if(WIN32)
    message(STATUS "Windows: tools/macos-bundle-check.sh is tested on Linux and macOS only")
elseif(SEABASS_BASH AND SEABASS_FILE)
    add_test(NAME macos_bundle_check_test
        COMMAND ${SEABASS_BASH} ${CMAKE_CURRENT_SOURCE_DIR}/tests/macos_bundle_check_test.sh)
else()
    message(STATUS "bash or file(1) not found: tools/macos-bundle-check.sh is not tested by ctest")
endif()
# Which channel a build gets from its ref (tools/release-version.sh).
if(SEABASS_BASH)
    add_test(NAME release_channel_test
        COMMAND ${SEABASS_BASH} ${CMAKE_CURRENT_SOURCE_DIR}/tests/release_channel_test.sh)
endif()

# tools/rig-human-gated.sh, the rule for when a shakedown round asks for
# a check that needs a person, against a scratch git repository.
find_program(SEABASS_GIT git)
if(SEABASS_BASH AND SEABASS_GIT)
    add_test(NAME rig_human_gated_test
        COMMAND ${SEABASS_BASH} ${CMAKE_CURRENT_SOURCE_DIR}/tests/rig_human_gated_test.sh)
else()
    message(STATUS "bash or git not found: tools/rig-human-gated.sh is not tested by ctest")
endif()

# The vendored crate-digger specs and the parser generated from them have
# to describe the same thing: nothing forces two vendored files to agree,
# and a spec updated without regenerating the parser fails silently.
add_executable(kaitai_spec_matches_parser_test tests/kaitai_spec_matches_parser_test.cpp)
target_compile_definitions(kaitai_spec_matches_parser_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME kaitai_spec_matches_parser_test COMMAND kaitai_spec_matches_parser_test)

add_executable(no_manual_file_urls_test tests/no_manual_file_urls_test.cpp)
target_compile_definitions(no_manual_file_urls_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME no_manual_file_urls_test COMMAND no_manual_file_urls_test)

# Every test program that can reach the DJ-software guard installs the
# "nothing running" scan first (tests/nothing_else_running.hpp).
add_executable(nothing_else_running_test tests/nothing_else_running_test.cpp)
target_compile_definitions(nothing_else_running_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME nothing_else_running_test COMMAND nothing_else_running_test)

# Source guard, same shape as the one above: no QFutureWatcher result
# read raw in the GUI, because the exception it rethrows lands on the
# GUI thread and terminates the process.
add_executable(no_raw_future_reads_test tests/no_raw_future_reads_test.cpp)
target_compile_definitions(no_raw_future_reads_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME no_raw_future_reads_test COMMAND no_raw_future_reads_test)

# Source guard: nothing is named near or far where windows.h, which defines
# both away, can be in scope. Silent on Linux and macOS, an error on Windows.
add_executable(no_near_far_names_test tests/no_near_far_names_test.cpp)
target_compile_definitions(no_near_far_names_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME no_near_far_names_test COMMAND no_near_far_names_test)

# Source guard: no QML variable is named with a word Qt 6.8, which the Mac
# package is built with, reserves. A newer Qt takes it without a word.
add_executable(no_reserved_qml_names_test tests/no_reserved_qml_names_test.cpp)
target_compile_definitions(no_reserved_qml_names_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME no_reserved_qml_names_test COMMAND no_reserved_qml_names_test)
add_executable(no_self_bound_qml_property_test tests/no_self_bound_qml_property_test.cpp)
target_compile_definitions(no_self_bound_qml_property_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME no_self_bound_qml_property_test COMMAND no_self_bound_qml_property_test)

# Source guard: a Q_INVOKABLE that returns an object says who owns it, as
# JavaScript takes one without a parent and deletes it when it likes.
add_executable(invokable_owners_test tests/invokable_owners_test.cpp)
target_compile_definitions(invokable_owners_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME invokable_owners_test COMMAND invokable_owners_test)

# tests/real_syncs.txt lists every test that checks a sync (see
# seabass_test_no_syncs below).
add_executable(real_syncs_listed_test tests/real_syncs_listed_test.cpp)
target_compile_definitions(real_syncs_listed_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME real_syncs_listed_test COMMAND real_syncs_listed_test)

# Source guard: no path crosses between std::string and fs::path through
# the ANSI code page (src/infrastructure/paths/utf8_path.hpp). Silent on
# Linux and macOS, a crash or a missing file on Windows.
add_executable(no_narrow_path_conversions_test tests/no_narrow_path_conversions_test.cpp)
target_compile_definitions(no_narrow_path_conversions_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME no_narrow_path_conversions_test COMMAND no_narrow_path_conversions_test)

# #470: what Apple's std::filesystem::space answers for a full disk, and no
# source under src/ asking it.
add_executable(disk_space_test tests/disk_space_test.cpp)
target_include_directories(disk_space_test PRIVATE src tests)
target_compile_definitions(disk_space_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME disk_space_test COMMAND disk_space_test)

add_executable(no_stick_create_directories_test tests/no_stick_create_directories_test.cpp)
target_compile_definitions(no_stick_create_directories_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_include_directories(no_stick_create_directories_test PRIVATE src)
add_test(NAME no_stick_create_directories_test COMMAND no_stick_create_directories_test)

add_executable(no_unrooted_stick_writers_test tests/no_unrooted_stick_writers_test.cpp)
target_compile_definitions(no_unrooted_stick_writers_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_include_directories(no_unrooted_stick_writers_test PRIVATE src)
add_test(NAME no_unrooted_stick_writers_test COMMAND no_unrooted_stick_writers_test)
add_executable(no_playlist_path_split_test tests/no_playlist_path_split_test.cpp)
target_compile_definitions(no_playlist_path_split_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME no_playlist_path_split_test COMMAND no_playlist_path_split_test)

# Source guard: nothing large goes into the system temporary folder,
# which is RAM on most Linux desktops. Every use in src/ is listed in the
# test with what it holds and why it may be there.
add_executable(no_large_temp_files_test tests/no_large_temp_files_test.cpp)
target_compile_definitions(no_large_temp_files_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME no_large_temp_files_test COMMAND no_large_temp_files_test)

# Source guard: every OneLibraryCueWriter made in src/ has someone
# listening for a write whose read-back could not be made (#161), or is
# the save shared writer, or is listed in the test as read-only.
add_executable(onelibrary_writer_readback_handled_test tests/onelibrary_writer_readback_handled_test.cpp)
target_compile_definitions(onelibrary_writer_readback_handled_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME onelibrary_writer_readback_handled_test COMMAND onelibrary_writer_readback_handled_test)

# Source guard: no double goes through std::to_chars, std::from_chars or
# std::format in src/ and lib/. Apple's libc++ has them for a double only
# from macOS 13.3 and 26, and the macOS package is built for macOS 12:
# silent on Linux and Windows, a package that does not compile on macOS.
add_executable(no_float_charconv_test tests/no_float_charconv_test.cpp)
target_compile_definitions(no_float_charconv_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME no_float_charconv_test COMMAND no_float_charconv_test)

# Source guard: no QAudioDecoder in src/ but in the Qt Multimedia
# fallbacks, each behind the switch to Seabass's own decoder. Its start
# race (#154) shows on few machines and will not be fixed in the Qt 6.8.3
# the macOS package keeps.
add_executable(no_qt_audio_decoder_test tests/no_qt_audio_decoder_test.cpp)
target_compile_definitions(no_qt_audio_decoder_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME no_qt_audio_decoder_test COMMAND no_qt_audio_decoder_test)

# What a test plays is not heard.
add_executable(no_loud_tests_test tests/no_loud_tests_test.cpp)
target_compile_definitions(no_loud_tests_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME no_loud_tests_test COMMAND no_loud_tests_test)

# Source guard: no file clock time converted to or from the system clock
# but in infrastructure/file_clock.hpp. MSVC's file_clock has no to_sys()
# or from_sys() and Apple's libc++ no clock_cast: silent on Linux.
add_executable(no_file_clock_conversions_test tests/no_file_clock_conversions_test.cpp)
target_compile_definitions(no_file_clock_conversions_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME no_file_clock_conversions_test COMMAND no_file_clock_conversions_test)

# What takes their place for a double in a file of Seabass's own
# (infrastructure/exact_double_text.hpp): to the bit, whatever the locale.
add_executable(exact_double_text_test tests/exact_double_text_test.cpp)
target_include_directories(exact_double_text_test PRIVATE src)
add_test(NAME exact_double_text_test COMMAND exact_double_text_test)

# Runs the real .githooks scripts, so it needs a POSIX shell and a git.
# Both are a given on the platforms that build this; on Windows they come
# with Git for Windows, which is already required to clone the submodules.
add_executable(no_claude_trailers_test tests/no_claude_trailers_test.cpp)
target_compile_definitions(no_claude_trailers_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME no_claude_trailers_test COMMAND no_claude_trailers_test)

add_executable(real_file_sizes_test tests/real_file_sizes_test.cpp)
target_include_directories(real_file_sizes_test PRIVATE src)
target_link_libraries(real_file_sizes_test PRIVATE seabass_core)
add_test(NAME real_file_sizes_test COMMAND real_file_sizes_test)

add_executable(fill_file_sizes_test tests/fill_file_sizes_test.cpp)
target_include_directories(fill_file_sizes_test PRIVATE src)
target_link_libraries(fill_file_sizes_test PRIVATE seabass_core)
add_test(NAME fill_file_sizes_test COMMAND fill_file_sizes_test)

# The progressive catalog read (readTracks, fillCues, fillFileSizes) gives
# the library the one-shot read gave, over the fixture, for all three
# readers. See the test's own header.
add_executable(progressive_catalog_read_test tests/progressive_catalog_read_test.cpp)
target_include_directories(progressive_catalog_read_test PRIVATE src)
target_link_libraries(progressive_catalog_read_test PRIVATE seabass_core)
add_test(NAME progressive_catalog_read_test COMMAND progressive_catalog_read_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(progressive_catalog_read_test PROPERTIES LABELS "integration")

# A stick root spelled "D:/" + "/PIONEER" gives the track paths a clean one
# does: Sync pairs rows by the exact path, and a doubled separator kept by the
# rekordbox and OneLibrary join made it match nothing (Windows Round 11).
add_executable(catalog_root_spelling_test tests/catalog_root_spelling_test.cpp)
target_include_directories(catalog_root_spelling_test PRIVATE src tests)
target_link_libraries(catalog_root_spelling_test PRIVATE seabass_core)
add_test(NAME catalog_root_spelling_test COMMAND catalog_root_spelling_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(catalog_root_spelling_test PROPERTIES LABELS "integration")

# removeEngineTrackRows takes a track out of m.db with every row naming it
# (PerformanceData, playlist and prepare-list entries, ChangeLog on 2.18),
# over a copy of the fixture's Engine library and a fresh 2.18 database;
# createEngineTrack adds rows to a copy, at 48 kHz and 44.1 kHz.
add_executable(engine_track_rows_test tests/engine_track_rows_test.cpp)
target_include_directories(engine_track_rows_test PRIVATE src)
target_link_libraries(engine_track_rows_test PRIVATE seabass_core SQLite::SQLite3)
# createEngineTrack's cases read their WAV files' rate with TagLib, as a
# caller would; without it they use the rate the test wrote.
if(TARGET seabass_taglib)
    target_link_libraries(engine_track_rows_test PRIVATE seabass_taglib)
endif()
add_test(NAME engine_track_rows_test COMMAND engine_track_rows_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(engine_track_rows_test PROPERTIES LABELS "integration")

# An Engine DJ 5.4 library (schema 3.0.3, a 3.0.2 one with the new table
# OfflineStreamingMetadata) reads and takes a cue write as 3.0.2 does,
# and stays 3.0.3.
add_executable(engine_schema_3_0_3_test tests/engine_schema_3_0_3_test.cpp)
target_include_directories(engine_schema_3_0_3_test PRIVATE src)
target_link_libraries(engine_schema_3_0_3_test PRIVATE seabass_core DjInterop SQLite::SQLite3)
add_test(NAME engine_schema_3_0_3_test COMMAND engine_schema_3_0_3_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(engine_schema_3_0_3_test PROPERTIES LABELS "integration")

# A read left on an m.db that was replaced leaves the next write's journal
# alone (#266).
add_executable(engine_stale_read_test tests/engine_stale_read_test.cpp)
target_include_directories(engine_stale_read_test PRIVATE src)
target_link_libraries(engine_stale_read_test PRIVATE seabass_core SQLite::SQLite3)
add_test(NAME engine_stale_read_test COMMAND engine_stale_read_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(engine_stale_read_test PROPERTIES LABELS "integration")

# A write to m.db waits for a read in progress, and fails cleanly on one
# that stays; so does a read that meets a write.
add_executable(engine_write_waits_test src/gui/library_catalog_cache.cpp tests/engine_write_waits_test.cpp)
target_include_directories(engine_write_waits_test PRIVATE src)
target_link_libraries(engine_write_waits_test PRIVATE seabass_core SQLite::SQLite3 Threads::Threads)
add_test(NAME engine_write_waits_test COMMAND engine_write_waits_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(engine_write_waits_test PROPERTIES LABELS "integration")

# createEnginePlaylist, renameEnginePlaylist and insertIntoEnginePlaylist
# over a copy of the fixture's Engine library, every chain walked both
# ways after each call.
add_executable(engine_playlists_test tests/engine_playlists_test.cpp)
target_include_directories(engine_playlists_test PRIVATE src)
target_link_libraries(engine_playlists_test PRIVATE seabass_core SQLite::SQLite3)
add_test(NAME engine_playlists_test COMMAND engine_playlists_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(engine_playlists_test PROPERTIES LABELS "integration")

# Another connection changes the playlists while they are read (#643): the
# read gives one moment's playlists, whole, in libdjinterop's order.
add_executable(engine_playlist_gone_test tests/engine_playlist_gone_test.cpp)
target_include_directories(engine_playlist_gone_test PRIVATE src)
target_link_libraries(engine_playlist_gone_test PRIVATE seabass_core SQLite::SQLite3 Threads::Threads)
add_test(NAME engine_playlist_gone_test COMMAND engine_playlist_gone_test)
set_tests_properties(engine_playlist_gone_test PROPERTIES LABELS "integration")

# rekordbox's My Tags as marked playlists in Engine (#369).
add_executable(engine_tag_tree_test tests/engine_tag_tree_test.cpp)
target_include_directories(engine_tag_tree_test PRIVATE src)
target_link_libraries(engine_tag_tree_test PRIVATE seabass_core SQLite::SQLite3)
add_test(NAME engine_tag_tree_test COMMAND engine_tag_tree_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(engine_tag_tree_test PROPERTIES LABELS "integration")

# What Sync plans for them, by hand-made input and from the three exports.
add_executable(engine_tag_planning_test tests/engine_tag_planning_test.cpp)
target_include_directories(engine_tag_planning_test PRIVATE src)
target_link_libraries(engine_tag_planning_test PRIVATE seabass_core_testing)
add_test(NAME engine_tag_planning_test COMMAND engine_tag_planning_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/mytags)

# The Linux formatter only builds into seabass_core on Linux, but the value
# this pins is one a second operating system has to agree with -- that is the
# whole point of it -- so the test compiles the source directly and runs
# everywhere, macOS included.
add_executable(walk_tree_test tests/walk_tree_test.cpp)
target_include_directories(walk_tree_test PRIVATE src)
target_link_libraries(walk_tree_test PRIVATE storageprobe)
add_test(NAME walk_tree_test COMMAND walk_tree_test)

add_executable(linux_usb_formatter_test
    tests/linux_usb_formatter_test.cpp
    src/infrastructure/media/linux_usb_formatter.cpp
)
target_link_libraries(linux_usb_formatter_test PRIVATE seabass_core_testing)
target_include_directories(linux_usb_formatter_test PRIVATE src)
target_link_libraries(linux_usb_formatter_test PRIVATE seabass_core)
add_test(NAME linux_usb_formatter_test COMMAND linux_usb_formatter_test)

add_executable(rekordbox_xml_writer_test tests/rekordbox_xml_writer_test.cpp)
target_include_directories(rekordbox_xml_writer_test PRIVATE src)
target_link_libraries(rekordbox_xml_writer_test PRIVATE seabass_core)
add_test(NAME rekordbox_xml_writer_test COMMAND rekordbox_xml_writer_test)

add_executable(export_rekordbox_xml_test tests/export_rekordbox_xml_test.cpp)
target_include_directories(export_rekordbox_xml_test PRIVATE src)
target_link_libraries(export_rekordbox_xml_test PRIVATE seabass_core)
add_test(NAME export_rekordbox_xml_test COMMAND export_rekordbox_xml_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(export_rekordbox_xml_test PROPERTIES LABELS "integration")

add_executable(collapse_catalog_rows_test tests/collapse_catalog_rows_test.cpp)
target_include_directories(collapse_catalog_rows_test PRIVATE src)
target_link_libraries(collapse_catalog_rows_test PRIVATE seabass_core)
add_test(NAME collapse_catalog_rows_test COMMAND collapse_catalog_rows_test)

add_executable(tracks_to_delete_test tests/tracks_to_delete_test.cpp)
target_include_directories(tracks_to_delete_test PRIVATE src tests)
target_link_libraries(tracks_to_delete_test PRIVATE seabass_core)
add_test(NAME tracks_to_delete_test COMMAND tracks_to_delete_test)

# Sync after rekordbox Export beside two files that share a path key (#474).
add_executable(sync_twin_files_test tests/sync_twin_files_test.cpp)
target_include_directories(sync_twin_files_test PRIVATE src tests)
target_link_libraries(sync_twin_files_test PRIVATE seabass_core)
add_test(NAME sync_twin_files_test COMMAND sync_twin_files_test)

add_executable(unreferenced_tracks_test tests/unreferenced_tracks_test.cpp)
target_include_directories(unreferenced_tracks_test PRIVATE src)
target_link_libraries(unreferenced_tracks_test PRIVATE seabass_core)
add_test(NAME unreferenced_tracks_test COMMAND unreferenced_tracks_test)

add_executable(stick_layout_test tests/stick_layout_test.cpp)
target_include_directories(stick_layout_test PRIVATE src)
target_link_libraries(stick_layout_test PRIVATE seabass_core)
add_test(NAME stick_layout_test COMMAND stick_layout_test)

# #501: a Mac opens a file by either form, so there is nothing to find there.
if(NOT APPLE)
    add_executable(find_accent_respellings_test tests/find_accent_respellings_test.cpp)
    target_include_directories(find_accent_respellings_test PRIVATE src)
    target_link_libraries(find_accent_respellings_test PRIVATE seabass_core)
    add_test(NAME find_accent_respellings_test COMMAND find_accent_respellings_test)
endif()

add_executable(find_unreferenced_files_test tests/find_unreferenced_files_test.cpp)
target_include_directories(find_unreferenced_files_test PRIVATE src)
target_link_libraries(find_unreferenced_files_test PRIVATE seabass_core)
add_test(NAME find_unreferenced_files_test COMMAND find_unreferenced_files_test)
# Only a file that is there counts as present: not a directory in its place
# (the rig's X3), not a link whose target is gone.
add_executable(track_file_presence_test tests/track_file_presence_test.cpp)
target_include_directories(track_file_presence_test PRIVATE src tests)
target_link_libraries(track_file_presence_test PRIVATE seabass_core)
add_test(NAME track_file_presence_test COMMAND track_file_presence_test)

# Three answers about a path: there, not there, cannot tell.
add_executable(presence_test tests/presence_test.cpp)
target_include_directories(presence_test PRIVATE src tests)
target_link_libraries(presence_test PRIVATE seabass_core)
add_test(NAME presence_test COMMAND presence_test)

add_executable(unused_files_scan_test tests/unused_files_scan_test.cpp)
target_include_directories(unused_files_scan_test PRIVATE src tests)
target_link_libraries(unused_files_scan_test PRIVATE seabass_core)
add_test(NAME unused_files_scan_test COMMAND unused_files_scan_test ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)

add_executable(audio_file_walk_test tests/audio_file_walk_test.cpp)
target_include_directories(audio_file_walk_test PRIVATE src)
target_link_libraries(audio_file_walk_test PRIVATE seabass_core)
add_test(NAME audio_file_walk_test COMMAND audio_file_walk_test)

# #489: the walk names files as the stick stores them, where a Mac lists them
# otherwise. On a Mac also on disk images the script makes and removes.
add_executable(walk_stored_names_test tests/walk_stored_names_test.cpp)
target_include_directories(walk_stored_names_test PRIVATE src)
target_link_libraries(walk_stored_names_test PRIVATE seabass_core)
add_test(NAME walk_stored_names_test COMMAND walk_stored_names_test)
if(APPLE)
    foreach(volume exfat fat32)
        add_test(NAME walk_stored_names_${volume}_test
            COMMAND ${CMAKE_SOURCE_DIR}/tests/macos_on_volume.sh ${volume} --foreign-names $<TARGET_FILE:walk_stored_names_test>)
    endforeach()
endif()

# Only built when TagLib was found, same as the probe it covers.
if(TARGET seabass_taglib)
    add_executable(taglib_metadata_probe_test tests/taglib_metadata_probe_test.cpp)
    target_link_libraries(taglib_metadata_probe_test PRIVATE seabass_taglib)
    add_test(NAME taglib_metadata_probe_test COMMAND taglib_metadata_probe_test)

    # A file's own sample count (FLAC, WAV, AIFF, M4A, MP3 frames), on files
    # made by the test and against a Prime 4's own counts (testshark_t73).
    add_executable(exact_sample_count_test tests/exact_sample_count_test.cpp)
    target_include_directories(exact_sample_count_test PRIVATE src)
    target_link_libraries(exact_sample_count_test PRIVATE seabass_taglib seabass_core_testing DjInterop SQLite::SQLite3)
    add_test(NAME exact_sample_count_test COMMAND exact_sample_count_test ${CMAKE_SOURCE_DIR}/tests/fixtures)

    # Every TagLib read opens its file read-only: a writable open costs a
    # tenth of a second at every close on a USB stick mounted with flush.
    # Told by inotify, so Linux only.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(taglib_read_only_test tests/taglib_read_only_test.cpp)
        target_include_directories(taglib_read_only_test PRIVATE src)
        target_link_libraries(taglib_read_only_test PRIVATE seabass_taglib seabass_core_testing DjInterop SQLite::SQLite3)
        add_test(NAME taglib_read_only_test COMMAND taglib_read_only_test ${CMAKE_SOURCE_DIR}/tests/fixtures)
    endif()

    add_executable(taglib_duration_probe_test tests/taglib_duration_probe_test.cpp)
    target_link_libraries(taglib_duration_probe_test PRIVATE seabass_taglib)
    add_test(NAME taglib_duration_probe_test COMMAND taglib_duration_probe_test)

    # The cover inside a track's own tags, one hand-built file per format.
    add_executable(embedded_artwork_test tests/embedded_artwork_test.cpp)
    target_include_directories(embedded_artwork_test PRIVATE src)
    target_link_libraries(embedded_artwork_test PRIVATE seabass_taglib)
    add_test(NAME embedded_artwork_test COMMAND embedded_artwork_test)

    # What the track import reads from a file's own tags, against files
    # built byte by byte (tests/audio_file_fixture.hpp).
    add_executable(taglib_tag_reader_test tests/taglib_tag_reader_test.cpp)
    target_include_directories(taglib_tag_reader_test PRIVATE src)
    target_link_libraries(taglib_tag_reader_test PRIVATE seabass_taglib)
    add_test(NAME taglib_tag_reader_test COMMAND taglib_tag_reader_test)

    # The whole unreferenced-file scan, composed the way the GUI
    # composes it -- which is only meaningful with a real probe behind
    # it, hence inside this same if().
    add_executable(stray_file_scan_test tests/stray_file_scan_test.cpp)
    target_include_directories(stray_file_scan_test PRIVATE src)
    target_link_libraries(stray_file_scan_test PRIVATE seabass_core seabass_taglib)
    add_test(NAME stray_file_scan_test COMMAND stray_file_scan_test)

    # The same scan against a real stick. Needs hardware plugged in, so
    # it is the one test that cannot simply be required -- but it used to
    # be registered unconditionally and `return 0` without a stick, which
    # meant the normal suite carried a green line for a live scan nobody
    # had run. It is now registered only when the build was configured
    # with -DSEABASS_LIVE_STICK=<path>, which is a stated choice recorded
    # in CMakeCache.txt, and that path is handed to the test so it really
    # runs. The binary is still built either way, so it cannot rot
    # unnoticed. See docs/unreferenced-file-cleanup-plan.md, step 7.
    set(SEABASS_LIVE_STICK "" CACHE PATH
        "Mounted USB stick to run the live stray-file scan against (empty: not registered)")
    add_executable(stray_scan_live_test tests/stray_scan_live_test.cpp)
    target_include_directories(stray_scan_live_test PRIVATE src)
    target_link_libraries(stray_scan_live_test PRIVATE seabass_core seabass_taglib)
    if(SEABASS_LIVE_STICK)
        add_test(NAME stray_scan_live_test COMMAND stray_scan_live_test)
        set_tests_properties(stray_scan_live_test PROPERTIES
            LABELS "integration"
            ENVIRONMENT "SEABASS_LIVE_STICK=${SEABASS_LIVE_STICK}")
    else()
        message(STATUS
            "SEABASS_LIVE_STICK empty: stray_scan_live_test is built but not registered; "
            "configure with -DSEABASS_LIVE_STICK=/path/to/stick to run it")
    endif()
endif()

add_executable(duplicate_cue_consolidation_test
    tests/duplicate_cue_consolidation_test.cpp
)
target_link_libraries(duplicate_cue_consolidation_test PRIVATE seabass_core_testing)
target_include_directories(duplicate_cue_consolidation_test PRIVATE src)
add_test(NAME duplicate_cue_consolidation_test COMMAND duplicate_cue_consolidation_test)

# The arithmetic of lining copies up, Qt-free and against made-up signals.
# Its one source is compiled here: the library that ships it is
# seabass_audio_qt, which this test has no need of.
add_executable(audio_alignment_test
    tests/audio_alignment_test.cpp
    src/domain/audio_alignment.cpp)
target_include_directories(audio_alignment_test PRIVATE src)
add_test(NAME audio_alignment_test COMMAND audio_alignment_test)
# Correlates in a Debug build; room for a CI runner many times slower.
set_tests_properties(audio_alignment_test PROPERTIES TIMEOUT 300)

add_executable(duplicate_cue_shift_test
    tests/duplicate_cue_shift_test.cpp
    src/domain/duplicate_cleanup.cpp)
target_link_libraries(duplicate_cue_shift_test PRIVATE seabass_core_testing)
target_include_directories(duplicate_cue_shift_test PRIVATE src)
add_test(NAME duplicate_cue_shift_test COMMAND duplicate_cue_shift_test ${CMAKE_SOURCE_DIR}/tests/fixtures/mp3-click)

add_executable(duplicate_cleanup_test
    src/domain/duplicate_cleanup.cpp
    tests/duplicate_cleanup_test.cpp
)
target_link_libraries(duplicate_cleanup_test PRIVATE seabass_core_testing)
target_include_directories(duplicate_cleanup_test PRIVATE src)
add_test(NAME duplicate_cleanup_test COMMAND duplicate_cleanup_test)

add_executable(library_consistency_test
    src/domain/library_consistency.cpp
    tests/library_consistency_test.cpp
)
target_link_libraries(library_consistency_test PRIVATE seabass_core_testing)
target_include_directories(library_consistency_test PRIVATE src)
add_test(NAME library_consistency_test COMMAND library_consistency_test)

# #103: a missing row paired with the stray file it moved to, by tier.
add_executable(moved_files_test tests/moved_files_test.cpp)
target_link_libraries(moved_files_test PRIVATE seabass_core_testing)
target_include_directories(moved_files_test PRIVATE src)
add_test(NAME moved_files_test COMMAND moved_files_test)

# #347: a track on one stick paired with the other stick's, never a guess.
add_executable(stick_track_matching_test tests/stick_track_matching_test.cpp)
target_link_libraries(stick_track_matching_test PRIVATE seabass_core_testing)
target_include_directories(stick_track_matching_test PRIVATE src)
add_test(NAME stick_track_matching_test COMMAND stick_track_matching_test)

add_executable(track_import_plan_test tests/track_import_plan_test.cpp)
target_link_libraries(track_import_plan_test PRIVATE seabass_core_testing)
target_include_directories(track_import_plan_test PRIVATE src)
add_test(NAME track_import_plan_test COMMAND track_import_plan_test)

add_executable(playlist_file_test tests/playlist_file_test.cpp)
target_link_libraries(playlist_file_test PRIVATE seabass_core_testing)
target_include_directories(playlist_file_test PRIVATE src)
add_test(NAME playlist_file_test COMMAND playlist_file_test)

# The playlist section of a Track Import: pure, so it is compiled in here
# rather than pulling seabass_edit, which lists it for the app.
add_executable(playlist_import_section_test tests/playlist_import_section_test.cpp
    src/gui/edit/playlist_import_section.cpp)
target_link_libraries(playlist_import_section_test PRIVATE seabass_core_testing)
target_include_directories(playlist_import_section_test PRIVATE src)
add_test(NAME playlist_import_section_test COMMAND playlist_import_section_test)

if(TARGET seabass_playlist_file_qt)
    add_executable(playlist_file_reader_test tests/playlist_file_reader_test.cpp)
    target_link_libraries(playlist_file_reader_test PRIVATE seabass_playlist_file_qt seabass_core_testing)
    target_include_directories(playlist_file_reader_test PRIVATE src)
    add_test(NAME playlist_file_reader_test COMMAND playlist_file_reader_test)
endif()

add_executable(imported_track_test tests/imported_track_test.cpp)
target_link_libraries(imported_track_test PRIVATE seabass_core_testing)
target_include_directories(imported_track_test PRIVATE src)
add_test(NAME imported_track_test COMMAND imported_track_test)

add_executable(verified_file_copy_test tests/verified_file_copy_test.cpp)
target_link_libraries(verified_file_copy_test PRIVATE seabass_core_testing)
target_include_directories(verified_file_copy_test PRIVATE src)
add_test(NAME verified_file_copy_test COMMAND verified_file_copy_test)

add_executable(copy_ahead_test tests/copy_ahead_test.cpp)
target_link_libraries(copy_ahead_test PRIVATE seabass_core_testing)
target_include_directories(copy_ahead_test PRIVATE src)
add_test(NAME copy_ahead_test COMMAND copy_ahead_test)

add_executable(filesystem_health_test
    tests/filesystem_health_test.cpp
    src/infrastructure/media/filesystem_health.cpp
)
# The same platform split seabass_core makes for the command runner: this
# test builds the media file on its own rather than linking the library.
if(WIN32)
    target_sources(filesystem_health_test PRIVATE src/infrastructure/process/run_command_windows.cpp)
else()
    target_sources(filesystem_health_test PRIVATE src/infrastructure/process/run_command_posix.cpp)
endif()
target_include_directories(filesystem_health_test PRIVATE src tests)
add_test(NAME filesystem_health_test COMMAND filesystem_health_test)

# Engine rows that do not say their sample rate, and the files that do.
# The import prompt a Denon player raises, and the counter behind it.
add_executable(engine_import_state_test tests/engine_import_state_test.cpp)
target_link_libraries(engine_import_state_test PRIVATE seabass_core_testing)
target_include_directories(engine_import_state_test PRIVATE src tests)
target_link_libraries(engine_import_state_test PRIVATE DjInterop SQLite::SQLite3)
add_test(NAME engine_import_state_test COMMAND engine_import_state_test)

add_executable(engine_restore_check_test tests/engine_restore_check_test.cpp)
target_include_directories(engine_restore_check_test PRIVATE src tests)
target_link_libraries(engine_restore_check_test PRIVATE seabass_core SQLite::SQLite3)
add_test(NAME engine_restore_check_test COMMAND engine_restore_check_test)

add_executable(waveform_readers_test tests/waveform_readers_test.cpp)
target_include_directories(waveform_readers_test PRIVATE src tests)
target_link_libraries(waveform_readers_test PRIVATE seabass_core DjInterop)
target_compile_definitions(waveform_readers_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME waveform_readers_test COMMAND waveform_readers_test)

add_executable(rekordbox_waveform_sections_test tests/rekordbox_waveform_sections_test.cpp)
target_include_directories(rekordbox_waveform_sections_test PRIVATE src tests)
target_link_libraries(rekordbox_waveform_sections_test PRIVATE seabass_core DjInterop)
target_compile_definitions(rekordbox_waveform_sections_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME rekordbox_waveform_sections_test COMMAND rekordbox_waveform_sections_test)

# How each waveform is drawn (domain::WaveformLook), and rekordbox's 3Band
# overview read as one section of the .2EX.
add_executable(rekordbox_waveform_looks_test tests/rekordbox_waveform_looks_test.cpp)
target_include_directories(rekordbox_waveform_looks_test PRIVATE src tests)
target_link_libraries(rekordbox_waveform_looks_test PRIVATE seabass_core seabass_core_testing)
add_test(NAME rekordbox_waveform_looks_test COMMAND rekordbox_waveform_looks_test)

# Waveforms measured from audio, and the analysis files built from them
# for a track Seabass puts on a stick itself (track import).
add_executable(waveform_from_audio_test tests/waveform_from_audio_test.cpp)
target_include_directories(waveform_from_audio_test PRIVATE src)
target_link_libraries(waveform_from_audio_test PRIVATE seabass_core)
add_test(NAME waveform_from_audio_test COMMAND waveform_from_audio_test)

add_executable(anlz_builder_test tests/anlz_builder_test.cpp)
target_include_directories(anlz_builder_test PRIVATE src tests)
target_link_libraries(anlz_builder_test PRIVATE seabass_core DjInterop)
target_compile_definitions(anlz_builder_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME anlz_builder_test COMMAND anlz_builder_test)

# A new analysis merged into a track's own analysis files (Analyse again).
add_executable(anlz_salvage_test tests/anlz_salvage_test.cpp)
target_include_directories(anlz_salvage_test PRIVATE src tests)
target_link_libraries(anlz_salvage_test PRIVATE seabass_core)
target_compile_definitions(anlz_salvage_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME anlz_salvage_test COMMAND anlz_salvage_test)

# The scan for broken analysis files (#363).
add_executable(anlz_scan_test tests/anlz_scan_test.cpp)
target_include_directories(anlz_scan_test PRIVATE src tests)
target_link_libraries(anlz_scan_test PRIVATE seabass_core)
target_compile_definitions(anlz_scan_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME anlz_scan_test COMMAND anlz_scan_test)

add_executable(anlz_analysis_merge_test tests/anlz_analysis_merge_test.cpp)
target_include_directories(anlz_analysis_merge_test PRIVATE src tests)
target_link_libraries(anlz_analysis_merge_test PRIVATE seabass_core DjInterop)
target_compile_definitions(anlz_analysis_merge_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME anlz_analysis_merge_test COMMAND anlz_analysis_merge_test)

# Cues on a beat of the old grid, carried to the new one (Analyse again).
add_executable(carry_cues_to_new_grid_test tests/carry_cues_to_new_grid_test.cpp)
target_include_directories(carry_cues_to_new_grid_test PRIVATE src tests)
target_link_libraries(carry_cues_to_new_grid_test PRIVATE seabass_core)
add_test(NAME carry_cues_to_new_grid_test COMMAND carry_cues_to_new_grid_test)

# #454: Engine's grid under cue points another library set, on one timeline.
add_executable(grid_under_taken_cues_test tests/grid_under_taken_cues_test.cpp)
target_include_directories(grid_under_taken_cues_test PRIVATE src tests)
target_link_libraries(grid_under_taken_cues_test PRIVATE seabass_core)
add_test(NAME grid_under_taken_cues_test COMMAND grid_under_taken_cues_test)

add_executable(restored_grid_over_cues_test tests/restored_grid_over_cues_test.cpp)
target_include_directories(restored_grid_over_cues_test PRIVATE src tests)
target_link_libraries(restored_grid_over_cues_test PRIVATE seabass_core)
add_test(NAME restored_grid_over_cues_test COMMAND restored_grid_over_cues_test)

# How many tracks are analysed at once (cores by strength), and the gate
# that asks the free memory before each track starts.
add_executable(analysis_resources_test tests/analysis_resources_test.cpp src/gui/analysis_resources.cpp)
target_include_directories(analysis_resources_test PRIVATE src tests)
target_link_libraries(analysis_resources_test PRIVATE seabass_core Threads::Threads)
add_test(NAME analysis_resources_test COMMAND analysis_resources_test)

# Issue #38: how many tracks an Engine player will have to analyse. Takes
# the fixture path, because its real distribution (1214 of 1564) is what
# makes the count mean anything.
add_executable(engine_analysis_state_test tests/engine_analysis_state_test.cpp)
target_link_libraries(engine_analysis_state_test PRIVATE seabass_core_testing)
target_include_directories(engine_analysis_state_test PRIVATE src tests)
target_link_libraries(engine_analysis_state_test PRIVATE SQLite::SQLite3)
add_test(NAME engine_analysis_state_test COMMAND engine_analysis_state_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)

add_executable(engine_sample_rates_test
    src/infrastructure/engine/engine_sample_rates.cpp
    tests/engine_sample_rates_test.cpp
)
target_link_libraries(engine_sample_rates_test PRIVATE seabass_core_testing)
target_include_directories(engine_sample_rates_test PRIVATE src tests)
target_link_libraries(engine_sample_rates_test PRIVATE DjInterop SQLite::SQLite3 ZLIB::ZLIB)
add_test(NAME engine_sample_rates_test COMMAND engine_sample_rates_test)

# The repaired image is written durably, like every other write onto a
# stick, so this test needs the writer and its long-path helper: both come
# from seabass_core_testing.
add_executable(engine_artwork_test tests/engine_artwork_test.cpp)
target_link_libraries(engine_artwork_test PRIVATE seabass_core_testing)
target_include_directories(engine_artwork_test PRIVATE src tests)
target_compile_definitions(engine_artwork_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(engine_artwork_test PRIVATE SQLite::SQLite3 Threads::Threads)
add_test(NAME engine_artwork_test COMMAND engine_artwork_test)

add_executable(engine_artwork_relabel_test tests/engine_artwork_relabel_test.cpp)
target_link_libraries(engine_artwork_relabel_test PRIVATE seabass_core_testing)
target_include_directories(engine_artwork_relabel_test PRIVATE src tests)
target_compile_definitions(engine_artwork_relabel_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(engine_artwork_relabel_test PRIVATE SQLite::SQLite3 Threads::Threads)
add_test(NAME engine_artwork_relabel_test COMMAND engine_artwork_relabel_test)

add_executable(junk_cue_test
    tests/junk_cue_test.cpp
)
target_link_libraries(junk_cue_test PRIVATE seabass_core_testing)
target_include_directories(junk_cue_test PRIVATE src)
add_test(NAME junk_cue_test COMMAND junk_cue_test)

add_executable(clustered_cue_test tests/clustered_cue_test.cpp)
target_link_libraries(clustered_cue_test PRIVATE seabass_core)
target_include_directories(clustered_cue_test PRIVATE src)
target_compile_definitions(clustered_cue_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME clustered_cue_test COMMAND clustered_cue_test)

add_executable(matching_policy_test
    tests/matching_policy_test.cpp
)
target_link_libraries(matching_policy_test PRIVATE seabass_core_testing)
target_include_directories(matching_policy_test PRIVATE src)
add_test(NAME matching_policy_test COMMAND matching_policy_test)

add_executable(library_statistics_test
    src/domain/library_statistics.cpp
    src/domain/camelot_key.cpp
    tests/library_statistics_test.cpp
)
target_include_directories(library_statistics_test PRIVATE src)
add_test(NAME library_statistics_test COMMAND library_statistics_test)

add_executable(disk_usage_test
    src/domain/disk_usage.cpp
    tests/disk_usage_test.cpp
)
target_include_directories(disk_usage_test PRIVATE src)
add_test(NAME disk_usage_test COMMAND disk_usage_test)

add_executable(filesystem_compatibility_test
    src/domain/filesystem_compatibility.cpp
    tests/filesystem_compatibility_test.cpp
)
target_include_directories(filesystem_compatibility_test PRIVATE src)
add_test(NAME filesystem_compatibility_test COMMAND filesystem_compatibility_test)

add_executable(track_matching_test
    tests/track_matching_test.cpp
)
target_link_libraries(track_matching_test PRIVATE seabass_core_testing)
target_include_directories(track_matching_test PRIVATE src)
add_test(NAME track_matching_test COMMAND track_matching_test)

add_executable(camelot_key_test
    src/domain/camelot_key.cpp
    tests/camelot_key_test.cpp
)
target_include_directories(camelot_key_test PRIVATE src)
add_test(NAME camelot_key_test COMMAND camelot_key_test)

# The beat grid a playing track's display keeps time by: the marker
# arithmetic by hand, and both readers against the committed fixture.
add_executable(beat_grid_test tests/beat_grid_test.cpp)
target_include_directories(beat_grid_test PRIVATE src)
target_link_libraries(beat_grid_test PRIVATE seabass_core SQLite::SQLite3)
add_test(NAME beat_grid_test COMMAND beat_grid_test ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(beat_grid_test PROPERTIES LABELS "integration")

# The scrolling waveform the zoomed popup draws (#104), from analysis
# files made byte by byte: the fixtures carry no waveform sections.
# The audio detail's columns and bands with no decoder (Qt-free).
add_executable(audio_detail_builder_test src/domain/audio_detail_waveform.cpp tests/audio_detail_builder_test.cpp)
target_include_directories(audio_detail_builder_test PRIVATE src)
add_test(NAME audio_detail_builder_test COMMAND audio_detail_builder_test)

add_executable(detail_waveform_test tests/detail_waveform_test.cpp)
target_include_directories(detail_waveform_test PRIVATE src)
target_link_libraries(detail_waveform_test PRIVATE seabass_core)
add_test(NAME detail_waveform_test COMMAND detail_waveform_test)

# The grid a waveform draws (#40): what the views are handed, and none for
# an Engine row that records no sample rate. QtCore for the QVariantList
# the views take.
if(TARGET Qt6::Core)
    add_executable(beat_grid_display_test src/gui/beat_grid_display.cpp tests/beat_grid_display_test.cpp)
    target_include_directories(beat_grid_display_test PRIVATE src tests)
    target_link_libraries(beat_grid_display_test PRIVATE seabass_core Qt6::Core DjInterop SQLite::SQLite3)
    target_compile_definitions(beat_grid_display_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME beat_grid_display_test COMMAND beat_grid_display_test)
endif()

add_executable(audio_levels_test
    src/domain/audio_levels.cpp
    tests/audio_levels_test.cpp
)
target_include_directories(audio_levels_test PRIVATE src)
add_test(NAME audio_levels_test COMMAND audio_levels_test)

add_executable(engine_overview_test
    src/domain/engine_overview.cpp
    tests/engine_overview_test.cpp
)
target_include_directories(engine_overview_test PRIVATE src)
add_test(NAME engine_overview_test COMMAND engine_overview_test)

add_executable(rekordbox_key_parser_test
    tests/rekordbox_key_parser_test.cpp
)
target_link_libraries(rekordbox_key_parser_test PRIVATE seabass_core_testing)
target_include_directories(rekordbox_key_parser_test PRIVATE src)
target_link_libraries(rekordbox_key_parser_test PRIVATE DjInterop)
add_test(NAME rekordbox_key_parser_test COMMAND rekordbox_key_parser_test)

add_executable(sync_planning_test
    tests/sync_planning_test.cpp
)
target_link_libraries(sync_planning_test PRIVATE seabass_core_testing)
target_include_directories(sync_planning_test PRIVATE src)
add_test(NAME sync_planning_test COMMAND sync_planning_test)
# Every small no-tempo shape settles and loses nothing (#267), on its own.
add_test(NAME sync_planning_enumeration_test COMMAND sync_planning_test --enumerate)

# A loop and a hot cue on one pad (#516): every small shape on two or three
# pads, every answer applied and planned again, settles and makes no pair.
add_executable(sync_loop_pad_table_test
    tests/sync_loop_pad_table_test.cpp
)
target_link_libraries(sync_loop_pad_table_test PRIVATE seabass_core_testing)
target_include_directories(sync_loop_pad_table_test PRIVATE src)
add_test(NAME sync_loop_pad_table_test COMMAND sync_loop_pad_table_test)

# Sync after Rekordbox Export's planner: the three-way merge of baseline,
# rekordbox and Engine for tracks, playlists, membership and metadata.
add_executable(engine_update_planning_test
    tests/engine_update_planning_test.cpp
)
target_link_libraries(engine_update_planning_test PRIVATE seabass_core_testing)
target_include_directories(engine_update_planning_test PRIVATE src)
add_test(NAME engine_update_planning_test COMMAND engine_update_planning_test)

# The planner's input as seabass-cli sync-after-export and the GUI build
# it: stick-relative paths and their keys, the pdbImportKey map, the
# playlist tree with its folders, and the fileExists predicate.
add_executable(plan_engine_update_test
    tests/plan_engine_update_test.cpp
)
target_link_libraries(plan_engine_update_test PRIVATE seabass_core_testing)
target_include_directories(plan_engine_update_test PRIVATE src)
add_test(NAME plan_engine_update_test COMMAND plan_engine_update_test)

# The stick card badge's cheap answer for Sync after Rekordbox Export,
# every branch from hand-built Tracks stage rows: with a baseline (paths,
# playlists, ratings, declined items, the sequence) and without one (the
# additive part of the fallback, the counter test).
add_executable(summarize_engine_update_test
    tests/summarize_engine_update_test.cpp
)
target_link_libraries(summarize_engine_update_test PRIVATE seabass_core_testing)
target_include_directories(summarize_engine_update_test PRIVATE src)
add_test(NAME summarize_engine_update_test COMMAND summarize_engine_update_test)

# The model of how rekordbox and Engine count the start of an MP3 (#50):
# mp3guessenc's classes and the per-decoder lead-in, from hand-built
# Mp3LeadIn values.
add_executable(mp3_lead_in_test
    tests/mp3_lead_in_test.cpp
)
target_link_libraries(mp3_lead_in_test PRIVATE seabass_core_testing)
target_include_directories(mp3_lead_in_test PRIVATE src)
add_test(NAME mp3_lead_in_test COMMAND mp3_lead_in_test)

# readMp3LeadIn over the committed MP3s in tests/fixtures/mp3-lead-in
# (tools/mp3-offset-probe/make-lead-in-fixtures.sh made them): the parsed
# fields and class per file, and the cap on how much of a file it reads.
add_executable(mp3_lead_in_reader_test
    tests/mp3_lead_in_reader_test.cpp
)
target_link_libraries(mp3_lead_in_reader_test PRIVATE seabass_core_testing)
target_include_directories(mp3_lead_in_reader_test PRIVATE src)
add_test(NAME mp3_lead_in_reader_test COMMAND mp3_lead_in_reader_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/mp3-lead-in)

# What the player adds to cues and beat grids to put them on the timeline
# it plays on (#50), over the same fixtures.
add_executable(playback_timeline_test
    tests/playback_timeline_test.cpp
)
target_link_libraries(playback_timeline_test PRIVATE seabass_core_testing)
target_include_directories(playback_timeline_test PRIVATE src tests)
add_test(NAME playback_timeline_test COMMAND playback_timeline_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/mp3-lead-in)

add_executable(engine_cue_translation_test
    tests/engine_cue_translation_test.cpp
)
target_link_libraries(engine_cue_translation_test PRIVATE seabass_core_testing)
target_include_directories(engine_cue_translation_test PRIVATE src)
add_test(NAME engine_cue_translation_test COMMAND engine_cue_translation_test)

add_executable(tracks_in_no_playlist_test tests/tracks_in_no_playlist_test.cpp)
target_link_libraries(tracks_in_no_playlist_test PRIVATE seabass_core_testing)
target_include_directories(tracks_in_no_playlist_test PRIVATE src)
add_test(NAME tracks_in_no_playlist_test COMMAND tracks_in_no_playlist_test)

add_executable(cue_beat_alignment_test tests/cue_beat_alignment_test.cpp)
target_link_libraries(cue_beat_alignment_test PRIVATE seabass_core_testing)
target_include_directories(cue_beat_alignment_test PRIVATE src)
add_test(NAME cue_beat_alignment_test COMMAND cue_beat_alignment_test)

# Every loop of the rekordbox fixtures through the rule before #257 and the
# rule after, side by side: nothing differs at the default tolerance.
add_executable(cue_beat_alignment_fixtures_test tests/cue_beat_alignment_fixtures_test.cpp)
target_link_libraries(cue_beat_alignment_fixtures_test PRIVATE seabass_core Qt6::Core DjInterop SQLite::SQLite3)
target_include_directories(cue_beat_alignment_fixtures_test PRIVATE src)
target_compile_definitions(cue_beat_alignment_fixtures_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME cue_beat_alignment_fixtures_test COMMAND cue_beat_alignment_fixtures_test)

add_executable(beat_timeline_test tests/beat_timeline_test.cpp)
target_link_libraries(beat_timeline_test PRIVATE seabass_core_testing)
target_include_directories(beat_timeline_test PRIVATE src)
add_test(NAME beat_timeline_test COMMAND beat_timeline_test)

add_executable(playlist_tracks_deletion_test tests/playlist_tracks_deletion_test.cpp)
target_link_libraries(playlist_tracks_deletion_test PRIVATE seabass_core_testing)
target_include_directories(playlist_tracks_deletion_test PRIVATE src)
add_test(NAME playlist_tracks_deletion_test COMMAND playlist_tracks_deletion_test)

add_executable(playlist_sync_test tests/playlist_sync_test.cpp)
target_link_libraries(playlist_sync_test PRIVATE seabass_core_testing)
target_include_directories(playlist_sync_test PRIVATE src)
add_test(NAME playlist_sync_test COMMAND playlist_sync_test)

add_executable(playlist_tree_order_test tests/playlist_tree_order_test.cpp)
target_link_libraries(playlist_tree_order_test PRIVATE seabass_core_testing)
target_include_directories(playlist_tree_order_test PRIVATE src)
add_test(NAME playlist_tree_order_test COMMAND playlist_tree_order_test)

add_executable(phased_progress_test tests/phased_progress_test.cpp)
target_link_libraries(phased_progress_test PRIVATE seabass_core_testing)
target_include_directories(phased_progress_test PRIVATE src)
add_test(NAME phased_progress_test COMMAND phased_progress_test)

add_executable(hidden_engine_cues_test tests/hidden_engine_cues_test.cpp)
target_link_libraries(hidden_engine_cues_test PRIVATE seabass_core_testing)
target_include_directories(hidden_engine_cues_test PRIVATE src)
add_test(NAME hidden_engine_cues_test COMMAND hidden_engine_cues_test)

# Which Windows drive letter is a stick: plain facts in, so on every
# platform.
add_executable(windows_drive_acceptance_test tests/windows_drive_acceptance_test.cpp)
target_include_directories(windows_drive_acceptance_test PRIVATE src)
add_test(NAME windows_drive_acceptance_test COMMAND windows_drive_acceptance_test)

# What the elevated Windows format script compares before it wipes, and
# what its answers mean. Where there is a PowerShell, the script also runs,
# with every disk command replaced by a stand-in.
add_executable(windows_format_script_test tests/windows_format_script_test.cpp)
target_include_directories(windows_format_script_test PRIVATE src)
add_test(NAME windows_format_script_test COMMAND windows_format_script_test)

add_executable(format_usb_stick_test
    tests/format_usb_stick_test.cpp
)
target_link_libraries(format_usb_stick_test PRIVATE seabass_core_testing)
target_include_directories(format_usb_stick_test PRIVATE src)
add_test(NAME format_usb_stick_test COMMAND format_usb_stick_test)

add_executable(stick_root_scan_test
    tests/stick_root_scan_test.cpp
)
target_link_libraries(stick_root_scan_test PRIVATE seabass_core)
target_include_directories(stick_root_scan_test PRIVATE src)
add_test(NAME stick_root_scan_test COMMAND stick_root_scan_test)

add_executable(cross_source_sync_conflict_test
    src/domain/cross_source_sync_conflict.cpp
    tests/cross_source_sync_conflict_test.cpp
)
target_link_libraries(cross_source_sync_conflict_test PRIVATE seabass_core_testing)
target_include_directories(cross_source_sync_conflict_test PRIVATE src)
add_test(NAME cross_source_sync_conflict_test COMMAND cross_source_sync_conflict_test)

# The playlist diff: set first, order second. Pure domain, compiled
# straight from its one source like track_scope_test.
add_executable(playlist_diff_test
    src/domain/playlist_diff.cpp
    tests/playlist_diff_test.cpp
)
target_include_directories(playlist_diff_test PRIVATE src)
add_test(NAME playlist_diff_test COMMAND playlist_diff_test)

# The rekordbox baseline of Sync after Rekordbox Export: the B of its
# three-way merge, built from what the readers give. Pure domain.
add_executable(rekordbox_baseline_test tests/rekordbox_baseline_test.cpp)
target_link_libraries(rekordbox_baseline_test PRIVATE seabass_core_testing)
target_include_directories(rekordbox_baseline_test PRIVATE src)
add_test(NAME rekordbox_baseline_test COMMAND rekordbox_baseline_test)

# #457: what a save of Seabass's own takes into the record.
add_executable(adopt_agreed_test tests/adopt_agreed_test.cpp)
target_link_libraries(adopt_agreed_test PRIVATE seabass_core_testing)
target_include_directories(adopt_agreed_test PRIVATE src)
add_test(NAME adopt_agreed_test COMMAND adopt_agreed_test)

# #562: a playlist renamed in Seabass, and an export with its old name.
add_executable(playlists_renamed_here_test tests/playlists_renamed_here_test.cpp)
target_link_libraries(playlists_renamed_here_test PRIVATE seabass_core_testing)
target_include_directories(playlists_renamed_here_test PRIVATE src)
add_test(NAME playlists_renamed_here_test COMMAND playlists_renamed_here_test)

# The baseline's file on the stick: gzip around BackupManifest-style TSV
# with a #sha256 line. Round trip of every field, and every way the file
# can be wrong refused with an error naming it.
add_executable(rekordbox_baseline_file_test tests/rekordbox_baseline_file_test.cpp)
target_link_libraries(rekordbox_baseline_file_test PRIVATE seabass_core_testing ZLIB::ZLIB)
add_test(NAME rekordbox_baseline_file_test COMMAND rekordbox_baseline_file_test)

# Update Backup Stick (#348): who changed what between two sticks, against
# the note of what both had in common; and the note's file.
foreach(test stick_comparison_test stick_pairing_test compared_library_test backup_stick_note_file_test)
    add_executable(${test} tests/${test}.cpp)
    target_link_libraries(${test} PRIVATE seabass_core_testing ZLIB::ZLIB)
    target_include_directories(${test} PRIVATE src)
    add_test(NAME ${test} COMMAND ${test})
endforeach()

add_executable(rekordbox_baseline_more_file_test tests/rekordbox_baseline_more_file_test.cpp)
target_link_libraries(rekordbox_baseline_more_file_test PRIVATE seabass_core_testing ZLIB::ZLIB)
add_test(NAME rekordbox_baseline_more_file_test COMMAND rekordbox_baseline_more_file_test)

add_executable(deleted_tracks_record_test tests/deleted_tracks_record_test.cpp)
target_link_libraries(deleted_tracks_record_test PRIVATE seabass_core_testing ZLIB::ZLIB)
add_test(NAME deleted_tracks_record_test COMMAND deleted_tracks_record_test)

add_executable(recorded_my_tags_test tests/recorded_my_tags_test.cpp)
target_link_libraries(recorded_my_tags_test PRIVATE seabass_core_testing ZLIB::ZLIB)
add_test(NAME recorded_my_tags_test COMMAND recorded_my_tags_test)

add_executable(track_scope_test
    src/domain/track_scope.cpp
    tests/track_scope_test.cpp
)
target_include_directories(track_scope_test PRIVATE src)
add_test(NAME track_scope_test COMMAND track_scope_test)

# The names pickers have for playlists, two that read the same included.
add_executable(playlist_names_test
    src/domain/track_scope.cpp
    tests/playlist_names_test.cpp
)
target_include_directories(playlist_names_test PRIVATE src)
add_test(NAME playlist_names_test COMMAND playlist_names_test)

# library_catalog_cache.cpp lives in src/gui/ (it's the format-string ->
# concrete-reader dispatch every controller's own scan-task function
# already did, just consolidated) but needs no Qt itself -- realScan()/
# realMtime() reference the rekordbox/engine/onelibrary readers directly,
# so this links the full seabass_core (which already PUBLIC-links
# rekordbox_format/DjInterop/SQLite3) rather than hand-picking individual
# infrastructure .cpp files. The test itself only exercises the injected-
# fake constructor, never realScan()/realMtime(), but the linker still
# needs those symbols to resolve since they're compiled into the same
# translation unit.
add_executable(library_catalog_cache_test
    src/gui/library_catalog_cache.cpp
    tests/library_catalog_cache_test.cpp
)
target_include_directories(library_catalog_cache_test PRIVATE src)
# DjInterop + SQLite: the browsed-backup case makes its own Engine library
# (a row with a cue and no recorded sample rate).
target_link_libraries(library_catalog_cache_test PRIVATE seabass_core Threads::Threads DjInterop SQLite::SQLite3)
# The real metadata probe, so the Engine Cues stage has files to ask for
# their sample rate; without TagLib that case cannot run.
if(TARGET seabass_taglib)
    target_link_libraries(library_catalog_cache_test PRIVATE seabass_taglib)
    target_compile_definitions(library_catalog_cache_test PRIVATE SEABASS_TEST_HAVE_PROBE)
endif()
# The fixture for the analysis-file freshness case (a pad stored on a
# player moves an ANLZ file and neither catalog file).
add_test(NAME library_catalog_cache_test COMMAND library_catalog_cache_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)

# The catalog cache as six tests compiled it each for themselves: assert()
# live, and WITHOUT SEABASS_HAVE_TAGLIB, so its Cues stage takes rates from
# the null probe. That last part is why this is not seabass_edit's copy,
# which is built with TagLib when the build has it, and why the tests that
# want the TagLib probe (library_catalog_cache_test, and
# library_fingerprint_reader_test below) keep compiling their own. Qt-free,
# like the cache itself, so it is here rather than with the Qt test
# libraries.
add_library(seabass_catalog_cache_testing STATIC src/gui/library_catalog_cache.cpp)
target_include_directories(seabass_catalog_cache_testing PUBLIC src)
target_link_libraries(seabass_catalog_cache_testing PUBLIC seabass_core Threads::Threads)
target_compile_options(seabass_catalog_cache_testing PRIVATE ${SEABASS_TESTING_LIBRARY_OPTIONS})

# catalogPathForFormat() answers in the forward-slash form a QString path
# has. Compiles stick_catalogs.cpp, and links the catalog cache it reads
# through.
add_executable(stick_catalogs_test
    src/gui/stick_catalogs.cpp
    tests/stick_catalogs_test.cpp
)
target_include_directories(stick_catalogs_test PRIVATE src)
target_link_libraries(stick_catalogs_test PRIVATE seabass_catalog_cache_testing seabass_core Threads::Threads)
add_test(NAME stick_catalogs_test COMMAND stick_catalogs_test)

# The fingerprint reader's cue decisions: the advisor's second-step rule,
# and "cues known" taken from the cache entry that served the tracks, over
# a copy of the committed fixture. Compiles the reader and the cache it
# reads through, as library_catalog_cache_test does; QtCore only for the
# QString paths the reader takes.
if(TARGET Qt6::Core)
    add_executable(library_fingerprint_reader_test
        src/gui/library_fingerprint_reader.cpp
        src/gui/library_catalog_cache.cpp
        tests/library_fingerprint_reader_test.cpp
    )
    target_include_directories(library_fingerprint_reader_test PRIVATE src)
    target_link_libraries(library_fingerprint_reader_test PRIVATE seabass_core Qt6::Core Threads::Threads DjInterop)
    # The real duration probe, so the Full stage has something to probe
    # in the duration case; without TagLib that case cannot run.
    if(TARGET seabass_taglib)
        target_link_libraries(library_fingerprint_reader_test PRIVATE seabass_taglib)
        target_compile_definitions(library_fingerprint_reader_test PRIVATE SEABASS_TEST_HAVE_PROBE)
    endif()
    add_test(NAME library_fingerprint_reader_test COMMAND library_fingerprint_reader_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
endif()

add_executable(library_fingerprint_test
    tests/library_fingerprint_test.cpp
)
target_include_directories(library_fingerprint_test PRIVATE src)
target_link_libraries(library_fingerprint_test PRIVATE seabass_core)
add_test(NAME library_fingerprint_test COMMAND library_fingerprint_test)

add_executable(advise_stick_backup_test
    tests/advise_stick_backup_test.cpp
)
target_include_directories(advise_stick_backup_test PRIVATE src)
target_link_libraries(advise_stick_backup_test PRIVATE seabass_core)
add_test(NAME advise_stick_backup_test COMMAND advise_stick_backup_test)

add_executable(transfer_estimate_test
    tests/transfer_estimate_test.cpp
)
target_include_directories(transfer_estimate_test PRIVATE src)
add_test(NAME transfer_estimate_test COMMAND transfer_estimate_test)

add_executable(step_estimate_test
    tests/step_estimate_test.cpp
)
target_include_directories(step_estimate_test PRIVATE src)
add_test(NAME step_estimate_test COMMAND step_estimate_test)

if(TARGET Qt6::Test)
    add_executable(transfer_keep_alive_test tests/transfer_keep_alive_test.cpp)
    target_include_directories(transfer_keep_alive_test PRIVATE src)
    target_link_libraries(transfer_keep_alive_test PRIVATE Qt6::Core Qt6::Test)
    add_test(NAME transfer_keep_alive_test COMMAND transfer_keep_alive_test)
    set_tests_properties(transfer_keep_alive_test PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

add_executable(fuzzy_matcher_test
    src/domain/fuzzy_matcher.cpp
    tests/fuzzy_matcher_test.cpp
)
target_include_directories(fuzzy_matcher_test PRIVATE src)
add_test(NAME fuzzy_matcher_test COMMAND fuzzy_matcher_test)

add_executable(track_queries_test
    src/domain/track_queries.cpp
    tests/track_queries_test.cpp
)
target_include_directories(track_queries_test PRIVATE src)
add_test(NAME track_queries_test COMMAND track_queries_test)

# KaitaiRekordboxReader resolves its analysis-file source from the library
# root itself, so that a stick backup browsed in place is read correctly by
# every existing caller without one of them changing (see
# anlzSourceForPioneerRoot). The cost: the pdb reader pulls in the archive
# stack, which seabass_core_testing carries.
add_executable(cue_color_normalization_test tests/cue_color_normalization_test.cpp)
target_link_libraries(cue_color_normalization_test PRIVATE seabass_core_testing)
target_include_directories(cue_color_normalization_test PRIVATE src)
target_link_libraries(cue_color_normalization_test PRIVATE DjInterop rekordbox_format kaitai_cpp_stl_runtime
    ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME cue_color_normalization_test COMMAND cue_color_normalization_test)

# The analysis-path index decides which file a cue write lands in, so it
# is checked against the single-id lookup it replaces on every id the
# fixture holds, on every id it does not, and on databases it cannot read.
add_executable(anlz_path_index_test
    tests/anlz_path_index_test.cpp
)
target_link_libraries(anlz_path_index_test PRIVATE seabass_core_testing)
target_include_directories(anlz_path_index_test PRIVATE src)
target_link_libraries(anlz_path_index_test PRIVATE rekordbox_format kaitai_cpp_stl_runtime)
add_test(NAME anlz_path_index_test COMMAND anlz_path_index_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(anlz_path_index_test PROPERTIES LABELS "integration")

add_executable(anlz_cue_codec_test
    tests/anlz_cue_codec_test.cpp
)
target_link_libraries(anlz_cue_codec_test PRIVATE seabass_core_testing)
target_include_directories(anlz_cue_codec_test PRIVATE src)
add_test(NAME anlz_cue_codec_test COMMAND anlz_cue_codec_test)

add_executable(anlz_legacy_cue_codec_test
    tests/anlz_legacy_cue_codec_test.cpp
)
target_link_libraries(anlz_legacy_cue_codec_test PRIVATE seabass_core_testing)
target_include_directories(anlz_legacy_cue_codec_test PRIVATE src)
add_test(NAME anlz_legacy_cue_codec_test COMMAND anlz_legacy_cue_codec_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(anlz_legacy_cue_codec_test PROPERTIES LABELS "integration")

add_executable(legacy_memory_list_audit_test
    tests/legacy_memory_list_audit_test.cpp
)
target_link_libraries(legacy_memory_list_audit_test PRIVATE seabass_core_testing)
target_include_directories(legacy_memory_list_audit_test PRIVATE src tests)
add_test(NAME legacy_memory_list_audit_test COMMAND legacy_memory_list_audit_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)

# Also reads the planted files the way the readers' cue pass does
# (readAnalysisFileCues), whose count the stick summary shows, so it links
# the reader as cue_color_normalization_test does.
add_executable(cue_list_health_test tests/cue_list_health_test.cpp)
target_link_libraries(cue_list_health_test PRIVATE seabass_core_testing kaitai_cpp_stl_runtime SQLite::SQLite3)
target_include_directories(cue_list_health_test PRIVATE src tests)
add_test(NAME cue_list_health_test COMMAND cue_list_health_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)

# Reads the raw bytes of all three cue lists after a write, so a writer
# that keeps only one of them up to date fails here. See the file's own
# comment: this is the test issue #33 did not have.
add_executable(rekordbox_cue_lists_agree_test tests/rekordbox_cue_lists_agree_test.cpp)
target_link_libraries(rekordbox_cue_lists_agree_test PRIVATE seabass_core_testing)
target_include_directories(rekordbox_cue_lists_agree_test PRIVATE src tests)
target_link_libraries(rekordbox_cue_lists_agree_test PRIVATE rekordbox_format kaitai_cpp_stl_runtime)
add_test(NAME rekordbox_cue_lists_agree_test COMMAND rekordbox_cue_lists_agree_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(rekordbox_cue_lists_agree_test PROPERTIES LABELS "integration")

add_executable(anlz_file_test
    tests/anlz_file_test.cpp
)
target_link_libraries(anlz_file_test PRIVATE seabass_core_testing)
target_include_directories(anlz_file_test PRIVATE src)
add_test(NAME anlz_file_test COMMAND anlz_file_test)

add_executable(rekordbox_loop_cue_test
    tests/rekordbox_loop_cue_test.cpp
)
target_include_directories(rekordbox_loop_cue_test PRIVATE src)
target_link_libraries(rekordbox_loop_cue_test PRIVATE rekordbox_format)
add_test(NAME rekordbox_loop_cue_test COMMAND rekordbox_loop_cue_test)

# Issue #51: a loop whose end lies before its start reads clamped to its
# start in every cue reader (rekordbox ANLZ, OneLibrary's cue table,
# Engine), so a turned-round loop round-trips as one cue.
add_executable(cue_loop_end_clamp_test
    tests/cue_loop_end_clamp_test.cpp
)
target_include_directories(cue_loop_end_clamp_test PRIVATE src tests)
target_link_libraries(cue_loop_end_clamp_test PRIVATE seabass_core_testing DjInterop SQLite::SQLite3 ZLIB::ZLIB ${CMAKE_DL_LIBS})
add_test(NAME cue_loop_end_clamp_test COMMAND cue_loop_end_clamp_test)

add_executable(local_restore_test
    tests/local_restore_test.cpp
)
target_link_libraries(local_restore_test PRIVATE seabass_core_testing)
target_include_directories(local_restore_test PRIVATE src)
add_test(NAME local_restore_test COMMAND local_restore_test)

add_executable(pdb_rating_write_test tests/pdb_rating_write_test.cpp)
target_include_directories(pdb_rating_write_test PRIVATE src)
target_compile_definitions(pdb_rating_write_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(pdb_rating_write_test PRIVATE seabass_core)
add_test(NAME pdb_rating_write_test COMMAND pdb_rating_write_test)

add_executable(metadata_restore_test
    src/domain/metadata_restore.cpp
    tests/metadata_restore_test.cpp
)
target_link_libraries(metadata_restore_test PRIVATE seabass_core_testing)
target_include_directories(metadata_restore_test PRIVATE src)
add_test(NAME metadata_restore_test COMMAND metadata_restore_test)

add_executable(metadata_backup_plan_test
    src/domain/metadata_backup_plan.cpp
    tests/metadata_backup_plan_test.cpp
)
target_link_libraries(metadata_backup_plan_test PRIVATE seabass_core_testing)
target_include_directories(metadata_backup_plan_test PRIVATE src)
add_test(NAME metadata_backup_plan_test COMMAND metadata_backup_plan_test)

add_executable(utc_timestamp_test
    tests/utc_timestamp_test.cpp
)
target_link_libraries(utc_timestamp_test PRIVATE seabass_core_testing)
target_include_directories(utc_timestamp_test PRIVATE src)
add_test(NAME utc_timestamp_test COMMAND utc_timestamp_test)

add_executable(metadata_merge_test
    tests/metadata_merge_test.cpp
)
target_link_libraries(metadata_merge_test PRIVATE seabass_core_testing)
target_include_directories(metadata_merge_test PRIVATE src)
add_test(NAME metadata_merge_test COMMAND metadata_merge_test)

add_executable(durable_file_write_test
    tests/durable_file_write_test.cpp
)
target_link_libraries(durable_file_write_test PRIVATE seabass_core_testing)
target_include_directories(durable_file_write_test PRIVATE src)
add_test(NAME durable_file_write_test COMMAND durable_file_write_test)

add_executable(file_holders_test
    tests/file_holders_test.cpp
)
target_link_libraries(file_holders_test PRIVATE seabass_core_testing)
target_include_directories(file_holders_test PRIVATE src tests)
add_test(NAME file_holders_test COMMAND file_holders_test)

# The question who has a file open, asked from a waiting loop at a pace:
# at once, then every 200 ms while the file is held, never an old free (#541).
add_executable(question_pace_test tests/question_pace_test.cpp)
target_link_libraries(question_pace_test PRIVATE seabass_core_testing SQLite::SQLite3)
target_include_directories(question_pace_test PRIVATE src tests)
add_test(NAME question_pace_test COMMAND question_pace_test)

add_executable(stick_file_writer_test tests/stick_file_writer_test.cpp)
target_link_libraries(stick_file_writer_test PRIVATE seabass_core_testing)
target_include_directories(stick_file_writer_test PRIVATE src)
add_test(NAME stick_file_writer_test COMMAND stick_file_writer_test)

add_executable(shared_read_stream_test
    tests/shared_read_stream_test.cpp
)
target_link_libraries(shared_read_stream_test PRIVATE seabass_core_testing)
target_include_directories(shared_read_stream_test PRIVATE src)
add_test(NAME shared_read_stream_test COMMAND shared_read_stream_test)

add_executable(scratch_dir_guard_test
    tests/scratch_dir_guard_test.cpp
)
target_include_directories(scratch_dir_guard_test PRIVATE src)
add_test(NAME scratch_dir_guard_test COMMAND scratch_dir_guard_test)

add_executable(own_folder_test tests/own_folder_test.cpp src/infrastructure/system/process_liveness.cpp)
target_include_directories(own_folder_test PRIVATE src tests)
target_link_libraries(own_folder_test PRIVATE Threads::Threads)
add_test(NAME own_folder_test COMMAND own_folder_test)

add_executable(bulk_write_strategy_test
    src/infrastructure/bulk_write_strategy.cpp
    src/infrastructure/backup/stick_space.cpp
    src/infrastructure/system/available_memory.cpp
    tests/bulk_write_strategy_test.cpp
)
target_include_directories(bulk_write_strategy_test PRIVATE src)
add_test(NAME bulk_write_strategy_test COMMAND bulk_write_strategy_test)

add_executable(stick_space_test
    src/infrastructure/backup/stick_space.cpp
    src/infrastructure/system/available_memory.cpp
    tests/stick_space_test.cpp
)
target_include_directories(stick_space_test PRIVATE src)
add_test(NAME stick_space_test COMMAND stick_space_test)

add_executable(filesystem_backup_store_test tests/filesystem_backup_store_test.cpp)
target_link_libraries(filesystem_backup_store_test PRIVATE seabass_core_testing)
target_include_directories(filesystem_backup_store_test PRIVATE src)
target_link_libraries(filesystem_backup_store_test PRIVATE ZLIB::ZLIB)
add_test(NAME filesystem_backup_store_test COMMAND filesystem_backup_store_test)

# A stick database read from a copy (infrastructure/database_read_copy.hpp):
# a WAL-mode database without its -wal is read whole from the copy by the
# platform's SQLite, macOS's included, and the original is not touched.
add_executable(database_read_copy_test tests/database_read_copy_test.cpp)
target_link_libraries(database_read_copy_test PRIVATE seabass_core_testing)
target_include_directories(database_read_copy_test PRIVATE src tests)
add_test(NAME database_read_copy_test COMMAND database_read_copy_test)

# Reading a stick changes no file on it (#110): a scan, the cue reads and
# a sync analysis on a copy of the anonymized fixture leave every file's
# bytes and modification time alone, the -wal and -shm of OneLibrary and
# of an Engine m.db in WAL mode included.
add_executable(stick_read_leaves_stick_alone_test tests/stick_read_leaves_stick_alone_test.cpp
    tests/stick_read_wal_switch.cpp)
target_link_libraries(stick_read_leaves_stick_alone_test PRIVATE seabass_core SQLite::SQLite3)
target_include_directories(stick_read_leaves_stick_alone_test PRIVATE src tests)
add_test(NAME stick_read_leaves_stick_alone_test COMMAND stick_read_leaves_stick_alone_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(stick_read_leaves_stick_alone_test PROPERTIES LABELS "integration")

# The store's refusals: a record whose manifest is missing or damaged, an
# archive gone or replaced by a directory, writes the filesystem refuses.
add_executable(filesystem_backup_store_error_paths_test tests/filesystem_backup_store_error_paths_test.cpp)
target_link_libraries(filesystem_backup_store_error_paths_test PRIVATE seabass_core_testing)
target_include_directories(filesystem_backup_store_error_paths_test PRIVATE src)
target_link_libraries(filesystem_backup_store_error_paths_test PRIVATE ZLIB::ZLIB)
add_test(NAME filesystem_backup_store_error_paths_test COMMAND filesystem_backup_store_error_paths_test)

# What is said of a stick that cannot be written to (#364).
add_executable(stick_trouble_test tests/stick_trouble_test.cpp)
target_include_directories(stick_trouble_test PRIVATE src tests)
target_link_libraries(stick_trouble_test PRIVATE seabass_core)
add_test(NAME stick_trouble_test COMMAND stick_trouble_test)

# readWholeFile() and its readers: part of a file is never taken for all.
add_executable(whole_file_test tests/whole_file_test.cpp)
target_link_libraries(whole_file_test PRIVATE seabass_core)
target_include_directories(whole_file_test PRIVATE src)
add_test(NAME whole_file_test COMMAND whole_file_test)

add_executable(backup_record_torn_append_test tests/backup_record_torn_append_test.cpp)
target_link_libraries(backup_record_torn_append_test PRIVATE seabass_core_testing)
target_include_directories(backup_record_torn_append_test PRIVATE src)
target_link_libraries(backup_record_torn_append_test PRIVATE ZLIB::ZLIB)
add_test(NAME backup_record_torn_append_test COMMAND backup_record_torn_append_test)

# copy-beatgrids covers a file it did not foresee before changing it: into
# the run's backup, noted absent there, or refused when it cannot be looked at.
add_executable(cover_file_late_test tests/cover_file_late_test.cpp)
target_link_libraries(cover_file_late_test PRIVATE seabass_core_testing)
target_include_directories(cover_file_late_test PRIVATE src tests)
add_test(NAME cover_file_late_test COMMAND cover_file_late_test)

add_executable(stick_write_lock_test
    tests/stick_write_lock_test.cpp
)
target_link_libraries(stick_write_lock_test PRIVATE seabass_core_testing)
target_include_directories(stick_write_lock_test PRIVATE src)
target_link_libraries(stick_write_lock_test PRIVATE Threads::Threads)
add_test(NAME stick_write_lock_test COMMAND stick_write_lock_test)

add_executable(stick_identity_test tests/stick_identity_test.cpp)
target_include_directories(stick_identity_test PRIVATE src)
add_test(NAME stick_identity_test COMMAND stick_identity_test)

add_executable(stick_path_match_test tests/stick_path_match_test.cpp)
target_include_directories(stick_path_match_test PRIVATE src)
add_test(NAME stick_path_match_test COMMAND stick_path_match_test)

add_executable(stick_containment_test tests/stick_containment_test.cpp)
target_include_directories(stick_containment_test PRIVATE src)
target_link_libraries(stick_containment_test PRIVATE seabass_core_testing)
add_test(NAME stick_containment_test COMMAND stick_containment_test)

add_executable(stick_presence_diff_test tests/stick_presence_diff_test.cpp)
target_include_directories(stick_presence_diff_test PRIVATE src)
add_test(NAME stick_presence_diff_test COMMAND stick_presence_diff_test)

if(APPLE)
    # diskutil's refusals, read: which program holds the stick, and whether
    # retrying the eject can help.
    add_executable(diskutil_refusal_test tests/diskutil_refusal_test.cpp)
    target_link_libraries(diskutil_refusal_test PRIVATE seabass_core)
    target_include_directories(diskutil_refusal_test PRIVATE src)
    add_test(NAME diskutil_refusal_test COMMAND diskutil_refusal_test)
endif()

add_executable(mount_unless_mounted_test tests/mount_unless_mounted_test.cpp)
target_include_directories(mount_unless_mounted_test PRIVATE src)
target_link_libraries(mount_unless_mounted_test PRIVATE seabass_core_testing)
add_test(NAME mount_unless_mounted_test COMMAND mount_unless_mounted_test)

# The environment variable that keeps the test suites off the real sticks
# (see media_factory.cpp) is itself tested: a guard nobody reads is no
# guard.
add_executable(removable_media_ignored_test tests/removable_media_ignored_test.cpp)
target_include_directories(removable_media_ignored_test PRIVATE src tests)
target_link_libraries(removable_media_ignored_test PRIVATE seabass_core)
add_test(NAME removable_media_ignored_test COMMAND removable_media_ignored_test)

# seabass-cli's read path, run against the anonymized fixture: the counts
# its reports must give (the same ones corpus_test records in
# SET-EXPECTATIONS.txt), its exit codes, and that reading leaves every
# catalog of the fixture byte for byte as it was. tests/cli_expect.cmake
# checks exit code and output together, which neither
# PASS_REGULAR_EXPRESSION nor WILL_FAIL can. "|" separates list items.
set(_cli_fixture "${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library")
set(_cli_rekordbox "${_cli_fixture}/rekordbox")
set(_cli_engine "${_cli_fixture}/engine")
set(_cli_catalogs
    "${_cli_rekordbox}/rekordbox/export.pdb|${_cli_rekordbox}/rekordbox/exportLibrary.db|${_cli_rekordbox}/rekordbox/exportLibrary.db-wal|${_cli_rekordbox}/rekordbox/exportLibrary.db-shm|${_cli_engine}/Database2/m.db")
set(_cli_rekordbox_counts "tracks:           1161\\n|tracks with cues: 222\\n|total cues:       317\\n")
set(_cli_engine_counts "tracks:           1564\\n|tracks with cues: 125\\n|total cues:       219\\n")
# The fixture has no audio files, so an Engine row no player analysed has no
# sample rate and gets no cues (#433): a test about something else gives its
# copy's rows one first.
add_executable(give_engine_rows_a_rate tests/give_engine_rows_a_rate.cpp)
target_include_directories(give_engine_rows_a_rate PRIVATE src tests)
target_link_libraries(give_engine_rows_a_rate PRIVATE SQLite::SQLite3)

function(seabass_cli_test name)
    cmake_parse_arguments(PARSE_ARGV 1 cli "" "EXIT;COPY_FROM;COPY_TO;UNCHANGED_TREE;DAMAGE;RATES" "ARGS;EXPECT;FORBID;COUNT;EXISTS")
    list(JOIN cli_ARGS "|" _args)
    list(JOIN cli_EXISTS "|" _exists)
    list(JOIN cli_EXPECT "|" _expect)
    list(JOIN cli_FORBID "|" _forbid)
    list(JOIN cli_COUNT "|" _count)
    list(JOIN cli_DAMAGE "|" _damage)
    set(_give_rates "")
    if(cli_RATES)
        set(_give_rates $<TARGET_FILE:give_engine_rows_a_rate>)
    endif()
    add_test(NAME ${name}
        COMMAND ${CMAKE_COMMAND} "-DCLI=$<TARGET_FILE:seabass-cli>" "-DARGS=${_args}" "-DEXIT=${cli_EXIT}"
                "-DEXPECT=${_expect}" "-DFORBID=${_forbid}" "-DUNCHANGED=${_cli_catalogs}" "-DCOUNT=${_count}"
                "-DCOPY_FROM=${cli_COPY_FROM}" "-DCOPY_TO=${cli_COPY_TO}" "-DUNCHANGED_TREE=${cli_UNCHANGED_TREE}"
                "-DDAMAGE=${_damage}" "-DRATES=${cli_RATES}" "-DGIVE_RATES=${_give_rates}"
                "-DEXISTS=${_exists}" -P ${CMAKE_SOURCE_DIR}/tests/cli_expect.cmake)
    # A bare flag with no PATH would look for a real stick.
    set_tests_properties(${name} PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")
endfunction()

# analysis-ledger --reset on a scratch stick: what cannot be used is moved
# aside, never deleted; a ledger that can be read is never moved.
# The ledger that can be read is written by the ledger's own writer: the
# CMake the project requires has no raw gzip.
add_executable(write_empty_analysis_ledger tests/write_empty_analysis_ledger.cpp)
target_link_libraries(write_empty_analysis_ledger PRIVATE seabass_core)
add_test(NAME cli_analysis_ledger_reset
    COMMAND ${CMAKE_COMMAND} "-DCLI=$<TARGET_FILE:seabass-cli>"
            "-DWRITE_LEDGER=$<TARGET_FILE:write_empty_analysis_ledger>"
            "-DSCRATCH=${CMAKE_BINARY_DIR}/test-scratch/cli_analysis_ledger_reset"
            -P ${CMAKE_SOURCE_DIR}/tests/cli_analysis_ledger_reset.cmake)
# backups --clean on a scratch stick whose last save did not finish (#429).
add_test(NAME cli_backups_clean_unfinished
    COMMAND ${CMAKE_COMMAND} "-DCLI=$<TARGET_FILE:seabass-cli>"
            "-DSCRATCH=${CMAKE_BINARY_DIR}/test-scratch/cli_backups_clean_unfinished"
            -P ${CMAKE_SOURCE_DIR}/tests/cli_backups_clean_unfinished.cmake)
set_tests_properties(cli_backups_clean_unfinished PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

seabass_cli_test(cli_help EXIT 0 ARGS --help
    EXPECT "Usage" "seabass-cli scan .--rekordbox" "seabass-cli sync --rekordbox"
           "seabass-cli sync-after-export .--rekordbox" "  sync-after-export  Compares"
           "  --overwrite-player-waveforms  copy-beatgrids --waveforms: write over the\n"
           "default: such a waveform is left alone.\n")
seabass_cli_test(cli_no_command EXIT 1 ARGS --verbose EXPECT "Usage")
seabass_cli_test(cli_unknown_command EXIT 1 ARGS frobnicate EXPECT "unknown command: frobnicate" "Usage")
seabass_cli_test(cli_unknown_option EXIT 1 ARGS scan --bogus EXPECT "unknown option: --bogus")
seabass_cli_test(cli_option_missing_value EXIT 1 ARGS scan --track EXPECT "--track requires a name to search for")
# The summary counts the analysis files whose legacy and modern cue lists
# disagree (#60), the fixture's 203 that cue_list_health_test's cue list
# audit counts too. Engine has no analysis files and says nothing.
seabass_cli_test(cli_scan_rekordbox EXIT 0 ARGS scan --rekordbox ${_cli_rekordbox}
    EXPECT ${_cli_rekordbox_counts} "total cues:       317\\n  203 cue lists disagree\\n"
           "\\n9b55b1 Track \\(Artist 228\\) .503s."
    FORBID "\\nengine\\n" "duplicate")
seabass_cli_test(cli_scan_engine EXIT 0 ARGS scan --engine ${_cli_engine}
    EXPECT ${_cli_engine_counts} "\\n8f6acc Track \\(Artist 001\\) .332s." "1 warning\\(s\\) hidden"
    FORBID "\\nrekordbox\\n" "duplicate" "cue list")
# Verbose shows what the default hides: each track's id and file, and the
# warning the Engine reader raised. No duplicate groups in this fixture.
seabass_cli_test(cli_scan_verbose EXIT 0 ARGS scan --verbose --rekordbox ${_cli_rekordbox} --engine ${_cli_engine}
    EXPECT ${_cli_rekordbox_counts} ${_cli_engine_counts} "  id=[0-9]+ file="
           "track id=690: read field by field"
    FORBID "hidden" "duplicate")
seabass_cli_test(cli_scan_track EXIT 0 ARGS scan --rekordbox ${_cli_rekordbox} --track "Artist 228"
    EXPECT ${_cli_rekordbox_counts} "\\n9b55b1 Track \\(Artist 228\\) .503s.\\n  plays: 0\\n  playlist: Playlist 022 \\(position 2\\)")
seabass_cli_test(cli_scan_track_no_match EXIT 0 ARGS scan --rekordbox ${_cli_rekordbox} --track zzzzqqqq
    EXPECT "no tracks matching \"zzzzqqqq\"")
seabass_cli_test(cli_scan_needs_cues EXIT 0 ARGS scan --rekordbox ${_cli_rekordbox} --needs-cues 3
    EXPECT "\\n40a472 Track \\(Artist 3\\) .439s.\\n  plays: 3\\n"
    FORBID "hot [0-9]+ @" "mem [0-9]+ @")
seabass_cli_test(cli_scan_no_stick EXIT 1 ARGS scan --rekordbox
    EXPECT "no rekordbox USB stick found")
# 28, not the 213 of before: 185 of those were a rekordbox memory cue at
# 0:00 offered to Engine, which "Ignore cues at 0:00" (on by default)
# now keeps out of the comparison.
#
# Since #59 OneLibrary's cues are its analysis files', and Engine is paired
# only with the OneLibrary rows no DeviceLibrary row speaks for (the app's
# rule; the CLI used to pair every row). So 1383 matched, not 2427; 1 copy
# to OneLibrary, not the 28 its cue table made up; and 30 to Engine, not 28,
# with the OneLibrary-only rows now offering what their files hold.
#
# Every choice says why (2026-10-04). Both of the fixture's choices were
# choices before; the second is the brief's own example, Engine's pad 1 514 ms
# from OneLibrary's. ("." stands for the ";" a CMake list cannot hold.)
#
# On a copy, because sync opens exportLibrary.db, and the first SQLite
# connection to a WAL database truncates its -shm and rebuilds it. The
# rebuilt file is byte for byte the committed one, so this test's own
# check passed, but a cli_* test hashing the fixture at that moment saw
# the -shm changed (CI, 2026-11-24). Nothing in the copy may change.
set(_cli_sync_dry "${CMAKE_BINARY_DIR}/test-fixture-copies/cli_sync_dry_run")
seabass_cli_test(cli_sync_dry_run EXIT 0
    COPY_FROM ${_cli_fixture} COPY_TO ${_cli_sync_dry} UNCHANGED_TREE ${_cli_sync_dry}
    ARGS sync --dry-run --rekordbox ${_cli_sync_dry}/rekordbox --engine ${_cli_sync_dry}/engine
    EXPECT "rekordbox tracks:  1161\\n" "engine tracks:     1469\\n" "onelibrary tracks: 1644\\n"
           "matched tracks:    1383\\n" "Would copy cues to Engine DJ for 30 track\\(s\\)"
           "Would copy cues to rekordbox for 8 track\\(s\\)" "Would copy cues to OneLibrary for 1 track\\(s\\)"
           "Cues differ on both sides for 2 track\\(s\\) in a way sync cannot settle"
           "  why: Pad 2: Engine DJ empty, OneLibrary 0:26.332" "OneLibrary 1:37.583. and 1 more pad differs\\n"
           "  why: Pad 1 is 514 ms apart \\(more than half a beat at 128 BPM\\): Engine DJ 0:30.765, OneLibrary 0:30.251, and 4 more pads differ\\n"
           "--dry-run: no changes made."
    FORBID "Apply the" "backed up")
# The scan reads the stick's alignment cache and writes nothing on the
# stick (tests/cli_scan_alignment_cache.cmake). Needs a decoder: its first
# half lines two real files up by decoding them.
if(TARGET seabass_audio_qt)
    file(STRINGS "${CMAKE_SOURCE_DIR}/src/infrastructure/local/alignment_cache.hpp" _alignment_method
         REGEX "MethodVersion = [0-9]+;")
    string(REGEX REPLACE ".*MethodVersion = ([0-9]+).*" "\\1" _alignment_method "${_alignment_method}")
    add_test(NAME cli_scan_alignment_cache
        COMMAND ${CMAKE_COMMAND} "-DCLI=$<TARGET_FILE:seabass-cli>"
                "-DENGINE=${CMAKE_SOURCE_DIR}/tests/fixtures/duplicate_engine_library"
                "-DALIGNMENT=${CMAKE_SOURCE_DIR}/tests/fixtures/alignment"
                "-DSCRATCH=${CMAKE_BINARY_DIR}/test-scratch/cli_scan_alignment_cache"
                "-DMETHOD=${_alignment_method}" -P ${CMAKE_SOURCE_DIR}/tests/cli_scan_alignment_cache.cmake)
    set_tests_properties(cli_scan_alignment_cache PROPERTIES
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen" TIMEOUT 300)
endif()

seabass_cli_test(cli_sync_one_catalog EXIT 1 ARGS sync --engine ${_cli_engine}
    EXPECT "sync needs at least two catalogs, found: no rekordbox, engine, no onelibrary")

# A track whose cues cannot be read is left alone, and named (#263): DAMAGE
# overwrites the analysis file of 70abd2.mp3 in a fresh copy of the fixture
# with bytes no ANLZ reader can use. It used to look like a track without
# cues and get Engine's planned for it. The others are written as usual.
set(_cli_sync_unread "${CMAKE_BINARY_DIR}/test-fixture-copies/cli_sync_unread_cues")
seabass_cli_test(cli_sync_unread_cues EXIT 0
    COPY_FROM ${_cli_fixture} COPY_TO ${_cli_sync_unread}
    DAMAGE "rekordbox/USBANLZ/P022/00023806/ANLZ0000.EXT"
    RATES engine
    ARGS sync --auto --rekordbox ${_cli_sync_unread}/rekordbox --engine ${_cli_sync_unread}/engine
    EXPECT "Would copy cues to OneLibrary for 1 track\\(s\\):\\n  \"efd3b8\\.mp3\": 1 hot\\n"
           "left alone, its cues could not be read: 70abd2 Track"
           "\\nsync summary\\n  synced 30 track\\(s\\) to Engine: copied 118 cue\\(s\\) total\\n  synced 8 track\\(s\\) to rekordbox: copied 18 cue\\(s\\) total\\n  synced 1 track\\(s\\) to OneLibrary: copied 1 cue\\(s\\) total\\n"
    FORBID "error:")

# #433: the same sync onto rows as the fixture has them. Those without a
# sample rate are left alone, each named with why; the others are written.
set(_cli_sync_no_rate "${CMAKE_BINARY_DIR}/test-fixture-copies/cli_sync_without_a_rate")
seabass_cli_test(cli_sync_without_a_rate EXIT 0
    COPY_FROM ${_cli_fixture} COPY_TO ${_cli_sync_no_rate}
    ARGS sync --auto --rekordbox ${_cli_sync_no_rate}/rekordbox --engine ${_cli_sync_no_rate}/engine
    EXPECT "was left alone, nothing of it was changed: Engine's library does not hold its sample rate, and its audio file is not on the stick"
           "\nsync summary\n  synced [1-9][0-9]* track"
           "\nwarning: +left [1-9][0-9]* track[(]s[)] alone: where Engine has their cues could not be told"
    FORBID "error:")

# #335: `seabass-cli sync` gives a pad it creates in rekordbox the source's
# cue name and colour, as the app's two Syncs do: 4f0b5d.mp3 has no hot pad
# in the fixture's rekordbox, and Engine's named pad 4 and pad 1 loop go
# onto it with their names.
add_test(NAME cli_sync_names_new_pads
    COMMAND ${CMAKE_COMMAND} "-DCLI=$<TARGET_FILE:seabass-cli>"
            "-DFIXTURE=${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library"
            "-DSCRATCH=${CMAKE_BINARY_DIR}/test-scratch/cli_sync_names_new_pads"
            "-DGIVE_RATES=$<TARGET_FILE:give_engine_rows_a_rate>"
            -P ${CMAKE_SOURCE_DIR}/tests/cli_sync_names_new_pads.cmake)
set_tests_properties(cli_sync_names_new_pads PROPERTIES
    ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1" TIMEOUT 300)

# Sync after Rekordbox Export's proposal, read-only, over a fresh copy of
# the fixture (never the fixture in place): the copy is a stick in the
# Sync Needed state (export.pdb 15132, Engine counter 14204) with no
# baseline, so everything is the fallback. Counts pinned by hand from the
# catalogs read without Seabass (export.pdb parsed by a script, m.db
# through Python's sqlite3), 2026-10-09:
#   rekordbox 1161 tracks, 24 playlists and no folders; Engine 1564 rows,
#   95 streaming (left out), 33 playlists.
#   The fixture's Engine paths sit under engine/ ("Contents/x.mp3" in the
#   Engine folder) and its two catalogs number artists apart, so the pairs
#   are made on the filename, and every one of the 1161 rekordbox
#   filenames is one of Engine's 1469: no track to add and none refused.
#   Engine's 308 others all carry pdbImportKey 14204: 308 conflicts
#   ("Engine imported this track ..."), none of Engine's own tracks.
#   8 rekordbox playlists have no Engine playlist of their name, and 7 of
#   them share a name with a sibling: "Playlist" 3 times, "Playlis" and
#   "Playlist 0" twice each. Engine holds one playlist per path, so each
#   of those 3 paths is one conflict ("rekordbox has 3 playlists spelled
#   ...") with no create and none of its 294, 93 and 164 membership rows:
#   1 create left ("Playlist 01"), membership 1476 - 551 = 925, conflicts
#   1242 + 3 = 1245, changes 1511 - 7 - 551 = 953, less the one track whose
#   only difference was Engine's cue point (not a memory cue since
#   2026-10-17): 952. 17 Engine playlists have no rekordbox one: 17 kept.
# The conflict and kept totals (1245, 1177) and the change total are the
# command's own answer, pinned against regressions. Exit 1: something to
# do. No file in the copy appears, goes or changes.
set(_cli_sae_copy "${CMAKE_BINARY_DIR}/test-fixture-copies/cli_sync_after_export")
seabass_cli_test(cli_sync_after_export EXIT 1
    COPY_FROM ${_cli_fixture} COPY_TO ${_cli_sae_copy} UNCHANGED_TREE ${_cli_sae_copy}
    ARGS sync-after-export --rekordbox ${_cli_sae_copy}/rekordbox --engine ${_cli_sae_copy}/engine
    EXPECT "rekordbox tracks:  1161\\n" "engine tracks:     1564 \\(95 streaming, left out\\)\\n"
           "rekordbox playlists and folders: 24\\n" "engine playlists and folders:    33\\n"
           "rekordbox export now: 15132\\n"
           "\\nNo earlier record of this stick\\. What rekordbox has and Engine DJ lacks is taken as added in rekordbox and is offered; what Engine DJ has and rekordbox lacks is left for you to decide\\. Anything you leave undecided stays as it is and is asked again next time\\.\\n"
           "\\nPlaylists to create, rename, delete \\(1\\)\\n" "\\nPlaylist membership \\(925\\)\\n"
           "\\nConflicts \\(1246\\)\\n" "\\nEngine DJ's own, kept \\(1177\\)\\n"
           "total: 952 change\\(s\\), 952 checked. 1246 conflict\\(s\\). 1177 of Engine DJ's own kept. 0 not added\\n"
           "read-only: nothing was written."
    COUNT "1=\\n  \\[x\\] create playlist \""
          "3=\\n      why: rekordbox has [23] playlists spelled \"Playlist?( 0)?\" here"
          "308=\\n      why: Engine DJ imported this track from rekordbox, which no longer lists it"
          "0=Engine DJ's own track: no rekordbox import put it there"
          "17=\\n      why: Engine DJ's own playlist: rekordbox has nothing at this path\\n"
          "1=\\n      why: 12 tracks have a genre in rekordbox that Engine DJ does not have, and Seabass cannot tell which side changed it\\. Choose one side for all, or leave it open\\.\\n"
          "1=\\[ \\] genre on Engine DJ of Contents/"
    FORBID "Tracks to add to Engine" "Tracks to remove from Engine" "\\nNot added \\(" "Compared with how"
           "nothing to do")
seabass_cli_test(cli_sync_after_export_one_catalog EXIT 2 ARGS sync-after-export --engine ${_cli_engine}
    EXPECT "sync-after-export needs a stick with both a rekordbox export and an Engine library")

# Copy Beat Grids over fresh copies of the fixture. Its Engine library has
# 1564 rows, 95 of them streaming; the 1161 rekordbox tracks all pair by
# filename (the fixture has no audio). 188 of the pairs are rows the
# player analysed, each with a rekordbox grid in its analysis file: those
# are written; the other 973 are rows the player has not analysed, left
# alone by default. Every run checks each row first and prints what it
# would write, the dry run stopping there. The dry run and the declined
# prompt (stdin is empty, so the question is answered no) change no file
# of their copy, nor create one (stdin is not a terminal, so the declined
# run never prints the question): UNCHANGED_TREE watches the whole copy,
# stick root and Seabass folder included. A plain scan of the fixture
# creates nothing either (no audio, so no length to cache), so this is
# also "nothing beyond what scanning creates". The real run backs Engine
# up and records the 188 grids in the ledger; run again on the same copy,
# the check finds every grid already there and the run stops before the
# question, the stick lock, a backup or the ledger.
set(_cli_bg_dry "${CMAKE_BINARY_DIR}/test-fixture-copies/cli_copy_beatgrids_dry_run")
seabass_cli_test(cli_copy_beatgrids_dry_run EXIT 0
    COPY_FROM ${_cli_fixture} COPY_TO ${_cli_bg_dry} UNCHANGED_TREE ${_cli_bg_dry}
    ARGS copy-beatgrids --dry-run --rekordbox ${_cli_bg_dry}/rekordbox --engine ${_cli_bg_dry}/engine
    EXPECT "rekordbox tracks:  1161\\n" "engine tracks:     1469 \\(95 streaming, left out\\)\\n"
           "matched tracks:    1161\\n" "rekordbox only:    0\\n"
           "\\ncopy-beatgrids preview\\n  would be written: +185\\n  not analysed by the player yet: +973\\n  left out, cues off its beats: +3\\n  total: +1161\\n"
           "--dry-run: no changes made."
    FORBID "backed up" "copy-beatgrids summary" "Copy rekordbox's beat grid to the" "\\n  written:" "left out by")
set(_cli_bg_declined "${CMAKE_BINARY_DIR}/test-fixture-copies/cli_copy_beatgrids_declined")
seabass_cli_test(cli_copy_beatgrids_declined EXIT 0
    COPY_FROM ${_cli_fixture} COPY_TO ${_cli_bg_declined} UNCHANGED_TREE ${_cli_bg_declined}
    ARGS copy-beatgrids --rekordbox ${_cli_bg_declined}/rekordbox --engine ${_cli_bg_declined}/engine
    EXPECT "\\n  would be written: +185\\n  not analysed by the player yet: +973\\n  left out, cues off its beats: +3\\n  total: +1161\\n"
           "skipped: no changes made."
    FORBID "backed up" "copy-beatgrids summary")
# The CLI prints a path the platform's way (pathToUtf8), so the backup
# path's separators are "\" on Windows: "." takes either.
set(_cli_bg_copy "${CMAKE_BINARY_DIR}/test-fixture-copies/cli_copy_beatgrids")
seabass_cli_test(cli_copy_beatgrids_run EXIT 0
    COPY_FROM ${_cli_fixture} COPY_TO ${_cli_bg_copy}
    ARGS copy-beatgrids --auto --rekordbox ${_cli_bg_copy}/rekordbox --engine ${_cli_bg_copy}/engine
    EXPECT "matched tracks:    1161\\n"
           "\\n  would be written: +185\\n  not analysed by the player yet: +973\\n  left out, cues off its beats: +3\\n  total: +1161\\n"
           "backed up Engine to [^\\n]*.Seabass.backups.[0-9T]+-copy-beatgrids\\n"
           "\\ncopy-beatgrids summary\\n  written: +185\\n  not analysed by the player yet: +973\\n  left out, cues off its beats: +3\\n  total: +1161\\n"
    FORBID "already the same" "failed" "edited on Engine" "locked on Engine"
    EXISTS "${_cli_bg_copy}/Seabass/beat-grids.tsv" "${_cli_bg_copy}/Seabass/backups/*-copy-beatgrids/*")
set_tests_properties(cli_copy_beatgrids_run PROPERTIES FIXTURES_SETUP cli_copy_beatgrids_copy)
seabass_cli_test(cli_copy_beatgrids_again EXIT 0 UNCHANGED_TREE ${_cli_bg_copy}
    ARGS copy-beatgrids --auto --rekordbox ${_cli_bg_copy}/rekordbox --engine ${_cli_bg_copy}/engine
    EXPECT "\\n  would be written: +0\\n  already the same: +185\\n  not analysed by the player yet: +973\\n  left out, cues off its beats: +3\\n  total: +1161\\n"
           "nothing would be written: no changes made."
    FORBID "backed up" "failed" "copy-beatgrids summary")
set_tests_properties(cli_copy_beatgrids_again PROPERTIES FIXTURES_REQUIRED cli_copy_beatgrids_copy)

# --track: one named track's grid, for trying it on a player first. The
# filter "artist 228 - " (lowercase: case is ignored) matches one matched
# track, one the player analysed: the check and the run name one grid and
# the 1160 others as left out. engine_beat_data_diff then compares every
# row's beatData with the fixture's, byte for byte: exactly one row
# differs (Engine id 25), the rest are identical, and the ledger has one
# entry. A filter that matches nothing stops before the check, says so,
# exits 0 and leaves the whole copy as it was.
add_executable(engine_beat_data_diff tests/engine_beat_data_diff.cpp)
target_link_libraries(engine_beat_data_diff PRIVATE seabass_core_testing SQLite::SQLite3)
target_include_directories(engine_beat_data_diff PRIVATE src)
set(_cli_bg_track "${CMAKE_BINARY_DIR}/test-fixture-copies/cli_copy_beatgrids_track")
seabass_cli_test(cli_copy_beatgrids_track EXIT 0
    COPY_FROM ${_cli_fixture} COPY_TO ${_cli_bg_track}
    ARGS copy-beatgrids --auto --track "artist 228 - " --rekordbox ${_cli_bg_track}/rekordbox
         --engine ${_cli_bg_track}/engine
    EXPECT "--track \"artist 228 - \": 1 matched track\\(s\\) kept, 1160 left out\\n"
           "\\n  would be written: +1\\n  total: +1\\n  left out by --track: +1160\\n"
           "\\ncopy-beatgrids summary\\n  written: +1\\n  total: +1\\n  left out by --track: +1160\\n"
    FORBID "failed" "not analysed by the player")
set_tests_properties(cli_copy_beatgrids_track PROPERTIES FIXTURES_SETUP cli_copy_beatgrids_track_copy)
add_test(NAME cli_copy_beatgrids_track_rows
    COMMAND engine_beat_data_diff ${_cli_engine}/Database2/m.db ${_cli_bg_track}/engine/Database2/m.db ${_cli_bg_track})
set_tests_properties(cli_copy_beatgrids_track_rows PROPERTIES FIXTURES_REQUIRED cli_copy_beatgrids_track_copy
    PASS_REGULAR_EXPRESSION "^rows: 1566/1566\nbeat data changed: 1\nchanged: 25\nledger entries: 1\n$")
set(_cli_bg_none "${CMAKE_BINARY_DIR}/test-fixture-copies/cli_copy_beatgrids_track_none")
seabass_cli_test(cli_copy_beatgrids_track_none EXIT 0
    COPY_FROM ${_cli_fixture} COPY_TO ${_cli_bg_none} UNCHANGED_TREE ${_cli_bg_none}
    ARGS copy-beatgrids --auto --track "no such track" --rekordbox ${_cli_bg_none}/rekordbox
         --engine ${_cli_bg_none}/engine
    EXPECT "--track \"no such track\": 0 matched track\\(s\\) kept, 1161 left out\\n"
           "nothing to copy: no matched track has \"no such track\" in its title or its \"artist - title\"."
    FORBID "copy-beatgrids preview" "copy-beatgrids summary" "backed up")
# A real run the check finds nothing to write for ("artist 001 - " is one
# track the player has not analysed) stops after the check, --auto or
# not: no question, no stick lock (Seabass/backups/.write.lock), backup,
# ledger or log line, which UNCHANGED_TREE over the fresh copy holds it to.
set(_cli_bg_nothing "${CMAKE_BINARY_DIR}/test-fixture-copies/cli_copy_beatgrids_nothing")
seabass_cli_test(cli_copy_beatgrids_nothing EXIT 0
    COPY_FROM ${_cli_fixture} COPY_TO ${_cli_bg_nothing} UNCHANGED_TREE ${_cli_bg_nothing}
    ARGS copy-beatgrids --auto --track "artist 001 - " --rekordbox ${_cli_bg_nothing}/rekordbox
         --engine ${_cli_bg_nothing}/engine
    EXPECT "\\n  would be written: +0\\n  not analysed by the player yet: +1\\n  total: +1\\n"
           "nothing would be written: no changes made."
    FORBID "copy-beatgrids summary" "backed up")
seabass_cli_test(cli_copy_beatgrids_bad_unanalysed EXIT 1 ARGS copy-beatgrids --unanalysed maybe
    EXPECT "--unanalysed takes skip, fill or fill-lock, got \"maybe\"")

# copy-beatgrids --waveforms (an experiment): rekordbox's whole analysis.
# On TESTSHARK as it was after the Prime Go+ (tests/fixtures/testshark_t73,
# m-after-R1b.db): 11 rows, 5 analysed by a player, 6 not; the rekordbox
# export has the colour preview and the scrolling waveform (.EXT) for all
# 11 and no .2EX, and the audio heads give TagLib the files' rates. So the
# check finds all 11 grids to write and the 6 unanalysed rows to complete;
# the 5 waveforms the player drew are left alone (6 waveforms to write),
# unless --overwrite-player-waveforms is given (all 11). The dry runs
# change nothing. The run, with --overwrite-player-waveforms, backs Engine up (the
# overview files it creates noted absent in that backup, so a restore
# takes them away), writes, and engine_analysis_rows then decodes what it
# left: 11 rows analysed, each record 68 bytes, each overview 1024 points,
# each grid set, and an overview file for each row over that row's own
# length. Run again it finds everything already there and writes nothing.
# --playlist keeps one rekordbox playlist (by its own name, case ignored);
# --no-overview-file and --zero-loudness complete that playlist's 4
# unanalysed rows with no file and zero loudness. A name no playlist has
# is an error, and so are the options --waveforms does not go with.
# Needs TagLib: without it no file has a rate and no row is completed.
if(TARGET seabass_taglib)
    add_executable(engine_analysis_rows tests/engine_analysis_rows.cpp)
    target_link_libraries(engine_analysis_rows PRIVATE seabass_core_testing SQLite::SQLite3 ZLIB::ZLIB)
    target_include_directories(engine_analysis_rows PRIVATE src)
    set(_cli_t73 "${CMAKE_BINARY_DIR}/test-fixture-copies/cli_t73_stick")
    add_test(NAME cli_copy_analysis_setup
        COMMAND ${CMAKE_COMMAND} -DFIXTURE=${CMAKE_SOURCE_DIR}/tests/fixtures/testshark_t73 -DDB=m-after-R1b.db
                -DOUT=${_cli_t73} -P ${CMAKE_SOURCE_DIR}/tests/assemble_t73_stick.cmake)
    set_tests_properties(cli_copy_analysis_setup PROPERTIES FIXTURES_SETUP cli_t73_stick)

    set(_cli_an_dry "${CMAKE_BINARY_DIR}/test-fixture-copies/cli_copy_analysis_dry_run")
    seabass_cli_test(cli_copy_analysis_dry_run EXIT 0
        COPY_FROM ${_cli_t73} COPY_TO ${_cli_an_dry} UNCHANGED_TREE ${_cli_an_dry}
        ARGS copy-beatgrids --dry-run --waveforms --rekordbox ${_cli_an_dry}/PIONEER --engine "${_cli_an_dry}/Engine Library"
        EXPECT "matched tracks:    11\\n"
               "waveforms the player drew: left alone\\n"
               "\\ncopy-beatgrids preview\\n  would be written: +11\\n  total: +11\\n  waveforms that would be written: 6\\n  player's waveform, left alone: +5\\n  waveforms total: +11\\n  rows that would be completed: +6\\n"
               "--dry-run: no changes made."
        FORBID "backed up" "copy-beatgrids summary" "rows completed:" "\\n  written:")
    set(_cli_an_dry_over "${CMAKE_BINARY_DIR}/test-fixture-copies/cli_copy_analysis_dry_run_overwrite")
    seabass_cli_test(cli_copy_analysis_dry_run_overwrite EXIT 0
        COPY_FROM ${_cli_t73} COPY_TO ${_cli_an_dry_over} UNCHANGED_TREE ${_cli_an_dry_over}
        ARGS copy-beatgrids --dry-run --waveforms --overwrite-player-waveforms --rekordbox ${_cli_an_dry_over}/PIONEER
             --engine "${_cli_an_dry_over}/Engine Library"
        EXPECT "waveforms the player drew: written over\\n"
               "\\ncopy-beatgrids preview\\n  would be written: +11\\n  total: +11\\n  waveforms that would be written: 11\\n  waveforms total: +11\\n  rows that would be completed: +6\\n"
               "--dry-run: no changes made."
        FORBID "backed up" "copy-beatgrids summary" "left alone: +")
    set_tests_properties(cli_copy_analysis_dry_run_overwrite PROPERTIES FIXTURES_REQUIRED cli_t73_stick)

    set(_cli_an_run "${CMAKE_BINARY_DIR}/test-fixture-copies/cli_copy_analysis")
    seabass_cli_test(cli_copy_analysis_run EXIT 0
        COPY_FROM ${_cli_t73} COPY_TO ${_cli_an_run}
        ARGS copy-beatgrids --auto --waveforms --overwrite-player-waveforms --rekordbox ${_cli_an_run}/PIONEER --engine "${_cli_an_run}/Engine Library"
        EXPECT "rows that would be completed: +6\\n"
               "backed up Engine to [^\\n]*.Seabass.backups.[0-9T]+-copy-beatgrids\\n"
               "\\ncopy-beatgrids summary\\n  written: +11\\n  total: +11\\n  waveforms written: +11\\n  waveforms total: +11\\n  rows completed: +6\\n  Engine's own analysis kept: +5\\n"
        FORBID "failed" "would be written: +0"
        EXISTS "${_cli_an_run}/Seabass/beat-grids.tsv" "${_cli_an_run}/Seabass/backups/*-copy-beatgrids/backup.zip"
               "${_cli_an_run}/Engine Library/Database2/OverviewData/00000000-0000-4000-8000-000000000040/1.rgb")
    add_test(NAME cli_copy_analysis_rows COMMAND engine_analysis_rows "${_cli_an_run}/Engine Library")
    set_tests_properties(cli_copy_analysis_rows PROPERTIES FIXTURES_REQUIRED cli_copy_analysis_copy
        PASS_REGULAR_EXPRESSION "^rows: 11\nanalysed: 11\nrecords of 68 bytes: 11\nrecords with zero loudness: 0\noverviews of 1024 points: 11\nbeat grids set: 11\noverview files: 11\noverview files matching their row: 11\n$")
    # The backup holds m.db and notes the 11 overview files and the record
    # of the grids as absent.
    add_test(NAME cli_copy_analysis_backup_manifest
        COMMAND ${CMAKE_COMMAND} -DDIR=${_cli_an_run}/Seabass/backups -P ${CMAKE_SOURCE_DIR}/tests/print_backup_manifests.cmake)
    # (CMake's regular expressions have no {11}.)
    string(REPEAT "ABSENT\t[^\n]*/OverviewData/00000000-0000-4000-8000-000000000040/[0-9]+\\.rgb\n" 11 _cli_an_absent)
    # And the 5 rows the Prime 4 had analysed got their analysis kept, each
    # entry new, so noted absent too.
    string(REPEAT "ABSENT\tSeabass/engine-analysis/[0-9a-f]+\\.tsv\n" 5 _cli_an_kept)
    set_tests_properties(cli_copy_analysis_backup_manifest PROPERTIES FIXTURES_REQUIRED cli_copy_analysis_copy
        PASS_REGULAR_EXPRESSION "Database2/m.db\t[^\n]*\n${_cli_an_absent}ABSENT\tSeabass/beat-grids\\.tsv\n${_cli_an_kept}$")
    seabass_cli_test(cli_copy_analysis_again EXIT 0 UNCHANGED_TREE ${_cli_an_run}
        ARGS copy-beatgrids --auto --waveforms --overwrite-player-waveforms --rekordbox ${_cli_an_run}/PIONEER --engine "${_cli_an_run}/Engine Library"
        EXPECT "\\n  would be written: +0\\n  already the same: +11\\n  total: +11\\n  waveforms that would be written: 0\\n  waveforms already the same: +11\\n  waveforms total: +11\\n  rows that would be completed: +0\\n"
               "nothing would be written: no changes made."
        FORBID "backed up" "failed" "copy-beatgrids summary")
    set_tests_properties(cli_copy_analysis_run PROPERTIES FIXTURES_REQUIRED cli_t73_stick
        FIXTURES_SETUP cli_copy_analysis_copy)
    set_tests_properties(cli_copy_analysis_again PROPERTIES FIXTURES_REQUIRED cli_copy_analysis_copy)
    set_tests_properties(cli_copy_analysis_dry_run PROPERTIES FIXTURES_REQUIRED cli_t73_stick)

    set(_cli_an_pl "${CMAKE_BINARY_DIR}/test-fixture-copies/cli_copy_analysis_playlist")
    seabass_cli_test(cli_copy_analysis_playlist EXIT 0
        COPY_FROM ${_cli_t73} COPY_TO ${_cli_an_pl}
        ARGS copy-beatgrids --auto --waveforms --no-overview-file --zero-loudness --playlist "t73 renamed"
             --rekordbox ${_cli_an_pl}/PIONEER --engine "${_cli_an_pl}/Engine Library"
        EXPECT "--playlist: 5 track\\(s\\) kept, 6 left out\\n"
               "overview files: left out \\(for testing on hardware\\)"
               "\\ncopy-beatgrids summary\\n  written: +5\\n  total: +5\\n  left out by --playlist: +6\\n  waveforms written: +4\\n  player's waveform, left alone: +1\\n  waveforms total: +5\\n  rows completed: +4\\n"
        FORBID "failed")
    set_tests_properties(cli_copy_analysis_playlist PROPERTIES FIXTURES_REQUIRED cli_t73_stick
        FIXTURES_SETUP cli_copy_analysis_playlist_copy)
    add_test(NAME cli_copy_analysis_playlist_rows COMMAND engine_analysis_rows "${_cli_an_pl}/Engine Library")
    set_tests_properties(cli_copy_analysis_playlist_rows PROPERTIES FIXTURES_REQUIRED cli_copy_analysis_playlist_copy
        PASS_REGULAR_EXPRESSION "^rows: 11\nanalysed: 9\nrecords of 68 bytes: 9\nrecords with zero loudness: 4\noverviews of 1024 points: 9\nbeat grids set: 9\noverview files: 0\n")

    # The ways back. On a copy of its own: copied (5 analyses kept), then
    # --restore-engine-analysis checked (--dry-run, nothing changes), run
    # (the 5 put back, their overview files gone again since the player had
    # none, the 6 completed rows left as they are: nothing kept for them),
    # and run again (nothing left to put back). The rows, read back: 11
    # analysed, 6 overview files.
    set(_cli_rs "${CMAKE_BINARY_DIR}/test-fixture-copies/cli_restore_analysis")
    seabass_cli_test(cli_restore_analysis_copy EXIT 0
        COPY_FROM ${_cli_t73} COPY_TO ${_cli_rs}
        ARGS copy-beatgrids --auto --waveforms --overwrite-player-waveforms --rekordbox ${_cli_rs}/PIONEER --engine "${_cli_rs}/Engine Library"
        EXPECT "Engine's own analysis kept: +5\\n")
    seabass_cli_test(cli_restore_analysis_dry_run EXIT 0 UNCHANGED_TREE ${_cli_rs}
        ARGS copy-beatgrids --restore-engine-analysis --dry-run --rekordbox ${_cli_rs}/PIONEER
             --engine "${_cli_rs}/Engine Library"
        EXPECT "\\ncopy-beatgrids restore-engine-analysis preview\\n  would be restored: +5\\n  nothing kept: +6\\n  total: +11\\n"
               "--dry-run: no changes made."
        FORBID "backed up")
    seabass_cli_test(cli_restore_analysis_run EXIT 0
        ARGS copy-beatgrids --restore-engine-analysis --auto --rekordbox ${_cli_rs}/PIONEER
             --engine "${_cli_rs}/Engine Library"
        EXPECT "backed up Engine to [^\\n]*.Seabass.backups.[0-9T]+-copy-beatgrids(-[0-9]+)?\\n"
               "\\ncopy-beatgrids restore-engine-analysis summary\\n  restored: +5\\n  nothing kept: +6\\n  total: +11\\n"
        FORBID "failed")
    add_test(NAME cli_restore_analysis_rows COMMAND engine_analysis_rows "${_cli_rs}/Engine Library")
    seabass_cli_test(cli_restore_analysis_again EXIT 0 UNCHANGED_TREE ${_cli_rs}
        ARGS copy-beatgrids --restore-engine-analysis --auto --rekordbox ${_cli_rs}/PIONEER
             --engine "${_cli_rs}/Engine Library"
        EXPECT "  would be restored: +0\\n  nothing kept: +11\\n" "nothing would be changed: no changes made."
        FORBID "backed up")
    set_tests_properties(cli_restore_analysis_copy PROPERTIES FIXTURES_REQUIRED cli_t73_stick
        FIXTURES_SETUP cli_restore_analysis_copied)
    set_tests_properties(cli_restore_analysis_dry_run PROPERTIES FIXTURES_REQUIRED cli_restore_analysis_copied
        FIXTURES_SETUP cli_restore_analysis_checked)
    set_tests_properties(cli_restore_analysis_run PROPERTIES FIXTURES_REQUIRED "cli_restore_analysis_copied;cli_restore_analysis_checked"
        FIXTURES_SETUP cli_restore_analysis_restored)
    set_tests_properties(cli_restore_analysis_rows PROPERTIES FIXTURES_REQUIRED cli_restore_analysis_restored
        PASS_REGULAR_EXPRESSION "^rows: 11\nanalysed: 11\n.*overview files: 6\n")
    set_tests_properties(cli_restore_analysis_again PROPERTIES FIXTURES_REQUIRED cli_restore_analysis_restored
        DEPENDS cli_restore_analysis_rows)

    # --let-player-analyse with --playlist and --track, on the fixture as the
    # players left it: T73 New's three rows (all analysed) marked; a --track
    # dry run names one and changes nothing.
    set(_cli_lp "${CMAKE_BINARY_DIR}/test-fixture-copies/cli_let_player_analyse")
    seabass_cli_test(cli_let_player_analyse_track EXIT 0
        COPY_FROM ${_cli_t73} COPY_TO ${_cli_lp} UNCHANGED_TREE ${_cli_lp}
        ARGS copy-beatgrids --let-player-analyse --dry-run --track N1 --rekordbox ${_cli_lp}/PIONEER
             --engine "${_cli_lp}/Engine Library"
        EXPECT "\\ncopy-beatgrids let-player-analyse preview\\n  would be marked for analysis: +1\\n  total: +1\\n"
               "--dry-run: no changes made.")
    seabass_cli_test(cli_let_player_analyse_run EXIT 0
        ARGS copy-beatgrids --let-player-analyse --auto --playlist "T73 New" --rekordbox ${_cli_lp}/PIONEER
             --engine "${_cli_lp}/Engine Library"
        EXPECT "\\ncopy-beatgrids let-player-analyse summary\\n  marked for analysis: +3\\n  total: +3\\n"
        FORBID "failed")
    add_test(NAME cli_let_player_analyse_rows COMMAND engine_analysis_rows "${_cli_lp}/Engine Library")
    set_tests_properties(cli_let_player_analyse_track PROPERTIES FIXTURES_REQUIRED cli_t73_stick
        FIXTURES_SETUP cli_let_player_analyse_checked)
    set_tests_properties(cli_let_player_analyse_run PROPERTIES FIXTURES_REQUIRED cli_let_player_analyse_checked
        FIXTURES_SETUP cli_let_player_analyse_marked)
    set_tests_properties(cli_let_player_analyse_rows PROPERTIES FIXTURES_REQUIRED cli_let_player_analyse_marked
        PASS_REGULAR_EXPRESSION "^rows: 11\nanalysed: 2\n")

    seabass_cli_test(cli_copy_analysis_no_playlist EXIT 1
        COPY_FROM ${_cli_t73} COPY_TO "${CMAKE_BINARY_DIR}/test-fixture-copies/cli_copy_analysis_no_playlist"
        UNCHANGED_TREE "${CMAKE_BINARY_DIR}/test-fixture-copies/cli_copy_analysis_no_playlist"
        ARGS copy-beatgrids --waveforms --playlist "No Such List"
             --rekordbox "${CMAKE_BINARY_DIR}/test-fixture-copies/cli_copy_analysis_no_playlist/PIONEER"
             --engine "${CMAKE_BINARY_DIR}/test-fixture-copies/cli_copy_analysis_no_playlist/Engine Library"
        EXPECT "no rekordbox playlist named \"No Such List\" holds a track")
    set_tests_properties(cli_copy_analysis_no_playlist PROPERTIES FIXTURES_REQUIRED cli_t73_stick)
endif()
seabass_cli_test(cli_copy_analysis_with_fill EXIT 1 ARGS copy-beatgrids --waveforms --unanalysed fill
    EXPECT "--waveforms completes the tracks the player has not analysed itself")
seabass_cli_test(cli_restore_and_let_player EXIT 1 ARGS copy-beatgrids --restore-engine-analysis --let-player-analyse
    EXPECT "two different ways back: one at a time")
seabass_cli_test(cli_restore_with_waveforms EXIT 1 ARGS copy-beatgrids --restore-engine-analysis --waveforms
    EXPECT "copy nothing: they do not go with --waveforms")
seabass_cli_test(cli_copy_analysis_options_alone EXIT 1 ARGS copy-beatgrids --zero-loudness
    EXPECT "--no-overview-file and --zero-loudness only go with --waveforms")
seabass_cli_test(cli_copy_analysis_overwrite_alone EXIT 1 ARGS copy-beatgrids --overwrite-player-waveforms
    EXPECT "--overwrite-player-waveforms only goes with --waveforms")

# A stick pulled mid-save leaves a hot SQLite journal; this makes one and
# rolls it back (#48).
add_executable(sqlite_pending_journal_test tests/sqlite_pending_journal_test.cpp
    src/infrastructure/paths/absence_check.cpp)
target_include_directories(sqlite_pending_journal_test PRIVATE src)
target_link_libraries(sqlite_pending_journal_test PRIVATE SQLite::SQLite3)
add_test(NAME sqlite_pending_journal_test COMMAND sqlite_pending_journal_test)
# The test makes 10,932 fdatasync calls (strace, 2026-11-14), so it takes
# as long as the disk it runs on takes to sync: 7 s on an NVMe disk, 21 s
# on the Ubuntu CI job, and 99 to 191 s on KDE's openSUSE job, which runs
# twelve tests at once. That job gives a test 300 s (per-test-timeout in
# .kde-ci.yml) and one run in four went past it (pipeline 1420674). A
# limit of its own, which ctest's --timeout does not override, so that a
# slow disk is a slow test and not a failed one.
set_tests_properties(sqlite_pending_journal_test PROPERTIES TIMEOUT 900)

# Forks a child process on POSIX to prove the pid-liveness staleness rule
# against a real second process, not just an injected fake.
add_executable(library_edit_lock_store_test
    src/infrastructure/local/file_library_edit_lock_store.cpp
    src/infrastructure/system/process_liveness.cpp
    tests/library_edit_lock_store_test.cpp
)
target_link_libraries(library_edit_lock_store_test PRIVATE seabass_core_testing)
target_include_directories(library_edit_lock_store_test PRIVATE src)
add_test(NAME library_edit_lock_store_test COMMAND library_edit_lock_store_test)

# The edit-session save loop and its per-format write target live in
# src/gui/edit but are plain Qt Core code (QString, no widgets), so they
# are testable headless.
# Linked against seabass_edit rather than a list of its sources: the save
# loop now stages a change of its own (the Engine import counter, #42),
# and a hand-kept list is one more place to forget a file.
if(TARGET seabass_edit)
    add_executable(edit_session_save_loop_test tests/edit_session_save_loop_test.cpp tests/engine_information_fixture.cpp)
    target_include_directories(edit_session_save_loop_test PRIVATE src)
    # Case 20 (#161) copies the analysis-file fixture by its source path.
    target_compile_definitions(edit_session_save_loop_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    # engine_information_fixture.cpp #includes <sqlite3.h> directly, which
    # needs the PUBLIC SQLite::SQLite3 alias on Windows -- see
    # make_engine_library's comment above for why seabass_edit alone
    # isn't enough there (same shape as library_backup_roundtrip_test).
    target_link_libraries(edit_session_save_loop_test PRIVATE seabass_edit SQLite::SQLite3)
    add_test(NAME edit_session_save_loop_test COMMAND edit_session_save_loop_test)

    add_executable(save_activity_test tests/save_activity_test.cpp)
    target_include_directories(save_activity_test PRIVATE src)
    target_link_libraries(save_activity_test PRIVATE seabass_edit)
    add_test(NAME save_activity_test COMMAND save_activity_test)

    add_executable(pulled_save_sweep_test tests/pulled_save_sweep_test.cpp)
    target_include_directories(pulled_save_sweep_test PRIVATE src)
    target_link_libraries(pulled_save_sweep_test PRIVATE seabass_edit)
    add_test(NAME pulled_save_sweep_test COMMAND pulled_save_sweep_test)

    add_executable(pulled_save_sweep_rekordbox_test tests/pulled_save_sweep_rekordbox_test.cpp)
    target_include_directories(pulled_save_sweep_rekordbox_test PRIVATE src)
    target_compile_definitions(pulled_save_sweep_rekordbox_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    target_link_libraries(pulled_save_sweep_rekordbox_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(pulled_save_sweep_rekordbox_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME pulled_save_sweep_rekordbox_test COMMAND pulled_save_sweep_rekordbox_test)
    # 257 s of CI's 300 on a slow runner (2026-12-28).
    set_tests_properties(pulled_save_sweep_rekordbox_test PROPERTIES TIMEOUT 1200)

    add_executable(pulled_undo_sweep_test tests/pulled_undo_sweep_test.cpp)
    target_include_directories(pulled_undo_sweep_test PRIVATE src tests)
    target_link_libraries(pulled_undo_sweep_test PRIVATE seabass_edit)
    add_test(NAME pulled_undo_sweep_test COMMAND pulled_undo_sweep_test)

    # The GUI sources several tests below need, compiled once each rather
    # than once per test. The GUI is one executable target, not a library,
    # so a test lists the GUI sources it needs; before these existed,
    # stick_events.cpp was compiled 15 times over, media_controller.cpp and
    # library_access.cpp 9 times each, the edit session's four sources 4 to
    # 6 times, each with its own moc run.
    #
    # Three libraries rather than one, because of moc: AUTOMOC puts every
    # moc'd class of a target into one object (mocs_compilation.cpp), so a
    # test that needs StickEvents' meta-object pulls in MediaController's
    # too, and with it every symbol MediaController's slots call. One
    # library would make async_request_test link the whole media stack,
    # and the core-only tests link seabass_edit. Each library here holds
    # one layer and links the one beneath it:
    #
    #   seabass_gui_stick_events_testing   StickEvents; Qt Core and seabass_core (PrefetchRegistry)
    #   seabass_gui_media_testing          MediaController, LibraryAccess
    #   seabass_gui_edit_session_testing   the edit session, its registry,
    #                                      the write guard, the direct-write
    #                                      hold; needs seabass_edit
    #
    # seabass_gui_media_testing does NOT link a catalog cache, on purpose:
    # the tests that link seabass_edit get the cache from it, built with
    # TagLib as they always had it, and the core-only ones link
    # seabass_catalog_cache_testing, built without, as they always had it.
    # Linking one here would hand every test the same one, and a test whose
    # Cues stage silently changed probe is a test that changed.
    #
    # assert() live, as in seabass_core_testing: these were compiled with
    # -UNDEBUG inside each test, and a Release CI build must keep that.
    # No defines beyond what the tests had: the stick-events and media
    # sources read none of SEABASS_HAVE_*, and the edit session gets
    # seabass_edit's, which every test that compiled it linked.
    add_library(seabass_gui_stick_events_testing STATIC src/gui/stick_events.cpp)
    target_include_directories(seabass_gui_stick_events_testing PUBLIC src)
    target_link_libraries(seabass_gui_stick_events_testing PUBLIC seabass_core Qt6::Core)
    target_compile_options(seabass_gui_stick_events_testing PRIVATE ${SEABASS_TESTING_LIBRARY_OPTIONS})

    add_library(seabass_gui_media_testing STATIC
        src/gui/media_controller.cpp
        src/gui/library_access.cpp
    )
    target_include_directories(seabass_gui_media_testing PUBLIC src)
    target_link_libraries(seabass_gui_media_testing PUBLIC
        seabass_gui_stick_events_testing seabass_core Qt6::Core Qt6::Concurrent Qt6::Qml)
    target_compile_options(seabass_gui_media_testing PRIVATE ${SEABASS_TESTING_LIBRARY_OPTIONS})

    # qt_progress_reporter.hpp is listed for its moc, which
    # library_edit_session.cpp needs; a test linking this must not list it
    # as well, or the two meta-objects collide at link time.
    add_library(seabass_gui_edit_session_testing STATIC
        src/gui/edit/edit_session_registry.cpp
        src/gui/edit/open_page_rows.cpp
        src/gui/edit/library_edit_session.cpp
        src/gui/edit/direct_write_hold.cpp
        src/gui/edit/stick_return_watch.cpp
        src/gui/edit/pulled_task_rerun.cpp
        src/gui/write_guard.cpp
        src/gui/qt_progress_reporter.hpp
    )
    target_include_directories(seabass_gui_edit_session_testing PUBLIC src)
    target_link_libraries(seabass_gui_edit_session_testing PUBLIC
        seabass_gui_media_testing seabass_edit Qt6::Core Qt6::Concurrent Qt6::Qml)
    target_compile_options(seabass_gui_edit_session_testing PRIVATE ${SEABASS_TESTING_LIBRARY_OPTIONS})

    # Needs Qt6::Gui, not just Core: the font database is a GUI thing, and
    # so is the offscreen platform plugin this runs under deliberately.
    add_executable(interface_font_test
        src/gui/interface_font.cpp
        tests/interface_font_test.cpp
    )
    target_include_directories(interface_font_test PRIVATE src)
    target_link_libraries(interface_font_test PRIVATE Qt6::Core Qt6::Gui Qt6::Test)
    add_test(NAME interface_font_test COMMAND interface_font_test)
    # MSVC only, and the same reason seabass_qml_tests needs it: the
    # offscreen platform's font backend has to be pointed at real font
    # files on Windows, and without it QFontDatabase::families() comes
    # back EMPTY -- "Cannot find font directory .../lib/fonts". A font
    # database with nothing in it is not a thing this test can say
    # anything about, and it is also the state in which the only font a
    # process has is the one this app registers itself, which is the bug
    # this test exists for.
    if(MSVC)
        set_tests_properties(interface_font_test PROPERTIES
            ENVIRONMENT "QT_QPA_FONTDIR=$ENV{SystemRoot}/Fonts")
    endif()

    # Which controls style and platform theme a Linux desktop gets, and the
    # font sizes: pure choices, so checked on every platform.
    add_executable(linux_desktop_test
        src/gui/linux_desktop.cpp
        tests/linux_desktop_test.cpp
    )
    target_include_directories(linux_desktop_test PRIVATE src)
    target_link_libraries(linux_desktop_test PRIVATE Qt6::Core)
    if(TARGET Qt6::DBus)
        target_link_libraries(linux_desktop_test PRIVATE Qt6::DBus)
    endif()
    add_test(NAME linux_desktop_test COMMAND linux_desktop_test)

    # The Windows controls' colour scheme: the choice is pure and checked
    # on every platform; the styleHints() call only exists on Windows.
    add_executable(style_color_scheme_test
        src/gui/style_color_scheme.cpp
        tests/style_color_scheme_test.cpp
    )
    target_include_directories(style_color_scheme_test PRIVATE src)
    target_link_libraries(style_color_scheme_test PRIVATE Qt6::Core Qt6::Gui)
    add_test(NAME style_color_scheme_test COMMAND style_color_scheme_test)

    # The useSystemTheme the app starts with: main() and the settings
    # controller read it through one rule, which keeps a value stored
    # while the choice was offered off the screen.
    add_executable(startup_theme_test tests/startup_theme_test.cpp)
    target_include_directories(startup_theme_test PRIVATE src)
    target_link_libraries(startup_theme_test PRIVATE Qt6::Core)
    add_test(NAME startup_theme_test COMMAND startup_theme_test)

    # Under SEABASS_HOME the settings land in an INI file there, on every
    # platform: the native stores read no environment variable (#201).
    add_executable(seabass_settings_home_test tests/seabass_settings_home_test.cpp)
    target_include_directories(seabass_settings_home_test PRIVATE src tests)
    target_link_libraries(seabass_settings_home_test PRIVATE Qt6::Core)
    add_test(NAME seabass_settings_home_test COMMAND seabass_settings_home_test)

    add_executable(update_decision_test
        src/gui/update_decision.cpp
        tests/update_decision_test.cpp
    )
    target_include_directories(update_decision_test PRIVATE src)
    target_link_libraries(update_decision_test PRIVATE Qt6::Core Qt6::Test)
    add_test(NAME update_decision_test COMMAND update_decision_test)

    add_executable(unsupported_schema_test tests/unsupported_schema_test.cpp src/infrastructure/paths/absence_check.cpp)
    target_include_directories(unsupported_schema_test PRIVATE src)
    target_link_libraries(unsupported_schema_test PRIVATE Qt6::Core Qt6::Test DjInterop)
    add_test(NAME unsupported_schema_test COMMAND unsupported_schema_test)

    # The checker around that decision: a releases.json fetched through
    # file:// by its own QNetworkAccessManager, so reply, parse, decision
    # and message all run as they do against the website, with no network.
    add_executable(update_checker_test
        src/gui/update_decision.cpp
        src/gui/update_checker.cpp
        tests/update_checker_test.cpp
    )
    target_include_directories(update_checker_test PRIVATE src "${CMAKE_BINARY_DIR}/generated")
    target_link_libraries(update_checker_test PRIVATE Qt6::Core Qt6::Network Qt6::Qml)
    add_test(NAME update_checker_test COMMAND update_checker_test)

    # The cover cache (#76): hits, changed covers, eviction, two processes,
    # a damaged file. Qt6::Gui for QImage; seabass_core for SQLite and the
    # paths.
    add_executable(cover_cache_test
        src/gui/cover_cache.cpp
        tests/cover_cache_test.cpp
    )
    target_include_directories(cover_cache_test PRIVATE src tests)
    target_link_libraries(cover_cache_test PRIVATE seabass_core Qt6::Core Qt6::Gui)
    if(TARGET seabass_taglib)
        target_link_libraries(cover_cache_test PRIVATE seabass_taglib)
    endif()
    add_test(NAME cover_cache_test COMMAND cover_cache_test)
    # The Extra large row's waveform strip: drawn once, kept in its own
    # cache file, a cancelled request drawn never.
    add_executable(row_waveform_provider_test
        src/gui/cover_cache.cpp
        src/gui/row_waveform_image_provider.cpp
        src/gui/track_analysis_cache.cpp
        tests/row_waveform_provider_test.cpp
    )
    target_include_directories(row_waveform_provider_test PRIVATE src tests)
    target_link_libraries(row_waveform_provider_test PRIVATE seabass_core SQLite::SQLite3 Qt6::Core Qt6::Gui Qt6::Quick)
    target_compile_definitions(row_waveform_provider_test PRIVATE SEABASS_FIXTURES_DIR="${CMAKE_SOURCE_DIR}/tests/fixtures")
    add_test(NAME row_waveform_provider_test COMMAND row_waveform_provider_test)
    # A rekordbox row's analysis kept on the computer (TrackAnalysisCache):
    # read once, kept across runs, read again when its files change.
    add_executable(track_analysis_cache_test
        src/gui/track_analysis_cache.cpp
        tests/track_analysis_cache_test.cpp
    )
    target_include_directories(track_analysis_cache_test PRIVATE src tests)
    target_link_libraries(track_analysis_cache_test PRIVATE seabass_core seabass_core_testing Qt6::Core)
    add_test(NAME track_analysis_cache_test COMMAND track_analysis_cache_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/testshark_t73/stick/PIONEER)
    # A playlist's thumbnail: composed from the covers through the cache,
    # kept, read back, trimmed with the rest.
    add_executable(playlist_thumbnail_test
        src/gui/cover_cache.cpp
        src/gui/playlist_thumbnail_provider.cpp
        tests/playlist_thumbnail_test.cpp
    )
    target_include_directories(playlist_thumbnail_test PRIVATE src)
    target_link_libraries(playlist_thumbnail_test PRIVATE seabass_core Qt6::Core Qt6::Gui Qt6::Quick)
    add_test(NAME playlist_thumbnail_test COMMAND playlist_thumbnail_test)
    # Browse's Artists and Albums, made of the tracks' tags: which tracks are
    # one artist or one album, their order, the filter, and 30,000 tracks.
    add_executable(track_views_test
        src/gui/track_views.cpp
        tests/track_views_test.cpp
    )
    target_include_directories(track_views_test PRIVATE src)
    target_link_libraries(track_views_test PRIVATE seabass_core Qt6::Core)
    add_test(NAME track_views_test COMMAND track_views_test)
    # And "My Tags" of real exports, read by both of rekordbox's readers.
    add_executable(my_tag_views_test
        src/gui/track_views.cpp
        tests/my_tag_views_test.cpp
    )
    target_include_directories(my_tag_views_test PRIVATE src tests)
    target_link_libraries(my_tag_views_test PRIVATE seabass_core Qt6::Core)
    add_test(NAME my_tag_views_test COMMAND my_tag_views_test ${CMAKE_SOURCE_DIR}/tests/fixtures/mytags)
    # And what it buys, against a real stick's covers, read-only: reads,
    # decoding, and the cache's next run and memory, timed apart.
    add_executable(cover_cache_timing src/gui/cover_cache.cpp tools/cover_cache_timing.cpp)
    target_include_directories(cover_cache_timing PRIVATE src)
    target_link_libraries(cover_cache_timing PRIVATE seabass_core Qt6::Core Qt6::Gui)

    # The stick list's order and its update semantics: a row the user is
    # looking at must not move because its own state changed, and an
    # arriving stick must be an insert the view can animate rather than a
    # reset it can only redraw.
    add_executable(stick_list_order_test tests/stick_list_order_test.cpp)
    target_include_directories(stick_list_order_test PRIVATE src)
    target_link_libraries(stick_list_order_test PRIVATE seabass_gui_media_testing seabass_catalog_cache_testing seabass_core Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Test)
    add_test(NAME stick_list_order_test COMMAND stick_list_order_test)

    add_executable(slow_write_badge_test tests/slow_write_badge_test.cpp)
    target_include_directories(slow_write_badge_test PRIVATE src)
    target_link_libraries(slow_write_badge_test PRIVATE seabass_gui_media_testing seabass_catalog_cache_testing seabass_core Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Test)
    add_test(NAME slow_write_badge_test COMMAND slow_write_badge_test)

    add_executable(qt_workarounds_test
        src/gui/qt_workarounds.cpp
        tests/qt_workarounds_test.cpp
    )
    target_include_directories(qt_workarounds_test PRIVATE src)
    target_link_libraries(qt_workarounds_test PRIVATE Qt6::Core)
    add_test(NAME qt_workarounds_test COMMAND qt_workarounds_test)

    # The registry every edit page and direct writer goes through: sessions
    # asked for twice, closed last, saving, and pulled; the direct-write
    # hold; another instance's lock. MediaController is linked for its
    # stickRemoved/stickReturned signals, never for a real stick.
    add_executable(edit_session_registry_test tests/edit_session_registry_test.cpp)
    target_include_directories(edit_session_registry_test PRIVATE src)
    target_compile_definitions(edit_session_registry_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(edit_session_registry_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Test)
    add_test(NAME edit_session_registry_test COMMAND edit_session_registry_test)
    set_tests_properties(edit_session_registry_test PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    # A save stops the background prefetches on its stick and replaces no
    # file one of them still has open; one asked for meanwhile starts once
    # the save is over (#229). Waiting, Cancel and a pulled stick too.
    # The registry on its own: quitting, Cancel, an owner gone, a stick
    # gone and back while a task waits.
    add_executable(prefetch_registry_test tests/prefetch_registry_test.cpp)
    target_include_directories(prefetch_registry_test PRIVATE src)
    target_link_libraries(prefetch_registry_test PRIVATE seabass_core_testing Threads::Threads)
    add_test(NAME prefetch_registry_test COMMAND prefetch_registry_test)
    add_executable(prefetch_yield_test tests/prefetch_yield_test.cpp)
    target_include_directories(prefetch_yield_test PRIVATE src tests)
    target_link_libraries(prefetch_yield_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Test)
    add_test(NAME prefetch_yield_test COMMAND prefetch_yield_test ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(prefetch_yield_test PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1" TIMEOUT 1200)

    # #232: a pulled stick's task waits for that very stick, then checks it.
    add_executable(stick_return_watch_test tests/stick_return_watch_test.cpp)
    target_include_directories(stick_return_watch_test PRIVATE src tests)
    target_link_libraries(stick_return_watch_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Test)
    add_test(NAME stick_return_watch_test COMMAND stick_return_watch_test)
    set_tests_properties(stick_return_watch_test PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1" TIMEOUT 1200)

    # A save waits for another program that has a library file open (#271).
    add_executable(open_file_wait_test tests/open_file_wait_test.cpp)
    target_include_directories(open_file_wait_test PRIVATE src tests)
    target_link_libraries(open_file_wait_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Test)
    add_test(NAME open_file_wait_test COMMAND open_file_wait_test)
    set_tests_properties(open_file_wait_test PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1" TIMEOUT 1200)

    # The registry instance() makes, holding a lock as the process exits:
    # it goes with the statics, after StickReadSnapshots, and must not lock
    # that destroyed mutex on the way (#188: "mutex lock failed", libc++).
    add_executable(pulled_write_test tests/pulled_write_test.cpp)
    target_include_directories(pulled_write_test PRIVATE src tests)
    target_link_libraries(pulled_write_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent Qt6::Qml)
    add_test(NAME pulled_write_test COMMAND pulled_write_test)
    set_tests_properties(pulled_write_test PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")
    add_executable(edit_session_registry_exit_test tests/edit_session_registry_exit_test.cpp)
    target_include_directories(edit_session_registry_exit_test PRIVATE src tests)
    target_link_libraries(edit_session_registry_exit_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent Qt6::Qml)
    add_test(NAME edit_session_registry_exit_test COMMAND edit_session_registry_exit_test)
    set_tests_properties(edit_session_registry_exit_test PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    # The guard's refusal from a process scan the test names itself, since
    # the non-live binaries scan for nothing (tests/nothing_else_running.hpp).
    add_executable(write_guard_test
        src/gui/write_guard.cpp
        src/infrastructure/system/rekordbox_process_detector.cpp
        tests/write_guard_test.cpp
    )
    target_include_directories(write_guard_test PRIVATE src)
    target_link_libraries(write_guard_test PRIVATE Qt6::Core)
    add_test(NAME write_guard_test COMMAND write_guard_test)

    # Browse's staged playlist edits kept on this machine across a crash:
    # the snapshot's round trip, its removal when nothing is staged, and a
    # track's path re-rooted on another mount point.
    add_executable(staged_edits_store_test tests/staged_edits_store_test.cpp)
    target_include_directories(staged_edits_store_test PRIVATE src)
    target_link_libraries(staged_edits_store_test PRIVATE seabass_edit Qt6::Core)
    add_test(NAME staged_edits_store_test COMMAND staged_edits_store_test)

    # The record of restores that did not end complete (#232).
    add_executable(unfinished_restores_test tests/unfinished_restores_test.cpp)
    target_include_directories(unfinished_restores_test PRIVATE src)
    target_link_libraries(unfinished_restores_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core)
    add_test(NAME unfinished_restores_test COMMAND unfinished_restores_test)

    # The sticks that did not take everything written to them (#532).
    add_executable(failed_flushes_test tests/failed_flushes_test.cpp)
    target_include_directories(failed_flushes_test PRIVATE src)
    target_link_libraries(failed_flushes_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core)
    add_test(NAME failed_flushes_test COMMAND failed_flushes_test)

    # The backup advisor's forget() against a step queued, running, or
    # waiting on the cue pass, through its fingerprint reader seam.
    add_executable(backup_advisor_controller_test
        src/gui/backup_advisor_controller.cpp
        src/gui/library_fingerprint_reader.cpp
        tests/backup_advisor_controller_test.cpp
    )
    target_include_directories(backup_advisor_controller_test PRIVATE src tests)
    target_link_libraries(backup_advisor_controller_test PRIVATE seabass_gui_stick_events_testing
        seabass_catalog_cache_testing seabass_core Qt6::Core Qt6::Concurrent Qt6::Qml)
    add_test(NAME backup_advisor_controller_test COMMAND backup_advisor_controller_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)

    # Clean Up Recordings through its controller: summary, listing, and a
    # real delete run on the worker, against a planted stick.
    add_executable(recordings_controller_test
        src/gui/recordings_controller.cpp
        src/gui/recordings_changes.cpp
        src/gui/keep_recording_controller.cpp
        src/gui/sleep_inhibitor.cpp
        tests/recordings_controller_test.cpp
    )
    target_include_directories(recordings_controller_test PRIVATE src tests)
    target_link_libraries(recordings_controller_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Test)
    # The keep controller it is wired to builds with the encoder when the
    # app does; the test hands it parts of its own either way.
    if(TARGET seabass_recording_qt)
        target_link_libraries(recordings_controller_test PRIVATE seabass_recording_qt)
    endif()
    add_test(NAME recordings_controller_test COMMAND recordings_controller_test)
    set_tests_properties(recordings_controller_test PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    # Stick Performance's two write tests through their controller, on a
    # scratch folder as the stick: the stick held while one runs, and each
    # refusal (#231).
    add_executable(stick_performance_controller_test
        src/gui/stick_performance_controller.cpp
        src/gui/sleep_inhibitor.cpp
        tests/stick_performance_controller_test.cpp
    )
    target_include_directories(stick_performance_controller_test PRIVATE src tests)
    target_link_libraries(stick_performance_controller_test PRIVATE seabass_gui_edit_session_testing seabass_edit
        storageprobe Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Test)
    add_test(NAME stick_performance_controller_test COMMAND stick_performance_controller_test)
    set_tests_properties(stick_performance_controller_test PROPERTIES
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1" TIMEOUT 1200)

    # Create Engine Library through its controller: a different stick put in
    # at the page's place before Create is refused, nothing written (#383).
    add_executable(engine_library_creator_controller_test
        src/gui/engine_library_creator_controller.cpp
        src/gui/engine_library_creation_task.cpp
        src/gui/sleep_inhibitor.cpp
        tests/engine_library_creator_controller_test.cpp
    )
    target_include_directories(engine_library_creator_controller_test PRIVATE src tests)
    target_link_libraries(engine_library_creator_controller_test PRIVATE seabass_gui_edit_session_testing seabass_edit
        Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Test)
    add_test(NAME engine_library_creator_controller_test COMMAND engine_library_creator_controller_test)
    set_tests_properties(engine_library_creator_controller_test PROPERTIES
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1" TIMEOUT 1200)

    # Create Libraries through its controller (#367).
    add_executable(libraries_creator_controller_test
        src/gui/libraries_creator_controller.cpp
        src/gui/sleep_inhibitor.cpp
        tests/libraries_creator_controller_test.cpp
    )
    target_include_directories(libraries_creator_controller_test PRIVATE src tests)
    target_link_libraries(libraries_creator_controller_test PRIVATE seabass_gui_edit_session_testing seabass_edit
        Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Test)
    add_test(NAME libraries_creator_controller_test COMMAND libraries_creator_controller_test)
    set_tests_properties(libraries_creator_controller_test PROPERTIES
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1" TIMEOUT 1200)

    # Free Up Space's old backups through CleanupController: the
    # staleBackups listing, pruneStaleBackups() on the worker, its cancel
    # and a record that will not delete, against a stick in scratch.
    add_executable(cleanup_prune_stale_backups_test
        src/gui/cleanup_controller.cpp
        src/gui/edit/changes/free_up_space_changes.cpp
        src/gui/stick_catalogs.cpp
        tests/cleanup_prune_stale_backups_test.cpp
    )
    target_include_directories(cleanup_prune_stale_backups_test PRIVATE src tests)
    target_link_libraries(cleanup_prune_stale_backups_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Test)
    add_test(NAME cleanup_prune_stale_backups_test COMMAND cleanup_prune_stale_backups_test)

    # Free Up Space's orphaned files through the real edit session (#388):
    # deleted at Save, the list updated, a file in use again left alone and
    # reported, Undo putting the list back, a cancel between two files and
    # a stick swapped before Save, against a fixture copy in scratch.
    add_executable(free_up_space_save_test
        src/gui/edit/changes/free_up_space_changes.cpp
        src/gui/stick_catalogs.cpp
        tests/free_up_space_save_test.cpp
    )
    target_include_directories(free_up_space_save_test PRIVATE src tests)
    target_compile_definitions(free_up_space_save_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(free_up_space_save_test PRIVATE seabass_gui_edit_session_testing seabass_edit
        Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Test)
    add_test(NAME free_up_space_save_test COMMAND free_up_space_save_test)
    set_tests_properties(free_up_space_save_test PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1" TIMEOUT 1200)
    # The rig's W8 on a folder: Clean Up through both catalog formats, then
    # the orphaned files deleted at Save, and nothing else gone.
    add_executable(clean_up_then_delete_test
        src/gui/cleanup_controller.cpp
        src/gui/edit/changes/free_up_space_changes.cpp
        src/gui/stick_catalogs.cpp
        tests/clean_up_then_delete_test.cpp
    )
    target_include_directories(clean_up_then_delete_test PRIVATE src tests)
    target_compile_definitions(clean_up_then_delete_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(clean_up_then_delete_test PRIVATE seabass_gui_edit_session_testing seabass_edit
        SQLite::SQLite3 Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Test)
    add_test(NAME clean_up_then_delete_test COMMAND clean_up_then_delete_test)
    set_tests_properties(clean_up_then_delete_test PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1" TIMEOUT 1200)
    # The replug finds the interrupted save (#48): the real session adopts the note's records and Undo works.
    add_executable(adopt_interrupted_save_test src/gui/unfinished_save_check.cpp tests/adopt_interrupted_save_test.cpp)
    target_include_directories(adopt_interrupted_save_test PRIVATE src tests)
    target_link_libraries(adopt_interrupted_save_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Test)
    add_test(NAME adopt_interrupted_save_test COMMAND adopt_interrupted_save_test)
    set_tests_properties(adopt_interrupted_save_test PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")
    # The look before a save carries on: not being able to look is a finding.
    add_executable(carry_on_check_test tests/carry_on_check_test.cpp)
    target_include_directories(carry_on_check_test PRIVATE src tests)
    target_compile_definitions(carry_on_check_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    target_link_libraries(carry_on_check_test PRIVATE seabass_edit SQLite::SQLite3)
    add_test(NAME carry_on_check_test COMMAND carry_on_check_test)
    set_tests_properties(carry_on_check_test PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")
    # A save cut off by a pulled stick, then Save again: the half-write is put back first (#232 S5).
    add_executable(carry_on_interrupted_save_test tests/carry_on_interrupted_save_test.cpp)
    target_include_directories(carry_on_interrupted_save_test PRIVATE src tests)
    target_link_libraries(carry_on_interrupted_save_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Test SQLite::SQLite3)
    # In two parts: one saves and undoes a large import, the other makes many small databases.
    foreach(part 1 2)
        add_test(NAME carry_on_interrupted_save_test_${part} COMMAND carry_on_interrupted_save_test ${part})
        set_tests_properties(carry_on_interrupted_save_test_${part} PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1" TIMEOUT 1200)
    endforeach()

    # Undo Last Save right after a save to Engine: m.db's own time is no other program's write (#491, #492).
    add_executable(engine_undo_after_save_test tests/engine_undo_after_save_test.cpp)
    target_include_directories(engine_undo_after_save_test PRIVATE src tests)
    target_link_libraries(engine_undo_after_save_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Test DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(engine_undo_after_save_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME engine_undo_after_save_test COMMAND engine_undo_after_save_test)
    set_tests_properties(engine_undo_after_save_test PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1" TIMEOUT 300)

    # #102: one hot cue pad set, moved or cleared in all three libraries of
    # a copy of the fixture, refused, rolled back, pulled and undone.
    add_executable(cue_pad_change_test tests/cue_pad_change_test.cpp)
    target_include_directories(cue_pad_change_test PRIVATE src tests)
    target_link_libraries(cue_pad_change_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Test ZLIB::ZLIB DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(cue_pad_change_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME cue_pad_change_test COMMAND cue_pad_change_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/one_stick_two_catalogs)
    set_tests_properties(cue_pad_change_test PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1" TIMEOUT 1200)
    set_tests_properties(cleanup_prune_stale_backups_test PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    # And two edits of one pad made into one, before any is saved.
    add_executable(cue_pad_merge_test tests/cue_pad_merge_test.cpp)
    target_include_directories(cue_pad_merge_test PRIVATE src tests)
    target_link_libraries(cue_pad_merge_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent Qt6::Qml ZLIB::ZLIB DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(cue_pad_merge_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME cue_pad_merge_test COMMAND cue_pad_merge_test)
    set_tests_properties(cue_pad_merge_test PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    # Full Stick Backup's Name field through its controller, against real
    # archives in scratch: a new name starts a new backup and moves none,
    # the old name goes back to the old one, another stick's is a collision.
    add_executable(stick_backup_name_test
        src/gui/clone_stick_controller.cpp
        src/gui/stick_backup_controller.cpp
        src/gui/backup_changelog_text.cpp
        src/gui/library_fingerprint_reader.cpp
        src/gui/sleep_inhibitor.cpp
        tests/stick_backup_name_test.cpp
    )
    target_include_directories(stick_backup_name_test PRIVATE src tests)
    target_link_libraries(stick_backup_name_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Gui)
    add_test(NAME stick_backup_name_test COMMAND stick_backup_name_test)
    set_tests_properties(stick_backup_name_test PROPERTIES
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

    # The same through both pages with a readable library: whose backup it is
    # when only label and size are known (#243).
    add_executable(stick_backup_same_library_test
        src/gui/clone_stick_controller.cpp
        src/gui/stick_backup_controller.cpp
        src/gui/backup_changelog_text.cpp
        src/gui/library_fingerprint_reader.cpp
        src/gui/sleep_inhibitor.cpp
        tests/stick_backup_same_library_test.cpp
    )
    target_include_directories(stick_backup_same_library_test PRIVATE src tests)
    target_link_libraries(stick_backup_same_library_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Gui)
    add_test(NAME stick_backup_same_library_test
        COMMAND stick_backup_same_library_test ${CMAKE_SOURCE_DIR}/tests/fixtures/one_stick_two_catalogs)
    set_tests_properties(stick_backup_same_library_test PROPERTIES
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

    # Full Stick Backup with the stick exchanged for one of the same name, or
    # pulled, while the page looks and as Back Up Now is pressed (#249).
    add_executable(stick_backup_swapped_test
        src/gui/clone_stick_controller.cpp
        src/gui/stick_backup_controller.cpp
        src/gui/restore_stick_backup_controller.cpp
        src/gui/backup_changelog_text.cpp
        src/gui/library_fingerprint_reader.cpp
        src/gui/sleep_inhibitor.cpp
        tests/stick_backup_swapped_test.cpp
    )
    target_include_directories(stick_backup_swapped_test PRIVATE src tests)
    target_link_libraries(stick_backup_swapped_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Gui)
    add_test(NAME stick_backup_swapped_test COMMAND stick_backup_swapped_test)
    set_tests_properties(stick_backup_swapped_test PROPERTIES
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

    # Full Stick Backup and Clone after an update that did not finish (#255).
    add_executable(stick_backup_interrupted_test
        src/gui/stick_backup_controller.cpp
        src/gui/backup_changelog_text.cpp
        src/gui/library_fingerprint_reader.cpp
        src/gui/sleep_inhibitor.cpp
        tests/stick_backup_interrupted_test.cpp
    )
    target_include_directories(stick_backup_interrupted_test PRIVATE src tests)
    target_link_libraries(stick_backup_interrupted_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Gui)
    add_test(NAME stick_backup_interrupted_test COMMAND stick_backup_interrupted_test)
    set_tests_properties(stick_backup_interrupted_test PROPERTIES
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

    # Full stick backups and restores outlive their page (#342): StickJobs
    # keeps a running controller, hands it to the page opened again, lets
    # go of an idle one, and refuses a second job with its sentence.
    add_executable(stick_jobs_test
        src/gui/stick_jobs.cpp
        src/gui/clone_stick_controller.cpp
        src/gui/stick_backup_controller.cpp
        src/gui/restore_stick_backup_controller.cpp
        src/gui/backup_changelog_text.cpp
        src/gui/library_fingerprint_reader.cpp
        src/gui/sleep_inhibitor.cpp
        src/gui/dj_software_guard_controller.cpp
        tests/stick_jobs_test.cpp
    )
    target_include_directories(stick_jobs_test PRIVATE src tests)
    target_link_libraries(stick_jobs_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Gui Qt6::Test)
    target_compile_definitions(stick_jobs_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    add_test(NAME stick_jobs_test COMMAND stick_jobs_test)
    set_tests_properties(stick_jobs_test PROPERTIES
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

    # A restore cut off by a pull of its stick offers Carry On once the very
    # stick is back (#232 S6b): advised past damage, refused read-only, on
    # another stick or after a stop, asked first when a player wrote.
    add_executable(restore_carry_on_test
        src/gui/clone_stick_controller.cpp
        src/gui/stick_backup_controller.cpp
        src/gui/restore_stick_backup_controller.cpp
        src/gui/backup_changelog_text.cpp
        src/gui/library_fingerprint_reader.cpp
        src/gui/sleep_inhibitor.cpp
        src/gui/dj_software_guard_controller.cpp
        tests/restore_carry_on_test.cpp
    )
    target_include_directories(restore_carry_on_test PRIVATE src tests)
    target_link_libraries(restore_carry_on_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Gui)
    add_test(NAME restore_carry_on_test COMMAND restore_carry_on_test)
    set_tests_properties(restore_carry_on_test PROPERTIES
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

    # What a Full Stick Backup run says when it finished with warnings (#403):
    # how many, and where the details are, instead of the plain done.
    add_executable(stick_backup_result_warnings_test
        src/gui/stick_backup_controller.cpp
        src/gui/backup_changelog_text.cpp
        src/gui/library_fingerprint_reader.cpp
        src/gui/sleep_inhibitor.cpp
        tests/stick_backup_result_warnings_test.cpp
    )
    target_include_directories(stick_backup_result_warnings_test PRIVATE src tests)
    target_compile_definitions(stick_backup_result_warnings_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    target_link_libraries(stick_backup_result_warnings_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Gui)
    add_test(NAME stick_backup_result_warnings_test COMMAND stick_backup_result_warnings_test)
    set_tests_properties(stick_backup_result_warnings_test PROPERTIES
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

    # Compare Playlists over the anonymized Engine fixture: the playlists
    # listed, the pair the page opens on, the counts and the folded rows.
    # Metadata Backup's Select All stays inside the picked playlist.
    add_executable(metadata_backup_select_all_test
        src/gui/metadata_backup_proposal_model.cpp
        tests/metadata_backup_select_all_test.cpp
    )
    target_include_directories(metadata_backup_select_all_test PRIVATE src tests)
    target_link_libraries(metadata_backup_select_all_test PRIVATE seabass_edit Qt6::Core Qt6::Gui Qt6::Qml)
    add_test(NAME metadata_backup_select_all_test COMMAND metadata_backup_select_all_test)
    set_tests_properties(metadata_backup_select_all_test PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

    # What a sync's summary says of the analysis it copied: one bucket per
    # track, the refusals in words.
    add_executable(analysis_summary_note_test tests/analysis_summary_note_test.cpp)
    target_include_directories(analysis_summary_note_test PRIVATE src tests)
    target_link_libraries(analysis_summary_note_test PRIVATE seabass_edit Qt6::Core)
    add_test(NAME analysis_summary_note_test COMMAND analysis_summary_note_test)

    # Analyse again's save compares each library's plan for a track's cues
    # with the review's: near the track's start, where the hold at 0 meets
    # rekordbox's whole ms and Engine's samples differently.
    add_executable(reanalyse_cue_comparison_test tests/reanalyse_cue_comparison_test.cpp)
    target_include_directories(reanalyse_cue_comparison_test PRIVATE src tests)
    target_link_libraries(reanalyse_cue_comparison_test PRIVATE seabass_edit Qt6::Core)
    add_test(NAME reanalyse_cue_comparison_test COMMAND reanalyse_cue_comparison_test)

    # Metadata Backup plays a stored row from a stick that has its file:
    # the stick it came from first, then any other.
    add_executable(stored_track_file_test tests/stored_track_file_test.cpp)
    target_include_directories(stored_track_file_test PRIVATE src tests)
    target_link_libraries(stored_track_file_test PRIVATE seabass_edit Qt6::Core Qt6::Test)
    add_test(NAME stored_track_file_test COMMAND stored_track_file_test)

    # What the track's details and its rows' patch say of damaged audio,
    # read from the stick's analysis ledger once per stick and kept until
    # the file changes.
    add_executable(damaged_audio_view_test
        src/gui/damaged_audio_view.hpp
        src/gui/damaged_audio_view.cpp
        tests/damaged_audio_view_test.cpp
    )
    target_include_directories(damaged_audio_view_test PRIVATE src tests)
    target_link_libraries(damaged_audio_view_test PRIVATE seabass_gui_stick_events_testing seabass_edit Qt6::Core
        Qt6::Concurrent Qt6::Qml Qt6::Test)
    add_test(NAME damaged_audio_view_test COMMAND damaged_audio_view_test)
    set_tests_properties(damaged_audio_view_test PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

    # What the waveform views' Damaged badge asks of a track's analysis files
    # (#366), read off the GUI thread and kept per track until a save.
    add_executable(damaged_analysis_view_test
        src/gui/damaged_analysis_view.hpp
        src/gui/damaged_analysis_view.cpp
        tests/damaged_analysis_view_test.cpp
    )
    target_include_directories(damaged_analysis_view_test PRIVATE src tests)
    target_compile_definitions(damaged_analysis_view_test PRIVATE SEABASS_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\")
    target_link_libraries(damaged_analysis_view_test PRIVATE seabass_gui_stick_events_testing seabass_edit Qt6::Core
        Qt6::Concurrent Qt6::Qml Qt6::Test)
    add_test(NAME damaged_analysis_view_test COMMAND damaged_analysis_view_test)
    set_tests_properties(damaged_analysis_view_test PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

    add_executable(playlist_diff_controller_test
        src/gui/playlist_diff_controller.cpp
        tests/playlist_diff_controller_test.cpp
    )
    target_include_directories(playlist_diff_controller_test PRIVATE src tests)
    target_link_libraries(playlist_diff_controller_test PRIVATE seabass_gui_stick_events_testing seabass_edit Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Test SQLite::SQLite3)
    add_test(NAME playlist_diff_controller_test COMMAND playlist_diff_controller_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(playlist_diff_controller_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

    # Open Music Folder (#458): the list, its tags, search and sort.
    add_executable(folder_player_controller_test
        src/gui/folder_player_controller.cpp
        tests/folder_player_controller_test.cpp
    )
    target_include_directories(folder_player_controller_test PRIVATE src tests)
    if(TARGET seabass_taglib)
        target_link_libraries(folder_player_controller_test PRIVATE seabass_taglib)
    endif()
    target_link_libraries(folder_player_controller_test PRIVATE seabass_gui_stick_events_testing seabass_playlist_file_qt seabass_core
        Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Test)
    add_test(NAME folder_player_controller_test COMMAND folder_player_controller_test)
    set_tests_properties(folder_player_controller_test PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 1200)

    # Sync after Rekordbox Export through its controller, on a copy of the
    # anonymized fixture: the proposal's counts, the ticks and their
    # dependencies, an answered conflict, a small save through the session
    # with its record, the analysis after it, Undo, and a damaged record
    # refused.
    add_executable(rekordbox_export_sync_controller_test
        src/gui/rekordbox_export_sync_controller.hpp
        src/gui/rekordbox_export_sync_controller.cpp
        src/gui/rekordbox_export_sync_list_model.hpp
        src/gui/rekordbox_export_sync_list_model.cpp
        src/gui/staged_cue_edit_controller.hpp
        src/gui/staged_cue_edit_controller.cpp
        src/gui/sync_plan_list_model.hpp
        src/gui/sync_plan_list_model.cpp
        tests/rekordbox_export_sync_controller_test.cpp
    )
    target_include_directories(rekordbox_export_sync_controller_test PRIVATE src tests)
    target_link_libraries(rekordbox_export_sync_controller_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Gui
        Qt6::Concurrent Qt6::Qml Qt6::Test)
    # Its cases in four parts, side by side: whole, it took 820 s on a Mac
    # mini and over 2400 s on a two-core Windows laptop.
    foreach(part RANGE 3)
        add_test(NAME rekordbox_export_sync_controller_test_${part} COMMAND rekordbox_export_sync_controller_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library part ${part} 4)
        set_tests_properties(rekordbox_export_sync_controller_test_${part} PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")
        # Longer than its waits, as in the list near this file's end.
        set_tests_properties(rekordbox_export_sync_controller_test_${part} PROPERTIES TIMEOUT 1200)
    endforeach()

    # The monkey test, stage 1: seeded random steps on a scratch copy of
    # the two-catalog fixture (playlist edits saved through the session,
    # Sync with its default ticks, a player change and a rekordbox change
    # made with Seabass's own writers, a new session, a look). Every
    # catalog is read around each step and checked against what the step
    # may touch; a failure is shrunk and printed as a replay line. The
    # default run is 3 seeds of 25 steps, about two minutes; set
    # SEABASS_MONKEY_SEEDS and SEABASS_MONKEY_STEPS for a longer one.
    add_executable(monkey_test
        src/gui/rekordbox_export_sync_controller.hpp
        src/gui/rekordbox_export_sync_controller.cpp
        src/gui/rekordbox_export_sync_list_model.hpp
        src/gui/rekordbox_export_sync_list_model.cpp
        src/gui/staged_cue_edit_controller.hpp
        src/gui/staged_cue_edit_controller.cpp
        src/gui/sync_plan_list_model.hpp
        src/gui/sync_plan_list_model.cpp
        tests/monkey_test.cpp
    )
    target_include_directories(monkey_test PRIVATE src tests)
    target_link_libraries(monkey_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Gui
        Qt6::Concurrent Qt6::Qml Qt6::Test)
    add_test(NAME monkey_test COMMAND monkey_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/one_stick_two_catalogs)
    set_tests_properties(monkey_test PROPERTIES LABELS "integration;monkey"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")
    if(WIN32)
        set_tests_properties(monkey_test PROPERTIES TIMEOUT 2400)
    else()
        # A shrink after a failure replays up to 40 times.
        set_tests_properties(monkey_test PROPERTIES TIMEOUT 1200)
    endif()

    # Metadata Backup's beat grids and waveforms through its controller
    # (#149): every stored track on the stick, not only the ones stored, a
    # Save offered when only analyses changed, and how long the GUI path
    # takes to look again.
    add_executable(metadata_backup_controller_test
        src/gui/metadata_backup_controller.hpp
        src/gui/metadata_backup_controller.cpp
        src/gui/metadata_backup_proposal_model.hpp
        src/gui/metadata_backup_proposal_model.cpp
        src/gui/stick_catalogs.cpp
        tests/metadata_backup_controller_test.cpp
    )
    target_include_directories(metadata_backup_controller_test PRIVATE src tests)
    target_link_libraries(metadata_backup_controller_test PRIVATE seabass_gui_edit_session_testing seabass_edit
        Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml)
    add_test(NAME metadata_backup_controller_test COMMAND metadata_backup_controller_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library
        ${CMAKE_BINARY_DIR}/test-scratch/metadata_backup_controller_test)

    # #149: Restore Metadata's beat grids and waveforms, through its
    # controller and the real session.
    add_executable(metadata_restore_controller_test
        src/gui/metadata_restore_controller.hpp
        src/gui/metadata_restore_controller.cpp
        src/gui/metadata_restore_proposal_model.hpp
        src/gui/metadata_restore_proposal_model.cpp
        src/gui/stick_catalogs.cpp
        src/gui/metadata_backup_controller.hpp
        src/gui/metadata_backup_controller.cpp
        src/gui/metadata_backup_proposal_model.hpp
        src/gui/metadata_backup_proposal_model.cpp
        tests/metadata_restore_controller_test.cpp
    )
    target_include_directories(metadata_restore_controller_test PRIVATE src tests)
    target_link_libraries(metadata_restore_controller_test PRIVATE seabass_gui_edit_session_testing seabass_edit
        Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml)
    add_test(NAME metadata_restore_controller_test COMMAND metadata_restore_controller_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/cue-offsets/stick)

    # #149: the same on sticks that lost analysis files.
    add_executable(metadata_restore_lost_files_test
        src/gui/metadata_restore_controller.hpp
        src/gui/metadata_restore_controller.cpp
        src/gui/metadata_restore_proposal_model.hpp
        src/gui/metadata_restore_proposal_model.cpp
        src/gui/stick_catalogs.cpp
        tests/metadata_restore_lost_files_test.cpp
    )
    target_include_directories(metadata_restore_lost_files_test PRIVATE src tests)
    target_link_libraries(metadata_restore_lost_files_test PRIVATE seabass_gui_edit_session_testing seabass_edit
        Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml SQLite::SQLite3)
    add_test(NAME metadata_restore_lost_files_test COMMAND metadata_restore_lost_files_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/cue-offsets/stick)

    # #105: the track details' edit controller with the real session.
    add_executable(track_edit_controller_test
        src/gui/track_edit_controller.hpp
        src/gui/track_edit_controller.cpp
        tests/track_edit_controller_test.cpp
    )
    target_include_directories(track_edit_controller_test PRIVATE src tests)
    target_link_libraries(track_edit_controller_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Gui
        Qt6::Concurrent Qt6::Qml Qt6::Test)
    add_test(NAME track_edit_controller_test COMMAND track_edit_controller_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/one_stick_two_catalogs)
    set_tests_properties(track_edit_controller_test PROPERTIES
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

    # After a playlist-only save only the playlists are re-read into the
    # catalog cache; a save with a track edit re-reads whole.
    add_executable(playlist_refresh_after_save_test
        tests/playlist_refresh_after_save_test.cpp
    )
    target_include_directories(playlist_refresh_after_save_test PRIVATE src tests)
    target_link_libraries(playlist_refresh_after_save_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core
        Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Test SQLite::SQLite3)
    add_test(NAME playlist_refresh_after_save_test COMMAND playlist_refresh_after_save_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/one_stick_two_catalogs)
    # A refresh or prefetch that never ends would hang it; its TIMEOUT is with
    # the other users of tests/progress_wait.hpp, near the end of this file.
    set_tests_properties(playlist_refresh_after_save_test PROPERTIES
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

    # AddCueController's staged cues keyed by format, library and id.
    add_executable(add_cue_pending_test
        src/gui/add_cue_controller.hpp
        src/gui/add_cue_controller.cpp
        tests/add_cue_pending_test.cpp
    )
    target_include_directories(add_cue_pending_test PRIVATE src tests)
    target_link_libraries(add_cue_pending_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Gui
        Qt6::Concurrent Qt6::Qml Qt6::Test)
    add_test(NAME add_cue_pending_test COMMAND add_cue_pending_test)
    set_tests_properties(add_cue_pending_test PROPERTIES
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

    # The import's analysis of one file with the decoder and the memory
    # gate given: the gate's ticket comes back however the call ends, and
    # a file cut short or endless gives no analysis. Synthetic sources, no
    # decoder.
    add_executable(track_import_analysis_test
        src/gui/track_import_analysis.cpp
        src/gui/analysis_resources.cpp
        tests/track_import_analysis_test.cpp
    )
    target_include_directories(track_import_analysis_test PRIVATE src tests)
    target_link_libraries(track_import_analysis_test PRIVATE seabass_edit seabass_synth_track Qt6::Core)
    add_test(NAME track_import_analysis_test COMMAND track_import_analysis_test)

    # What Seabass says of damaged audio: the rule and its words, what the
    # app's own decoder counts of FLACs damaged at known places (made in
    # the test, hand_flac.hpp), and the analysis of one file carrying it.
    # Where the build has that decoder; the Qt one cannot tell.
    if(TARGET seabass_audio_ffmpeg AND TARGET seabass_audio_qt)
        add_executable(decode_damage_test
            src/gui/track_import_analysis.cpp
            src/gui/analysis_resources.cpp
            tests/decode_damage_test.cpp
        )
        target_include_directories(decode_damage_test PRIVATE src tests)
        target_link_libraries(decode_damage_test PRIVATE seabass_edit seabass_audio_qt seabass_audio_ffmpeg Qt6::Core)
        add_test(NAME decode_damage_test COMMAND decode_damage_test)
        set_tests_properties(decode_damage_test PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
    endif()

    # rekordbox's kept analysis and its record on the stick, the restore
    # rule and the keep decision. Needs no TagLib, so it runs wherever the
    # edit library is built.
    add_executable(kept_rekordbox_analysis_file_test tests/kept_rekordbox_analysis_file_test.cpp)
    target_include_directories(kept_rekordbox_analysis_file_test PRIVATE src tests)
    target_link_libraries(kept_rekordbox_analysis_file_test PRIVATE seabass_edit)
    add_test(NAME kept_rekordbox_analysis_file_test COMMAND kept_rekordbox_analysis_file_test)

    # Library Health's check for broken analysis files (#363).
    add_executable(analysis_files_controller_test
        src/gui/analysis_files_controller.hpp
        src/gui/analysis_files_controller.cpp
        tests/analysis_files_controller_test.cpp
    )
    target_include_directories(analysis_files_controller_test PRIVATE src tests)
    target_compile_definitions(analysis_files_controller_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(analysis_files_controller_test PRIVATE seabass_gui_edit_session_testing seabass_edit
        Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Test)
    add_test(NAME analysis_files_controller_test COMMAND analysis_files_controller_test)

    # The track import's controller with the real session: a folder
    # offered as a drop offers it, staged, saved, and found in all three
    # libraries. Needs TagLib to read the files it makes.
    if(TARGET seabass_taglib)
        add_executable(track_import_controller_test
            src/gui/track_import_controller.hpp
            src/gui/track_import_controller.cpp
            src/gui/playlist_import_model.hpp
            src/gui/playlist_import_model.cpp
            src/gui/edit/playlist_import_look.cpp
            src/gui/track_import_analysis.cpp
            src/gui/analysis_resources.cpp
            src/gui/track_import_cover.cpp
            src/gui/edit/track_import_prepare.cpp
            src/gui/edit/track_reanalysis_prepare.cpp
            src/gui/stick_catalogs.cpp
            src/gui/damaged_audio_view.hpp
            src/gui/damaged_audio_view.cpp
            src/gui/edit/changes/free_up_space_changes.cpp
            tests/track_import_controller_test.cpp
        )
        target_include_directories(track_import_controller_test PRIVATE src tests)
        if(MSVC)
            # More sections than a plain object file holds (C1128) in an
            # optimised build.
            target_compile_options(track_import_controller_test PRIVATE /bigobj)
        endif()
        target_link_libraries(track_import_controller_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_taglib Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Test)
        if(TARGET seabass_audio_qt)
            target_link_libraries(track_import_controller_test PRIVATE seabass_audio_qt)
        endif()
        # The import without the app, for running many files through it
        # (tools/track_import_tool.cpp says how).
        if(TARGET seabass_audio_qt)
            add_executable(track_import_tool
                tools/track_import_tool.cpp
                src/gui/track_import_analysis.cpp
                src/gui/analysis_resources.cpp
                src/gui/track_import_cover.cpp
                src/gui/edit/track_import_prepare.cpp
                src/gui/stick_catalogs.cpp
            )
            target_include_directories(track_import_tool PRIVATE src)
            target_link_libraries(track_import_tool PRIVATE seabass_edit seabass_taglib seabass_audio_qt
                Qt6::Core Qt6::Gui)
        endif()
        # Three parts side by side, each on a stick of its own (the cases
        # are minutes of real saves): 1, the import, its ledger and its
        # rows; 2, Analyse again and its first cue cases (to 16k); 3, the rest of
        # the cue cases; 4, a FLAC with damaged audio imported and analysed
        # again; 5, the copy ahead ("Import now"). 1800 s each: each part takes under 200 s alone on
        # a fast Linux Debug build, and under load several times that, and
        # a wait that hangs says so after ten minutes (tests/hang_limit.hpp).
        # A Windows Debug build (MSVC) is slower still: alone, on the
        # Windows test laptop, parts 1 to 4 took 1218, 1769, 1638 and 92 s
        # (#208), so 3600 s there, about twice the slowest.
        if(WIN32)
            set(_seabass_import_test_timeout 3600)
        else()
            set(_seabass_import_test_timeout 1800)
        endif()
        foreach(part 1 2 3 4 5 6)
            add_test(NAME track_import_controller_test_${part} COMMAND track_import_controller_test
                ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library ${part})
            set_tests_properties(track_import_controller_test_${part} PROPERTIES LABELS "integration"
                ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen" TIMEOUT ${_seabass_import_test_timeout})
        endforeach()

        # The look before an import (#461): playlist files found, read,
        # resolved and planned, on a copy of the fixture stick; the model.
        add_executable(playlist_import_look_test
            src/gui/edit/playlist_import_look.cpp
            src/gui/edit/track_import_prepare.cpp
            src/gui/stick_catalogs.cpp
            src/gui/playlist_import_model.hpp
            src/gui/playlist_import_model.cpp
            tests/playlist_import_look_test.cpp
        )
        target_include_directories(playlist_import_look_test PRIVATE src tests)
        target_link_libraries(playlist_import_look_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_taglib Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml DjInterop SQLite::SQLite3)
        add_test(NAME playlist_import_look_test COMMAND playlist_import_look_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
        set_tests_properties(playlist_import_look_test PROPERTIES
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

        # The analysis of an import runs below normal priority, on every
        # worker; on Linux it is measured on one shared core.
        add_executable(analysis_thread_priority_test
            src/gui/edit/track_import_prepare.cpp
            src/gui/stick_catalogs.cpp
            tests/analysis_thread_priority_test.cpp
        )
        target_include_directories(analysis_thread_priority_test PRIVATE src tests)
        target_link_libraries(analysis_thread_priority_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_taglib Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml)
        add_test(NAME analysis_thread_priority_test COMMAND analysis_thread_priority_test)
        # 77: started at nice 19, nothing could be lowered (Skipped, not Passed).
        set_tests_properties(analysis_thread_priority_test PROPERTIES
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen" SKIP_RETURN_CODE 77)

        # #347: the export's controller with the real session; an answer
        # given while it is prepared supersedes the run in hand.
        add_executable(playlist_export_controller_test
            src/gui/playlist_export_controller.hpp
            src/gui/playlist_export_controller.cpp
            src/gui/track_import_cover.cpp
            src/gui/edit/playlist_export_prepare.cpp
            src/gui/stick_catalogs.cpp
            tests/playlist_export_controller_test.cpp
        )
        target_include_directories(playlist_export_controller_test PRIVATE src tests)
        target_link_libraries(playlist_export_controller_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_taglib Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Test)
        add_test(NAME playlist_export_controller_test COMMAND playlist_export_controller_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
        set_tests_properties(playlist_export_controller_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

        # Analyse again and Restore original analysis where two playlists of
        # the stick have one path (#324).
        add_executable(playlist_twins_analysis_test
            src/gui/track_import_analysis.cpp
            src/gui/analysis_resources.cpp
            src/gui/track_import_cover.cpp
            src/gui/edit/track_import_prepare.cpp
            src/gui/edit/track_reanalysis_prepare.cpp
            src/gui/edit/analysis_restore_prepare.cpp
            src/gui/stick_catalogs.cpp
            tests/playlist_twins_analysis_test.cpp
        )
        target_include_directories(playlist_twins_analysis_test PRIVATE src tests)
        target_link_libraries(playlist_twins_analysis_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_taglib Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Test ZLIB::ZLIB DjInterop SQLite::SQLite3)
        if(TARGET seabass_audio_qt)
            target_link_libraries(playlist_twins_analysis_test PRIVATE seabass_audio_qt)
        endif()
        if(NOT WIN32)
            target_link_libraries(playlist_twins_analysis_test PRIVATE ${CMAKE_DL_LIBS})
        endif()
        add_test(NAME playlist_twins_analysis_test COMMAND playlist_twins_analysis_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
        set_tests_properties(playlist_twins_analysis_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

        # Duplicates, Sync and the stray cues page limited to one of two
        # playlists that read the same.
        add_executable(playlist_scope_twins_test
            src/gui/cleanup_controller.cpp
            src/gui/edit/changes/free_up_space_changes.cpp
            src/gui/stick_catalogs.cpp
            src/gui/staged_cue_edit_controller.cpp
            src/gui/sync_plan_list_model.cpp
            src/gui/cue_offset_list_model.cpp
            src/gui/sync_controller.cpp
            src/gui/library_consistency_controller.cpp
            src/gui/artwork_rescue_sources.cpp
            src/gui/app_settings_controller.cpp
            src/gui/backup_changelog_text.cpp
            src/gui/app_color_scheme.cpp
            src/gui/style_color_scheme.cpp
            src/gui/beat_grids_controller.cpp
            src/gui/beat_grid_display.cpp
            src/gui/cover_cache.cpp
            src/gui/track_analysis_cache.cpp
            src/gui/playlist_thumbnail_provider.cpp
            tests/playlist_scope_twins_test.cpp
        )
        target_include_directories(playlist_scope_twins_test PRIVATE src tests)
        target_link_libraries(playlist_scope_twins_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_taglib Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Quick Qt6::Test DjInterop SQLite::SQLite3)
        add_test(NAME playlist_scope_twins_test COMMAND playlist_scope_twins_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
        set_tests_properties(playlist_scope_twins_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

        # Library Health does not list a track whose file cannot be looked
        # at as missing.
        get_target_property(health_controller_sources playlist_scope_twins_test SOURCES)
        list(REMOVE_ITEM health_controller_sources tests/playlist_scope_twins_test.cpp)
        add_executable(health_unchecked_file_test ${health_controller_sources} tests/health_unchecked_file_test.cpp)
        target_include_directories(health_unchecked_file_test PRIVATE src tests)
        target_link_libraries(health_unchecked_file_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_taglib Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Quick Qt6::Test DjInterop SQLite::SQLite3)
        add_test(NAME health_unchecked_file_test COMMAND health_unchecked_file_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
        set_tests_properties(health_unchecked_file_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

        # A row whose accent is stored another way than on the stick (#501).
        add_executable(health_other_accent_form_test ${health_controller_sources} tests/health_other_accent_form_test.cpp)
        target_include_directories(health_other_accent_form_test PRIVATE src tests)
        target_link_libraries(health_other_accent_form_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_taglib Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Quick Qt6::Test DjInterop SQLite::SQLite3)
        add_test(NAME health_other_accent_form_test COMMAND health_other_accent_form_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
        set_tests_properties(health_other_accent_form_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

        # Analysis files in another folder than the track's path gives (#551).
        add_executable(health_analysis_folder_test ${health_controller_sources} tests/health_analysis_folder_test.cpp)
        target_include_directories(health_analysis_folder_test PRIVATE src tests)
        target_link_libraries(health_analysis_folder_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_taglib Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Quick Qt6::Test DjInterop SQLite::SQLite3)
        add_test(NAME health_analysis_folder_test COMMAND health_analysis_folder_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
        set_tests_properties(health_analysis_folder_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

        # A row whose path cannot be read is neither missing nor a row to
        # repair away, and no moved file is offered beside it.
        add_executable(health_unreadable_entry_test ${health_controller_sources} tests/health_unreadable_entry_test.cpp)
        target_include_directories(health_unreadable_entry_test PRIVATE src tests)
        target_link_libraries(health_unreadable_entry_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_taglib Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Quick Qt6::Test DjInterop SQLite::SQLite3)
        add_test(NAME health_unreadable_entry_test COMMAND health_unreadable_entry_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
        set_tests_properties(health_unreadable_entry_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

        # Clean Up's and Match Duplicate Cues' lists on a group a save left
        # alone because it changed on the stick: not ticked, marked, and
        # left out by the buttons for all (#425).
        add_executable(changed_groups_test ${health_controller_sources} src/gui/duplicates_controller.hpp
            src/gui/duplicates_controller.cpp tests/changed_groups_test.cpp)
        target_include_directories(changed_groups_test PRIVATE src tests)
        target_link_libraries(changed_groups_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_taglib Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Quick Qt6::Test DjInterop SQLite::SQLite3)
        add_test(NAME changed_groups_test COMMAND changed_groups_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
        set_tests_properties(changed_groups_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

        # A missing entry one accent apart from another entry's file: what the
        # scan offers, a save does (#477).
        add_executable(health_accent_twin_entry_test ${health_controller_sources} tests/health_accent_twin_entry_test.cpp)
        target_include_directories(health_accent_twin_entry_test PRIVATE src tests)
        target_link_libraries(health_accent_twin_entry_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_taglib Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Quick Qt6::Test DjInterop SQLite::SQLite3)
        add_test(NAME health_accent_twin_entry_test COMMAND health_accent_twin_entry_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
        set_tests_properties(health_accent_twin_entry_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

        # A row with no path at all is removed by its id, and only reported
        # as removed when it was (#417).
        add_executable(health_pathless_entry_test ${health_controller_sources} tests/health_pathless_entry_test.cpp)
        target_include_directories(health_pathless_entry_test PRIVATE src tests)
        target_link_libraries(health_pathless_entry_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_taglib Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Quick Qt6::Test DjInterop SQLite::SQLite3)
        add_test(NAME health_pathless_entry_test COMMAND health_pathless_entry_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
        set_tests_properties(health_pathless_entry_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

        # Library Health holds back a repair OneLibrary would refuse, says why
        # on its row, and Repair All stages the rest (#444).
        add_executable(health_kept_row_held_test ${health_controller_sources} tests/health_kept_row_held_test.cpp)
        target_include_directories(health_kept_row_held_test PRIVATE src tests)
        target_link_libraries(health_kept_row_held_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_taglib Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Quick Qt6::Test DjInterop SQLite::SQLite3)
        add_test(NAME health_kept_row_held_test COMMAND health_kept_row_held_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
        set_tests_properties(health_kept_row_held_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

        # Stage Removing All on Stray Cues knows one audio file by its folded
        # path in every library, and a row without a path as its own (#447).
        add_executable(junk_cue_file_key_test ${health_controller_sources} tests/junk_cue_file_key_test.cpp)
        target_include_directories(junk_cue_file_key_test PRIVATE src tests)
        target_link_libraries(junk_cue_file_key_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_taglib Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Quick Qt6::Test DjInterop SQLite::SQLite3)
        add_test(NAME junk_cue_file_key_test COMMAND junk_cue_file_key_test)
        set_tests_properties(junk_cue_file_key_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

        # Of two files whose names differ only in how an accent is stored,
        # deleting one in no playlist leaves the other's rows (#473).
        add_executable(health_twin_files_test ${health_controller_sources} tests/health_twin_files_test.cpp)
        target_include_directories(health_twin_files_test PRIVATE src tests)
        target_link_libraries(health_twin_files_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_taglib Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Quick Qt6::Test DjInterop SQLite::SQLite3)
        add_test(NAME health_twin_files_test COMMAND health_twin_files_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
        set_tests_properties(health_twin_files_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

        # Repair All takes a healthy copy only when one has the missing
        # file's name and size; otherwise the person chooses (#449).
        add_executable(health_choose_copy_test ${health_controller_sources} tests/health_choose_copy_test.cpp)
        target_include_directories(health_choose_copy_test PRIVATE src tests)
        target_link_libraries(health_choose_copy_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_taglib Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Quick Qt6::Test DjInterop SQLite::SQLite3)
        add_test(NAME health_choose_copy_test COMMAND health_choose_copy_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
        set_tests_properties(health_choose_copy_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

        # Analyse again keeps the analysis rekordbox and the player made, and
        # Restore original analysis and Free Up Space's kept originals, on a
        # copy of the fixture stick with the real edit session.
        add_executable(original_analysis_restore_test
            tests/onelibrary_rows_apart.cpp
            src/gui/track_import_controller.hpp
            src/gui/track_import_controller.cpp
            src/gui/playlist_import_model.hpp
            src/gui/playlist_import_model.cpp
            src/gui/edit/playlist_import_look.cpp
            src/gui/track_import_analysis.cpp
            src/gui/analysis_resources.cpp
            src/gui/track_import_cover.cpp
            src/gui/edit/track_import_prepare.cpp
            src/gui/edit/track_reanalysis_prepare.cpp
            src/gui/edit/analysis_restore_prepare.cpp
            src/gui/original_analysis_controller.hpp
            src/gui/original_analysis_controller.cpp
            src/gui/edit/changes/free_up_space_changes.cpp
            src/gui/stick_catalogs.cpp
            src/gui/damaged_audio_view.hpp
            src/gui/damaged_audio_view.cpp
            tests/original_analysis_restore_test.cpp
        )
        target_include_directories(original_analysis_restore_test PRIVATE src tests)
        target_link_libraries(original_analysis_restore_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_taglib Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Test)
        if(TARGET seabass_audio_qt)
            target_link_libraries(original_analysis_restore_test PRIVATE seabass_audio_qt)
        endif()
        add_test(NAME original_analysis_restore_test COMMAND original_analysis_restore_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
        set_tests_properties(original_analysis_restore_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")
        if(WIN32)
            # MSVC Debug on the Windows test laptop: 1382 s alone, past
            # ctest's default 1500 s under any load (#208).
            set_tests_properties(original_analysis_restore_test PROPERTIES TIMEOUT 3600)
        endif()
        # Analyse again, Restore, an interrupted save and a sync, each as a
        # whole workflow on MP3s with a lead-in (#245).
        add_executable(analysis_workflows_test
            tests/onelibrary_rows_apart.cpp
            src/gui/track_import_controller.hpp
            src/gui/track_import_controller.cpp
            src/gui/playlist_import_model.hpp
            src/gui/playlist_import_model.cpp
            src/gui/edit/playlist_import_look.cpp
            src/gui/track_import_analysis.cpp
            src/gui/analysis_resources.cpp
            src/gui/track_import_cover.cpp
            src/gui/edit/track_import_prepare.cpp
            src/gui/edit/track_reanalysis_prepare.cpp
            src/gui/edit/analysis_restore_prepare.cpp
            src/gui/original_analysis_controller.hpp
            src/gui/original_analysis_controller.cpp
            src/gui/edit/changes/free_up_space_changes.cpp
            src/gui/stick_catalogs.cpp
            src/gui/damaged_audio_view.hpp
            src/gui/damaged_audio_view.cpp
            src/gui/rekordbox_export_sync_controller.hpp
            src/gui/rekordbox_export_sync_controller.cpp
            src/gui/rekordbox_export_sync_list_model.hpp
            src/gui/rekordbox_export_sync_list_model.cpp
            src/gui/staged_cue_edit_controller.hpp
            src/gui/staged_cue_edit_controller.cpp
            src/gui/sync_plan_list_model.hpp
            src/gui/sync_plan_list_model.cpp
            src/gui/cue_offset_list_model.hpp
            src/gui/cue_offset_list_model.cpp
            src/gui/sync_controller.hpp
            src/gui/sync_controller.cpp
            src/gui/engine_library_creation_task.hpp
            src/gui/engine_library_creation_task.cpp
            src/gui/app_settings_controller.cpp
            src/gui/app_color_scheme.cpp
            src/gui/style_color_scheme.cpp
            src/gui/beat_grids_controller.hpp
            src/gui/beat_grids_controller.cpp
            src/gui/beat_grid_display.cpp
            src/gui/cover_cache.cpp
            src/gui/track_analysis_cache.cpp
            src/gui/playlist_thumbnail_provider.cpp
            tests/analysis_workflows_test.cpp
        )
        target_include_directories(analysis_workflows_test PRIVATE src tests)
        target_link_libraries(analysis_workflows_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_taglib DjInterop Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Quick
            Qt6::Test SQLite::SQLite3)
        if(TARGET seabass_audio_qt)
            target_link_libraries(analysis_workflows_test PRIVATE seabass_audio_qt)
        endif()
        foreach(_analysis_case restore restore-accent again-accent beside-beat interrupted sync plain-sync ticks grids grids-again grid-cues edits)
            add_test(NAME analysis_workflows_${_analysis_case}_test COMMAND analysis_workflows_test
                ${CMAKE_SOURCE_DIR}/tests/fixtures/cue-offsets ${_analysis_case})
            set_tests_properties(analysis_workflows_${_analysis_case}_test PROPERTIES LABELS "integration"
                ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")
        endforeach()
        # copy-beatgrids over the stick of the grid-cues case: the grid under
        # an Engine cue point stays and is named, the others are written.
        set(_cli_gc "${CMAKE_BINARY_DIR}/test-fixture-copies/cli_copy_beatgrids_cues")
        foreach(_gc_run "" "_waveforms")
            add_test(NAME cli_copy_beatgrids_cues${_gc_run}_stick COMMAND analysis_workflows_test
                ${CMAKE_SOURCE_DIR}/tests/fixtures/cue-offsets grid-cues-stick ${_cli_gc}${_gc_run})
            set_tests_properties(cli_copy_beatgrids_cues${_gc_run}_stick PROPERTIES
                FIXTURES_SETUP cli_copy_beatgrids_cues${_gc_run}_stick
                ENVIRONMENT "QT_QPA_PLATFORM=offscreen;SEABASS_IGNORE_REMOVABLE_MEDIA=1")
        endforeach()
        set(_gc_named "\\n    \"[^\\n]+\" \\(Engine id [0-9]+\\)\\n")
        seabass_cli_test(cli_copy_beatgrids_cues EXIT 0
            ARGS copy-beatgrids --auto --rekordbox ${_cli_gc}/PIONEER --engine "${_cli_gc}/Engine Library"
            EXPECT "\\n  left out, cues off its beats: +1\\n"
                   "Engine keeps its beat grid for:${_gc_named}"
            FORBID "failed" "cues not comparable")
        set_tests_properties(cli_copy_beatgrids_cues PROPERTIES
            FIXTURES_REQUIRED cli_copy_beatgrids_cues_stick FIXTURES_SETUP cli_copy_beatgrids_cues_written)
        add_test(NAME cli_copy_beatgrids_cues_grids COMMAND analysis_workflows_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/cue-offsets grid-cues-check ${_cli_gc})
        set_tests_properties(cli_copy_beatgrids_cues_grids PROPERTIES
            FIXTURES_REQUIRED cli_copy_beatgrids_cues_written
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;SEABASS_IGNORE_REMOVABLE_MEDIA=1")
        seabass_cli_test(cli_copy_beatgrids_cues_waveforms EXIT 0
            ARGS copy-beatgrids --waveforms --dry-run --rekordbox ${_cli_gc}_waveforms/PIONEER
                 --engine "${_cli_gc}_waveforms/Engine Library"
            EXPECT "\\n  left out, cues off its beats: +1\\n"
                   "Engine keeps its beat grid for:${_gc_named}"
            FORBID "failed")
        set_tests_properties(cli_copy_beatgrids_cues_waveforms PROPERTIES
            FIXTURES_REQUIRED cli_copy_beatgrids_cues_waveforms_stick)
        # Sync after rekordbox Export over Seabass's own analysis (#236):
        # Engine's cues offered a move with rekordbox's grid.
        add_executable(export_sync_seabass_analysis_test
            src/gui/track_import_controller.hpp
            src/gui/track_import_controller.cpp
            src/gui/playlist_import_model.hpp
            src/gui/playlist_import_model.cpp
            src/gui/edit/playlist_import_look.cpp
            src/gui/track_import_analysis.cpp
            src/gui/analysis_resources.cpp
            src/gui/track_import_cover.cpp
            src/gui/edit/track_import_prepare.cpp
            src/gui/edit/track_reanalysis_prepare.cpp
            src/gui/edit/changes/free_up_space_changes.cpp
            src/gui/stick_catalogs.cpp
            src/gui/damaged_audio_view.hpp
            src/gui/damaged_audio_view.cpp
            src/gui/rekordbox_export_sync_controller.hpp
            src/gui/rekordbox_export_sync_controller.cpp
            src/gui/rekordbox_export_sync_list_model.hpp
            src/gui/rekordbox_export_sync_list_model.cpp
            src/gui/staged_cue_edit_controller.hpp
            src/gui/staged_cue_edit_controller.cpp
            src/gui/sync_plan_list_model.hpp
            src/gui/sync_plan_list_model.cpp
            tests/export_sync_seabass_analysis_test.cpp
        )
        target_include_directories(export_sync_seabass_analysis_test PRIVATE src tests)
        target_link_libraries(export_sync_seabass_analysis_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_taglib Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Test)
        if(TARGET seabass_audio_qt)
            target_link_libraries(export_sync_seabass_analysis_test PRIVATE seabass_audio_qt)
        endif()
        add_test(NAME export_sync_seabass_analysis_test COMMAND export_sync_seabass_analysis_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
        set_tests_properties(export_sync_seabass_analysis_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")
        # The same, the tracks analysed again after the import.
        add_test(NAME export_sync_seabass_analysis_again_test COMMAND export_sync_seabass_analysis_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library analyse-again)
        set_tests_properties(export_sync_seabass_analysis_again_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")
        # The same over grids Seabass copied from rekordbox before (#414).
        add_test(NAME export_sync_copied_grid_test COMMAND export_sync_seabass_analysis_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library copied)
        set_tests_properties(export_sync_copied_grid_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

        # Restore original analysis of one track, from its row's menu, and
        # the kept original read back for the zoomed waveform.
        add_executable(original_analysis_track_restore_test
            src/gui/track_import_controller.hpp
            src/gui/track_import_controller.cpp
            src/gui/playlist_import_model.hpp
            src/gui/playlist_import_model.cpp
            src/gui/edit/playlist_import_look.cpp
            src/gui/track_import_analysis.cpp
            src/gui/analysis_resources.cpp
            src/gui/track_import_cover.cpp
            src/gui/edit/track_import_prepare.cpp
            src/gui/edit/track_reanalysis_prepare.cpp
            src/gui/edit/analysis_restore_prepare.cpp
            src/gui/original_analysis_controller.hpp
            src/gui/original_analysis_controller.cpp
            src/gui/edit/changes/free_up_space_changes.cpp
            src/gui/original_analysis_view.hpp
            src/gui/original_analysis_view.cpp
            src/gui/beat_grid_display.cpp
            src/gui/stick_catalogs.cpp
            tests/original_analysis_track_restore_test.cpp
        )
        target_include_directories(original_analysis_track_restore_test PRIVATE src tests)
        target_link_libraries(original_analysis_track_restore_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_taglib Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Test)
        if(TARGET seabass_audio_qt)
            target_link_libraries(original_analysis_track_restore_test PRIVATE seabass_audio_qt)
        endif()
        add_test(NAME original_analysis_track_restore_test COMMAND original_analysis_track_restore_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
        set_tests_properties(original_analysis_track_restore_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")
        if(WIN32)
            # MSVC Debug on the Windows test laptop: past 1780 s alone,
            # more than ctest's default 1500 s (#208).
            set_tests_properties(original_analysis_track_restore_test PROPERTIES TIMEOUT 3600)
        endif()
        # A warm stuck in a read of the stick does not hold up the
        # controller's end, nor the quit (#198).
        add_executable(original_analysis_quit_test
            src/gui/edit/analysis_restore_prepare.cpp
            src/gui/original_analysis_controller.hpp
            src/gui/original_analysis_controller.cpp
            src/gui/edit/changes/free_up_space_changes.cpp
            src/gui/stick_catalogs.cpp
            tests/original_analysis_quit_test.cpp
        )
        target_include_directories(original_analysis_quit_test PRIVATE src tests)
        target_link_libraries(original_analysis_quit_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_taglib Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Test)
        add_test(NAME original_analysis_quit_test COMMAND original_analysis_quit_test)
        set_tests_properties(original_analysis_quit_test PROPERTIES TIMEOUT 1200
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")
        # The rules around the kept original (sequences, renumbered rows and
        # keys, relink, sizes, room, the ledgers' order, Free Up Space).
        add_executable(kept_analysis_rules_test
            src/gui/track_import_controller.hpp
            src/gui/track_import_controller.cpp
            src/gui/playlist_import_model.hpp
            src/gui/playlist_import_model.cpp
            src/gui/edit/playlist_import_look.cpp
            src/gui/track_import_analysis.cpp
            src/gui/analysis_resources.cpp
            src/gui/track_import_cover.cpp
            src/gui/edit/track_import_prepare.cpp
            src/gui/edit/track_reanalysis_prepare.cpp
            src/gui/edit/analysis_restore_prepare.cpp
            src/gui/original_analysis_controller.hpp
            src/gui/original_analysis_controller.cpp
            src/gui/edit/changes/free_up_space_changes.cpp
            src/gui/stick_catalogs.cpp
            tests/kept_analysis_rules_test.cpp
        )
        target_include_directories(kept_analysis_rules_test PRIVATE src tests)
        target_link_libraries(kept_analysis_rules_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_taglib Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Test)
        if(TARGET seabass_audio_qt)
            target_link_libraries(kept_analysis_rules_test PRIVATE seabass_audio_qt)
        endif()
        # One entry per group of cases (KEPT_RULES_CASE), each importing
        # only its cases' playlists: run whole it takes some 400 s, past
        # the per-test limit on slower CI machines. Each group stands on
        # its own; case 12 takes the stick's lock away and runs last in
        # its group. On the Windows test laptop (MSVC Debug), alone, 1532,
        # 1004, 1868 and 1178 s in this order, so 3600 s there (#208). On
        # miro (Linux, no optimization, 2026-12-17) under ctest -j8 they took
        # 525, 345, past 600 and 351 s; the third takes 421 to 428 s alone.
        # 600 s left too little room, and a wait that never ends says so
        # after fifteen minutes (tests/progress_wait.hpp), so 1500 s.
        if(WIN32)
            set(_seabass_kept_rules_timeout 3600)
        else()
            set(_seabass_kept_rules_timeout 1500)
        endif()
        foreach(_kept_group "1" "2,3,4,5,6,7,8,9,10,11,28" "13,14,19,20,25,27" "15,16,17,18,21,22,23,24,26,12" "29" "30")
            string(REPLACE "," "_" _kept_name "${_kept_group}")
            add_test(NAME kept_analysis_rules_test_${_kept_name} COMMAND kept_analysis_rules_test
                ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
            set_tests_properties(kept_analysis_rules_test_${_kept_name} PROPERTIES LABELS "integration"
                TIMEOUT ${_seabass_kept_rules_timeout}
                ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen;KEPT_RULES_CASE=${_kept_group}")
        endforeach()
    endif()

    # The #73 hardware round of 2026-11-13 replayed on what the stick
    # TESTSHARK held at each step (tests/fixtures/testshark_t73): the audio
    # heads and the chain checker, the 24-row proposal, save, undo and save
    # again, and the players' writes after them. One ctest per case.
    add_executable(testshark_t73_test
        src/gui/rekordbox_export_sync_controller.hpp
        src/gui/rekordbox_export_sync_controller.cpp
        src/gui/rekordbox_export_sync_list_model.hpp
        src/gui/rekordbox_export_sync_list_model.cpp
        src/gui/staged_cue_edit_controller.hpp
        src/gui/staged_cue_edit_controller.cpp
        src/gui/sync_plan_list_model.hpp
        src/gui/sync_plan_list_model.cpp
        src/gui/cue_offset_list_model.hpp
        src/gui/cue_offset_list_model.cpp
        src/gui/sync_controller.hpp
        src/gui/sync_controller.cpp
        src/gui/engine_library_creation_task.hpp
        src/gui/engine_library_creation_task.cpp
        tests/engine_chain_check.hpp
        tests/testshark_t73_test.cpp
    )
    target_include_directories(testshark_t73_test PRIVATE src tests)
    target_link_libraries(testshark_t73_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Gui
        Qt6::Concurrent Qt6::Qml Qt6::Test)
    if(TARGET seabass_taglib)
        target_link_libraries(testshark_t73_test PRIVATE seabass_taglib)
    endif()
    set(_t73_cases fixture proposal save insync replay folder reused reusedrenamed renamedparent conflictedparent deleteunderunticked deletechained deletebesiderenamed deletebesiderenamedcreate foldermovedout folderholdsown reusedpulled reusedpath kindrefused remembered leftover ownsaves renamedfoldertracks folderatoldname archivedanew answeredbackwards folderagain cutoff genremark)
    # "Copy beat grids/waveforms from rekordbox to Engine when syncing" on
    # that save: completing a created row takes its file's own sample
    # count, which only TagLib reads.
    # Sync Cue Points and Create Engine Library with the same switches:
    # the same reason.
    if(TARGET seabass_taglib)
        list(APPEND _t73_cases analysis analysisconflict cuesync create)
    endif()
    foreach(_t73_case ${_t73_cases})
        add_test(NAME testshark_t73_${_t73_case}_test COMMAND testshark_t73_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/testshark_t73 ${_t73_case})
        set_tests_properties(testshark_t73_${_t73_case}_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")
    endforeach()
    # #559: the fixture's export against a record that marks nothing, the
    # master ids rekordbox's export holds, and the chain from a Browse save
    # to an export without its additions, a Sync and the one after it. A
    # moved file and an export with its old path, tagged and untagged.
    foreach(_t73_case unmarked masterids seabassadded putback movedold movedolduntagged)
        add_test(NAME testshark_t73_${_t73_case}_test COMMAND testshark_t73_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/testshark_t73 ${_t73_case})
        set_tests_properties(testshark_t73_${_t73_case}_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")
    endforeach()

    # Cues a few milliseconds off (#121) on tests/fixtures/cue-offsets:
    # Sync Cue Points' section and its repair through the edit session.
    add_executable(cue_offset_repair_test
        tests/onelibrary_rows_apart.cpp
        src/gui/rekordbox_export_sync_controller.hpp
        src/gui/rekordbox_export_sync_controller.cpp
        src/gui/rekordbox_export_sync_list_model.hpp
        src/gui/rekordbox_export_sync_list_model.cpp
        src/gui/staged_cue_edit_controller.hpp
        src/gui/staged_cue_edit_controller.cpp
        src/gui/sync_plan_list_model.hpp
        src/gui/sync_plan_list_model.cpp
        src/gui/cue_offset_list_model.hpp
        src/gui/cue_offset_list_model.cpp
        src/gui/sync_controller.hpp
        src/gui/sync_controller.cpp
        src/gui/engine_library_creation_task.hpp
        src/gui/engine_library_creation_task.cpp
        tests/cue_offset_repair_test.cpp
    )
    target_include_directories(cue_offset_repair_test PRIVATE src tests)
    target_link_libraries(cue_offset_repair_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core
        Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Test)
    if(TARGET seabass_taglib)
        target_link_libraries(cue_offset_repair_test PRIVATE seabass_taglib)
    endif()
    foreach(_cue_offset_case classify repair unknown player loops order marked marked-undo handles mixed pairing sync
            origins origins-left-alone origins-refused origins-undo origins-shift)
        add_test(NAME cue_offset_repair_${_cue_offset_case}_test COMMAND cue_offset_repair_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/cue-offsets ${_cue_offset_case})
        set_tests_properties(cue_offset_repair_${_cue_offset_case}_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")
    endforeach()

    # Align Cue Points one cue at a time (#203) on tests/fixtures/cue-offsets:
    # a cue placed on a beat of its own grid, staged and saved.
    add_executable(cue_alignment_placement_test
        src/gui/cue_alignment_controller.hpp
        src/gui/cue_alignment_controller.cpp
        tests/cue_alignment_placement_test.cpp
    )
    target_include_directories(cue_alignment_placement_test PRIVATE src tests)
    target_link_libraries(cue_alignment_placement_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core
        Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Test)
    if(TARGET seabass_taglib)
        target_link_libraries(cue_alignment_placement_test PRIVATE seabass_taglib)
    endif()
    foreach(_placement_case points place save mixed tick refresh marked playlist)
        add_test(NAME cue_alignment_placement_${_placement_case}_test COMMAND cue_alignment_placement_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/cue-offsets ${_placement_case})
        set_tests_properties(cue_alignment_placement_${_placement_case}_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")
    endforeach()

    # A library read error on Sync Cue Points' page: the unsupported-schema
    # refusal in Seabass's words, any other error unchanged.
    add_executable(sync_unsupported_schema_test
        src/gui/rekordbox_export_sync_controller.hpp
        src/gui/rekordbox_export_sync_controller.cpp
        src/gui/rekordbox_export_sync_list_model.hpp
        src/gui/rekordbox_export_sync_list_model.cpp
        src/gui/staged_cue_edit_controller.hpp
        src/gui/staged_cue_edit_controller.cpp
        src/gui/sync_plan_list_model.hpp
        src/gui/sync_plan_list_model.cpp
        src/gui/cue_offset_list_model.hpp
        src/gui/cue_offset_list_model.cpp
        src/gui/sync_controller.hpp
        src/gui/sync_controller.cpp
        src/gui/engine_library_creation_task.hpp
        src/gui/engine_library_creation_task.cpp
        tests/sync_unsupported_schema_test.cpp
    )
    target_include_directories(sync_unsupported_schema_test PRIVATE src tests)
    target_link_libraries(sync_unsupported_schema_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core
        Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Test)
    if(TARGET seabass_taglib)
        target_link_libraries(sync_unsupported_schema_test PRIVATE seabass_taglib)
    endif()
    add_test(NAME sync_unsupported_schema_test COMMAND sync_unsupported_schema_test)
    set_tests_properties(sync_unsupported_schema_test PROPERTIES
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

    # Sync Cue Points' scan on its one weighed bar, through SyncController:
    # each stretch its count times its weight, forward only, ending at its
    # total, on the fixture, on catalogs with no track, on one format and
    # with the analysis switches off (the cue offset search's stretch).
    add_executable(sync_scan_progress_test
        src/gui/rekordbox_export_sync_controller.hpp
        src/gui/rekordbox_export_sync_controller.cpp
        src/gui/rekordbox_export_sync_list_model.hpp
        src/gui/rekordbox_export_sync_list_model.cpp
        src/gui/staged_cue_edit_controller.hpp
        src/gui/staged_cue_edit_controller.cpp
        src/gui/sync_plan_list_model.hpp
        src/gui/sync_plan_list_model.cpp
        src/gui/cue_offset_list_model.hpp
        src/gui/cue_offset_list_model.cpp
        src/gui/sync_controller.hpp
        src/gui/sync_controller.cpp
        src/gui/engine_library_creation_task.hpp
        src/gui/engine_library_creation_task.cpp
        tests/sync_scan_progress_test.cpp
    )
    target_include_directories(sync_scan_progress_test PRIVATE src tests)
    target_link_libraries(sync_scan_progress_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core
        Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Test SQLite::SQLite3)
    if(TARGET seabass_taglib)
        target_link_libraries(sync_scan_progress_test PRIVATE seabass_taglib)
    endif()
    foreach(_sync_scan_case full playlist stale wal during partial empty rekordbox engine noanalysis)
        add_test(NAME sync_scan_progress_${_sync_scan_case}_test COMMAND sync_scan_progress_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library ${_sync_scan_case})
        set_tests_properties(sync_scan_progress_${_sync_scan_case}_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")
    endforeach()

    # #181: a sync page reconnects to a new edit session put at a freed
    # one's address, on purpose (tests/reused_address.cpp replaces this
    # binary's operator new and delete to put it there).
    add_executable(session_reattach_test
        src/gui/rekordbox_export_sync_controller.hpp
        src/gui/rekordbox_export_sync_controller.cpp
        src/gui/rekordbox_export_sync_list_model.hpp
        src/gui/rekordbox_export_sync_list_model.cpp
        src/gui/staged_cue_edit_controller.hpp
        src/gui/staged_cue_edit_controller.cpp
        src/gui/sync_plan_list_model.hpp
        src/gui/sync_plan_list_model.cpp
        src/gui/cue_offset_list_model.hpp
        src/gui/cue_offset_list_model.cpp
        src/gui/sync_controller.hpp
        src/gui/sync_controller.cpp
        src/gui/engine_library_creation_task.hpp
        src/gui/engine_library_creation_task.cpp
        tests/reused_address.hpp
        tests/reused_address.cpp
        tests/session_reattach_test.cpp
    )
    target_include_directories(session_reattach_test PRIVATE src tests)
    target_link_libraries(session_reattach_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core
        Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Test)
    if(TARGET seabass_taglib)
        target_link_libraries(session_reattach_test PRIVATE seabass_taglib)
    endif()
    foreach(_session_reattach_case sync export)
        add_test(NAME session_reattach_${_session_reattach_case}_test COMMAND session_reattach_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library ${_session_reattach_case})
        set_tests_properties(session_reattach_${_session_reattach_case}_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")
    endforeach()

    # The catalog cache's prefetch worker at the end of the process: a
    # pass running then is waited for like any read, and no other starts.
    add_executable(prefetch_at_exit_test tests/prefetch_at_exit_test.cpp)
    target_include_directories(prefetch_at_exit_test PRIVATE src)
    target_link_libraries(prefetch_at_exit_test PRIVATE seabass_gui_stick_events_testing seabass_catalog_cache_testing
        seabass_core Qt6::Core Qt6::Concurrent)
    add_test(NAME prefetch_at_exit_test COMMAND prefetch_at_exit_test)

    # `seabass --metronome [file]`: what the command line says, and that
    # an option of Qt's or an unknown one is left alone.
    add_executable(metronome_arguments_test tests/metronome_arguments_test.cpp src/gui/metronome_arguments.cpp)
    target_include_directories(metronome_arguments_test PRIVATE src)
    target_link_libraries(metronome_arguments_test PRIVATE Qt6::Core)
    add_test(NAME metronome_arguments_test COMMAND metronome_arguments_test)

    # `seabass --justplay`: only the option starts the game.
    add_executable(game_arguments_test tests/game_arguments_test.cpp src/gui/game_arguments.cpp)
    target_include_directories(game_arguments_test PRIVATE src)
    target_link_libraries(game_arguments_test PRIVATE Qt6::Core)
    add_test(NAME game_arguments_test COMMAND game_arguments_test)

    # The real binary: `seabass --justplay` opens the game window and QML loads clean.
    # Through bash by name: Windows starts no .sh file by itself.
    if(SEABASS_BASH)
        add_test(NAME justplay_start_test
            COMMAND ${SEABASS_BASH} ${CMAKE_SOURCE_DIR}/tests/justplay_start_test.sh $<TARGET_FILE:seabass>)
        # The offscreen platform finds no fonts on Windows by itself, and Qt
        # crashes when asked for the name of the font it then makes up
        # (QRawFont::familyName() in interface_font.cpp).
        if(MSVC)
            set_tests_properties(justplay_start_test PROPERTIES
                ENVIRONMENT "QT_QPA_FONTDIR=$ENV{SystemRoot}/Fonts")
        endif()
    else()
        message(STATUS "bash not found: seabass --justplay is not tested by ctest")
    endif()

    add_executable(game_store_test tests/game_store_test.cpp src/gui/game_store.cpp)
    target_include_directories(game_store_test PRIVATE src)
    target_link_libraries(game_store_test PRIVATE Qt6::Core Qt6::Qml)
    add_test(NAME game_store_test COMMAND game_store_test)

    add_executable(game_waiting_job_test tests/game_waiting_job_test.cpp src/gui/waiting_job.cpp)
    target_include_directories(game_waiting_job_test PRIVATE src)
    target_link_libraries(game_waiting_job_test PRIVATE Qt6::Core Qt6::Qml)
    add_test(NAME game_waiting_job_test COMMAND game_waiting_job_test)

# Joystick / gamepad: driven through SDL3's virtual devices, headless.
if(SEABASS_HAVE_SDL3 AND TARGET Qt6::Test)
    add_executable(game_controller_test tests/game_controller_test.cpp src/gui/game_controller.cpp)
    target_include_directories(game_controller_test PRIVATE src)
    target_compile_definitions(game_controller_test PRIVATE SEABASS_HAVE_SDL3=1)
    target_link_libraries(game_controller_test PRIVATE Qt6::Core Qt6::Qml Qt6::Test SDL3::SDL3)
    add_test(NAME game_controller_test COMMAND game_controller_test)
    set_tests_properties(game_controller_test PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen;SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy")
endif()

    add_executable(chiptune_test tests/chiptune_test.cpp src/gui/chiptune.cpp)
    target_include_directories(chiptune_test PRIVATE src)
    target_link_libraries(chiptune_test PRIVATE Qt6::Core Qt6::Qml Qt6::Multimedia)
    add_test(NAME chiptune_test COMMAND chiptune_test)

    # docs/async-requests.md's seven rules, against gui::AsyncRequest.
    add_executable(async_request_test tests/async_request_test.cpp)
    target_include_directories(async_request_test PRIVATE src)
    target_link_libraries(async_request_test PRIVATE seabass_gui_stick_events_testing seabass_core Qt6::Core Qt6::Concurrent)
    add_test(NAME async_request_test COMMAND async_request_test)

    # Measuring the cue points against an m.db that stays locked is an
    # error, not a library without Engine tracks.
    add_executable(cue_alignment_locked_test
        tests/cue_alignment_locked_test.cpp
        src/gui/cue_alignment_controller.cpp
    )
    target_include_directories(cue_alignment_locked_test PRIVATE src tests)
    target_link_libraries(cue_alignment_locked_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core
        Qt6::Concurrent Qt6::Qml SQLite::SQLite3)
    add_test(NAME cue_alignment_locked_test COMMAND cue_alignment_locked_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(cue_alignment_locked_test PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    # Matching's listen pass on a scratch stick, its grids and measures
    # made up: only when asked, counted, written as it goes, kept on a
    # cancel, found again by the next scan.
    add_executable(mix_fit_controller_test
        tests/mix_fit_controller_test.cpp
        src/gui/listen_passes.cpp
        src/gui/mix_fit_controller.cpp
        src/gui/mix_fit_listen.cpp
        src/gui/analysis_resources.cpp
    )
    target_include_directories(mix_fit_controller_test PRIVATE src tests)
    target_link_libraries(mix_fit_controller_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core
        Qt6::Concurrent Qt6::Qml)
    add_test(NAME mix_fit_controller_test COMMAND mix_fit_controller_test)
    set_tests_properties(mix_fit_controller_test PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")
    # The pass on what it really reads: the grids of a fixture stick in
    # all three formats, and the real decoder over audio made from them.
    if(TARGET seabass_audio_qt)
        add_executable(mix_fit_real_sources_test
            tests/mix_fit_real_sources_test.cpp
            src/gui/listen_passes.cpp
            src/gui/mix_fit_controller.cpp
            src/gui/mix_fit_listen.cpp
            src/gui/analysis_resources.cpp
        )
        target_include_directories(mix_fit_real_sources_test PRIVATE src tests)
        target_link_libraries(mix_fit_real_sources_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_audio_qt Qt6::Core Qt6::Concurrent Qt6::Qml)
        add_test(NAME mix_fit_real_sources_test COMMAND mix_fit_real_sources_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/one_stick_two_catalogs ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library/engine)
        set_tests_properties(mix_fit_real_sources_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")
    endif()

    # A GUI-thread QObject a worker drops last is destroyed on the GUI thread.
    add_executable(main_thread_shared_test
        src/gui/qt_progress_reporter.hpp
        tests/main_thread_shared_test.cpp
    )
    target_include_directories(main_thread_shared_test PRIVATE src)
    target_link_libraries(main_thread_shared_test PRIVATE seabass_gui_stick_events_testing seabass_core Qt6::Core Qt6::Concurrent)
    add_test(NAME main_thread_shared_test COMMAND main_thread_shared_test)

    # The end of the process with a read still stuck: no static destructor
    # runs beneath it.
    add_executable(async_request_exit_test tests/async_request_exit_test.cpp)
    target_include_directories(async_request_exit_test PRIVATE src)
    target_link_libraries(async_request_exit_test PRIVATE seabass_gui_stick_events_testing seabass_core Qt6::Core Qt6::Concurrent)
    add_test(NAME async_request_exit_test COMMAND async_request_exit_test)
    # The end of the process with a cover still being made.
    add_executable(image_at_exit_test tests/image_at_exit_test.cpp)
    target_include_directories(image_at_exit_test PRIVATE src)
    target_link_libraries(image_at_exit_test PRIVATE seabass_gui_stick_events_testing seabass_core Qt6::Core Qt6::Gui
        Qt6::Qml Qt6::Quick Qt6::Concurrent)
    add_test(NAME image_at_exit_test COMMAND image_at_exit_test)

    add_executable(open_folder_test tests/open_folder_test.cpp)
    target_include_directories(open_folder_test PRIVATE src)
    target_link_libraries(open_folder_test PRIVATE seabass_gui_media_testing seabass_catalog_cache_testing seabass_core Qt6::Core Qt6::Concurrent Qt6::Qml)
    add_test(NAME open_folder_test COMMAND open_folder_test)
    # The folders with music that are open (#553): kept, closed, told to be there or not.
    add_executable(music_folders_test tests/music_folders_test.cpp)
    target_include_directories(music_folders_test PRIVATE src tests)
    target_link_libraries(music_folders_test PRIVATE seabass_gui_media_testing seabass_catalog_cache_testing seabass_core Qt6::Core Qt6::Concurrent Qt6::Qml)
    add_test(NAME music_folders_test COMMAND music_folders_test)

    # #285: a stick that does not answer does not stop the window. A stand-in for the drives' walk and
    # for a catalog's stat blocks until the test lets go; the GUI thread's timer must go on ticking.
    add_executable(media_controller_hung_stick_test tests/media_controller_hung_stick_test.cpp)
    target_include_directories(media_controller_hung_stick_test PRIVATE src tests)
    target_link_libraries(media_controller_hung_stick_test PRIVATE seabass_gui_media_testing seabass_catalog_cache_testing seabass_core Qt6::Core Qt6::Concurrent Qt6::Qml)
    add_executable(latest_answer_test tests/latest_answer_test.cpp)
    target_include_directories(latest_answer_test PRIVATE src tests)
    target_link_libraries(latest_answer_test PRIVATE seabass_core Qt6::Core Qt6::Concurrent)
    add_test(NAME latest_answer_test COMMAND latest_answer_test)

    add_test(NAME media_controller_hung_stick_test COMMAND media_controller_hung_stick_test)

    # #285 again, for the two pages that list the drives themselves: Restore a stick backup and Format a USB
    # drive. A stand-in for the walk blocks until the test lets go; refresh() must return at once.
    add_executable(drive_refresh_hung_test
        src/gui/format_usb_controller.cpp
        src/gui/restore_stick_backup_controller.cpp
        src/gui/backup_changelog_text.cpp
        tests/drive_refresh_hung_test.cpp
    )
    target_include_directories(drive_refresh_hung_test PRIVATE src tests)
    target_link_libraries(drive_refresh_hung_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent Qt6::Qml)
    add_test(NAME drive_refresh_hung_test COMMAND drive_refresh_hung_test)
    set_tests_properties(drive_refresh_hung_test PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")
    set_tests_properties(media_controller_hung_stick_test PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")
    # Case 12 waits for the model's readings to land (readingsLanded); a
    # real stick that does not answer would fail it after 20 s, so the
    # locator finds nothing here, as in every other test that runs the
    # real MediaController. The opened-folder rows are the controller's
    # own and still appear.
    set_tests_properties(open_folder_test music_folders_test PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    # The stick card badge of Sync after Rekordbox Export: the model's
    # engineUpdate and syncNeeded roles through the real MediaController
    # on a copy of the anonymized fixture opened as a folder. data() reads
    # no catalog (the cache's passes are counted), a current baseline is
    # answered without one, and the role follows refreshSyncNeeded().
    add_executable(engine_update_role_test tests/engine_update_role_test.cpp)
    target_include_directories(engine_update_role_test PRIVATE src tests)
    target_link_libraries(engine_update_role_test PRIVATE seabass_gui_media_testing seabass_catalog_cache_testing
        seabass_core SQLite::SQLite3 Qt6::Core Qt6::Concurrent Qt6::Qml)
    add_test(NAME engine_update_role_test COMMAND engine_update_role_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(engine_update_role_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    # The stick card's free-space line: the model's freeBytes and
    # totalBytes roles, and that moved free space alone is not a changed
    # stick (two roles' dataChanged, not the whole row's).
    add_executable(stick_free_space_role_test tests/stick_free_space_role_test.cpp)
    target_include_directories(stick_free_space_role_test PRIVATE src tests)
    target_link_libraries(stick_free_space_role_test PRIVATE seabass_gui_media_testing seabass_catalog_cache_testing
        seabass_core Qt6::Core Qt6::Concurrent Qt6::Qml)
    add_test(NAME stick_free_space_role_test COMMAND stick_free_space_role_test)
    # A reading made on the calling thread again shows as a hang (the
    # test opens the latch on that same thread): the timeout is its red.
    set_tests_properties(stick_free_space_role_test PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1" TIMEOUT 1200)

    add_executable(stick_backup_paths_test tests/stick_backup_paths_test.cpp)
    target_include_directories(stick_backup_paths_test PRIVATE src)
    target_link_libraries(stick_backup_paths_test PRIVATE Qt6::Core)
    add_test(NAME stick_backup_paths_test COMMAND stick_backup_paths_test)

    add_executable(backup_changelog_text_test
        src/gui/backup_changelog_text.cpp
        tests/backup_changelog_text_test.cpp
    )
    target_link_libraries(backup_changelog_text_test PRIVATE seabass_core_testing)
    target_include_directories(backup_changelog_text_test PRIVATE src)
    target_link_libraries(backup_changelog_text_test PRIVATE Qt6::Core ZLIB::ZLIB)
    add_test(NAME backup_changelog_text_test COMMAND backup_changelog_text_test)

    # The restore page's proposal list, on its own: staging is kept per
    # proposal, so two stick tracks matched to one stored track stage and
    # unstage apart, and each row says what a restore writes and where.
    add_executable(metadata_restore_proposal_model_test
        src/gui/metadata_restore_proposal_model.cpp
        tests/metadata_restore_proposal_model_test.cpp
    )
    target_include_directories(metadata_restore_proposal_model_test PRIVATE src)
    target_link_libraries(metadata_restore_proposal_model_test PRIVATE seabass_core Qt6::Core Qt6::Qml)
    add_test(NAME metadata_restore_proposal_model_test COMMAND metadata_restore_proposal_model_test)

    # Sync Cue Points' list, on its own: decisions before the tracks ready
    # to sync, a search that narrows both without losing a tick, and each
    # row counting its cues the way the page shows them.
    add_executable(sync_plan_list_model_test
        src/gui/sync_plan_list_model.cpp
        tests/sync_plan_list_model_test.cpp
    )
    target_include_directories(sync_plan_list_model_test PRIVATE src)
    target_link_libraries(sync_plan_list_model_test PRIVATE seabass_core Qt6::Core Qt6::Qml)
    add_test(NAME sync_plan_list_model_test COMMAND sync_plan_list_model_test)

    # #234: the inline note's count on the two sync pages: the tracks whose
    # plan used startCuesOverEngine, as each controller exposes it, with
    # "Ignore cues at 0:00" on (N) and off (0).
    add_executable(start_cue_over_engine_count_test
        src/gui/rekordbox_export_sync_controller.hpp
        src/gui/rekordbox_export_sync_controller.cpp
        src/gui/rekordbox_export_sync_list_model.hpp
        src/gui/rekordbox_export_sync_list_model.cpp
        src/gui/staged_cue_edit_controller.hpp
        src/gui/staged_cue_edit_controller.cpp
        src/gui/sync_plan_list_model.hpp
        src/gui/sync_plan_list_model.cpp
        src/gui/cue_offset_list_model.hpp
        src/gui/cue_offset_list_model.cpp
        src/gui/sync_controller.hpp
        src/gui/sync_controller.cpp
        src/gui/engine_library_creation_task.hpp
        src/gui/engine_library_creation_task.cpp
        tests/start_cue_over_engine_count_test.cpp
    )
    target_include_directories(start_cue_over_engine_count_test PRIVATE src tests)
    target_link_libraries(start_cue_over_engine_count_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core
        Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Test)
    if(TARGET seabass_taglib)
        target_link_libraries(start_cue_over_engine_count_test PRIVATE seabass_taglib)
    endif()
    add_test(NAME start_cue_over_engine_count_test COMMAND start_cue_over_engine_count_test)
    set_tests_properties(start_cue_over_engine_count_test PROPERTIES
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

    add_executable(format_write_session_test tests/format_write_session_test.cpp)
    target_include_directories(format_write_session_test PRIVATE src)
    target_link_libraries(format_write_session_test PRIVATE seabass_edit Qt6::Core)
    add_test(NAME format_write_session_test COMMAND format_write_session_test)

    # Where a save keeps the copies it takes of what it changes (#401).
    add_executable(save_checkpoint_folder_test tests/save_checkpoint_folder_test.cpp)
    target_include_directories(save_checkpoint_folder_test PRIVATE src tests)
    target_link_libraries(save_checkpoint_folder_test PRIVATE seabass_edit Qt6::Core)
    add_test(NAME save_checkpoint_folder_test COMMAND save_checkpoint_folder_test)

    # A library file another program has open while it is replaced (#271).
    add_executable(open_file_replace_test tests/open_file_replace_test.cpp)
    target_include_directories(open_file_replace_test PRIVATE src tests)
    target_link_libraries(open_file_replace_test PRIVATE seabass_edit Qt6::Core)
    target_compile_definitions(open_file_replace_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME open_file_replace_test COMMAND open_file_replace_test)
    # Another program writes while Seabass waits, tenths of a second apart:
    # a loaded shared runner can't promise that.
    set_tests_properties(open_file_replace_test PROPERTIES LABELS timing)

    # A save that succeeds although another program wrote a library while it
    # waited: said, no log of Seabass's left beside it, Undo asks (#514).
    add_executable(save_changed_by_others_test tests/save_changed_by_others_test.cpp tests/onelibrary_sql_apart.cpp)
    target_include_directories(save_changed_by_others_test PRIVATE src tests)
    target_compile_definitions(save_changed_by_others_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(save_changed_by_others_test PRIVATE seabass_edit Qt6::Core DjInterop SQLite::SQLite3)
    add_test(NAME save_changed_by_others_test COMMAND save_changed_by_others_test)
    set_tests_properties(save_changed_by_others_test PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    # SleepInhibitor: one system inhibitor however many operations overlap,
    # and, on a machine with logind, the real one listed while it is held.
    add_executable(sleep_inhibitor_test tests/sleep_inhibitor_test.cpp)
    target_include_directories(sleep_inhibitor_test PRIVATE src)
    target_link_libraries(sleep_inhibitor_test PRIVATE seabass_edit Qt6::Core)
    if(TARGET Qt6::DBus)
        target_link_libraries(sleep_inhibitor_test PRIVATE Qt6::DBus)
    endif()
    add_test(NAME sleep_inhibitor_test COMMAND sleep_inhibitor_test)

    # Every task that writes a stick or makes a backup keeps the system
    # awake. Read from the controller sources, like the decline test above:
    # the controllers live in the GUI executable, with no library to test.
    add_executable(sleep_inhibit_wiring_test tests/sleep_inhibit_wiring_test.cpp)
    target_compile_definitions(sleep_inhibit_wiring_test PRIVATE
        SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME sleep_inhibit_wiring_test COMMAND sleep_inhibit_wiring_test)

    # Drives one staged change against a real encrypted OneLibrary
    # database, which is the point of seabass_edit being its own target.
    # ZLIB and dl for the same reason onelibrary_cue_writer_test needs
    # them: SQLCipher is loaded at runtime.
    add_executable(restore_metadata_change_test tests/restore_metadata_change_test.cpp)
    target_include_directories(restore_metadata_change_test PRIVATE src)
    target_compile_definitions(restore_metadata_change_test PRIVATE
        SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(restore_metadata_change_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(restore_metadata_change_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME restore_metadata_change_test COMMAND restore_metadata_change_test)

    add_executable(remove_junk_cue_change_test tests/remove_junk_cue_change_test.cpp)
    target_include_directories(remove_junk_cue_change_test PRIVATE src)
    target_link_libraries(remove_junk_cue_change_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(remove_junk_cue_change_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME remove_junk_cue_change_test COMMAND remove_junk_cue_change_test)

    add_executable(merge_cues_change_test tests/merge_cues_change_test.cpp)
    target_include_directories(merge_cues_change_test PRIVATE src)
    target_compile_definitions(merge_cues_change_test PRIVATE
        SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(merge_cues_change_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(merge_cues_change_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME merge_cues_change_test COMMAND merge_cues_change_test)

    add_executable(failed_change_rollback_test tests/failed_change_rollback_test.cpp)
    target_include_directories(failed_change_rollback_test PRIVATE src tests)
    target_link_libraries(failed_change_rollback_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(failed_change_rollback_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME failed_change_rollback_test COMMAND failed_change_rollback_test)

    # The same rollback cut off after every file step, on plain and encrypted
    # databases: no cut reads as a mix of two states (#418).
    add_executable(rollback_cut_off_test tests/rollback_cut_off_test.cpp)
    target_include_directories(rollback_cut_off_test PRIVATE src tests)
    target_link_libraries(rollback_cut_off_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(rollback_cut_off_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME rollback_cut_off_test COMMAND rollback_cut_off_test)
    set_tests_properties(rollback_cut_off_test PROPERTIES TIMEOUT 1200)

    # Library Health's Remove of a file an interrupted import left, and
    # its Undo, through the save loop.
    add_executable(remove_import_leftover_change_test tests/remove_import_leftover_change_test.cpp)
    target_include_directories(remove_import_leftover_change_test PRIVATE src tests)
    target_link_libraries(remove_import_leftover_change_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(remove_import_leftover_change_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME remove_import_leftover_change_test COMMAND remove_import_leftover_change_test)

    # Clean Up's removal of the files no library uses (#385), through the save
    # loop, on a copy of the fixture's rekordbox tree.
    add_executable(remove_unused_files_change_test tests/remove_unused_files_change_test.cpp)
    target_include_directories(remove_unused_files_change_test PRIVATE src tests)
    target_link_libraries(remove_unused_files_change_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(remove_unused_files_change_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME remove_unused_files_change_test COMMAND remove_unused_files_change_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)

    # #103: a moved file put back (and the move undone, and rolled back
    # with a failed save), and the catalogs pointed at it instead, on a
    # copy of the fixture.
    add_executable(moved_file_change_test tests/moved_file_change_test.cpp)
    target_include_directories(moved_file_change_test PRIVATE src tests)
    target_link_libraries(moved_file_change_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(moved_file_change_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME moved_file_change_test COMMAND moved_file_change_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    if(WIN32)
        # 935 to 989 s in an MSVC Debug build on a two-core laptop with two
        # tests beside it (2026-11-21, processor at full speed): past the
        # rig's 900 s without anything failing.
        set_tests_properties(moved_file_change_test PROPERTIES TIMEOUT 2400)
    else()
        # 240 s of CI's 300 on a slow runner (2026-12-28).
        set_tests_properties(moved_file_change_test PROPERTIES TIMEOUT 1200)
    endif()

    # #501: the libraries pointed at a moved file get the name the stick
    # stores. On a Mac also on disk images the script makes and removes.
    add_executable(relink_stored_names_test tests/relink_stored_names_test.cpp)
    target_include_directories(relink_stored_names_test PRIVATE src tests)
    target_link_libraries(relink_stored_names_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(relink_stored_names_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME relink_stored_names_test COMMAND relink_stored_names_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    if(APPLE)
        foreach(volume exfat fat32)
            add_test(NAME relink_stored_names_${volume}_test
                COMMAND ${CMAKE_SOURCE_DIR}/tests/macos_on_volume.sh ${volume} $<TARGET_FILE:relink_stored_names_test>
                    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
        endforeach()
    endif()

    # #501: accents stored another way, put right by one save. Not on a Mac,
    # where the two spellings are one file on the disk the test runs on.
    if(NOT APPLE)
        add_executable(respell_accents_save_test tests/respell_accents_save_test.cpp)
        target_include_directories(respell_accents_save_test PRIVATE src tests)
        target_link_libraries(respell_accents_save_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
        if(NOT WIN32)
            target_link_libraries(respell_accents_save_test PRIVATE ${CMAKE_DL_LIBS})
        endif()
        add_test(NAME respell_accents_save_test COMMAND respell_accents_save_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    endif()

    # #478: accented names on FAT32 and exFAT, on a disk image the script makes
    # and removes. macOS only: the behaviour is its filesystem drivers'.
    if(APPLE)
        add_executable(name_forms_volume_test tests/name_forms_volume_test.cpp)
        target_include_directories(name_forms_volume_test PRIVATE src tests)
        target_link_libraries(name_forms_volume_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB ${CMAKE_DL_LIBS})
        foreach(volume exfat fat32)
            add_test(NAME name_forms_${volume}_test
                COMMAND ${CMAKE_SOURCE_DIR}/tests/macos_on_volume.sh ${volume} $<TARGET_FILE:name_forms_volume_test>)
        endforeach()
        add_executable(twin_names_volume_test tests/twin_names_volume_test.cpp)
        target_include_directories(twin_names_volume_test PRIVATE src tests)
        target_link_libraries(twin_names_volume_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB ${CMAKE_DL_LIBS})
        foreach(volume exfat fat32)
            add_test(NAME twin_names_${volume}_test
                COMMAND ${CMAKE_SOURCE_DIR}/tests/macos_on_volume.sh ${volume} --foreign-names $<TARGET_FILE:twin_names_volume_test>)
        endforeach()
        # #486, #487: what a stick backup and a restore make of those names.
        add_executable(backup_names_volume_test tests/backup_names_volume_test.cpp)
        target_include_directories(backup_names_volume_test PRIVATE src tests)
        target_link_libraries(backup_names_volume_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB ${CMAKE_DL_LIBS})
        foreach(volume exfat fat32)
            add_test(NAME backup_names_${volume}_test
                COMMAND ${CMAKE_SOURCE_DIR}/tests/macos_on_volume.sh ${volume} --foreign-names $<TARGET_FILE:backup_names_volume_test>)
        endforeach()
    endif()

    # #105: a track's rating and comment edited in Browse, written into
    # all three catalogs of a copy of the fixture, undone and rolled back.
    add_executable(track_field_edit_change_test tests/track_field_edit_change_test.cpp)
    target_include_directories(track_field_edit_change_test PRIVATE src tests)
    target_link_libraries(track_field_edit_change_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(track_field_edit_change_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME track_field_edit_change_test COMMAND track_field_edit_change_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/one_stick_two_catalogs)
    # The slowest test of the C++ suite: 80-90 s here (Linux Debug), 133 s
    # on Invent's Linux runner on a quiet morning, 157 s on Tumbleweed's.
    # On 2026-11-25 a busy runner ran the whole suite 2.7 times slower
    # (mirror_failure_fails_the_change_test 58 -> 256 s) and this one was
    # stopped at the default 300 s in its case 15 of 18: slow, not hung.
    set_tests_properties(track_field_edit_change_test PROPERTIES TIMEOUT 900)

    # #105: what Metadata Restore offers once the OneLibrary reader reads
    # rating and comment, against what it offered before.
    add_executable(metadata_restore_onelibrary_fields_test tests/metadata_restore_onelibrary_fields_test.cpp)
    target_include_directories(metadata_restore_onelibrary_fields_test PRIVATE src tests)
    target_link_libraries(metadata_restore_onelibrary_fields_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(metadata_restore_onelibrary_fields_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME metadata_restore_onelibrary_fields_test COMMAND metadata_restore_onelibrary_fields_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/one_stick_two_catalogs)

    add_executable(restore_backups_change_test tests/restore_backups_change_test.cpp)
    target_include_directories(restore_backups_change_test PRIVATE src tests)
    target_link_libraries(restore_backups_change_test PRIVATE seabass_edit Qt6::Core SQLite::SQLite3 ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(restore_backups_change_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME restore_backups_change_test COMMAND restore_backups_change_test)
    # About 300 s on KDE's runners, where CI's own limit is 300.
    set_tests_properties(restore_backups_change_test PROPERTIES TIMEOUT 1200)

    add_executable(add_cue_mirror_failure_test tests/add_cue_mirror_failure_test.cpp)
    target_include_directories(add_cue_mirror_failure_test PRIVATE src)
    target_compile_definitions(add_cue_mirror_failure_test PRIVATE
        SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(add_cue_mirror_failure_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(add_cue_mirror_failure_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME add_cue_mirror_failure_test COMMAND add_cue_mirror_failure_test)

    # A cue neither Pioneer writer can store is left out, and the save log
    # names the track once, with how many and why.
    add_executable(cues_left_out_log_test tests/cues_left_out_log_test.cpp)
    target_include_directories(cues_left_out_log_test PRIVATE src tests)
    target_compile_definitions(cues_left_out_log_test PRIVATE
        SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(cues_left_out_log_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(cues_left_out_log_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME cues_left_out_log_test COMMAND cues_left_out_log_test)

    # #50: a GUI save's Engine cue writer takes a file's lead-in from the
    # stick's checked metadata cache, the reader's answer, so a cue the
    # save did not touch is written back where it was.
    add_executable(engine_save_lead_in_test tests/engine_save_lead_in_test.cpp)
    target_include_directories(engine_save_lead_in_test PRIVATE src tests)
    target_link_libraries(engine_save_lead_in_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(engine_save_lead_in_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME engine_save_lead_in_test COMMAND engine_save_lead_in_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/mp3-lead-in)

    # #422: Add Cue starts from a pad a pulled player left in m.db's -wal
    # alone, not from the rows the catalog cache held. See the test's header.
    add_executable(catalog_cache_wal_save_test tests/catalog_cache_wal_save_test.cpp)
    target_include_directories(catalog_cache_wal_save_test PRIVATE src tests)
    target_link_libraries(catalog_cache_wal_save_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(catalog_cache_wal_save_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME catalog_cache_wal_save_test COMMAND catalog_cache_wal_save_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/mp3-lead-in)

    # #107: one Engine row with a damaged blob is skipped, with a note,
    # and the rest of the save lands. See the test's own header.
    add_executable(engine_damaged_blob_save_test tests/engine_damaged_blob_save_test.cpp)
    target_include_directories(engine_damaged_blob_save_test PRIVATE src tests)
    target_link_libraries(engine_damaged_blob_save_test PRIVATE seabass_edit Qt6::Core DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(engine_damaged_blob_save_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME engine_damaged_blob_save_test COMMAND engine_damaged_blob_save_test ${CMAKE_SOURCE_DIR}/tests/fixtures)
    set_tests_properties(engine_damaged_blob_save_test PROPERTIES TIMEOUT 300)

    # #433: Engine cues at the row's sample rate or its file's, never at a
    # guess. See the test's own header.
    add_executable(engine_cue_rate_test tests/engine_cue_rate_test.cpp)
    target_include_directories(engine_cue_rate_test PRIVATE src tests)
    target_compile_definitions(engine_cue_rate_test PRIVATE SEABASS_CLI="$<TARGET_FILE:seabass-cli>"
        SEABASS_AUDIO_FIXTURES="${CMAKE_SOURCE_DIR}/tests/fixtures")
    add_dependencies(engine_cue_rate_test seabass-cli)
    target_link_libraries(engine_cue_rate_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(engine_cue_rate_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME engine_cue_rate_test COMMAND engine_cue_rate_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    # 25 s alone; near 300 s under a full -j8 run on a busy machine.
    set_tests_properties(engine_cue_rate_test PROPERTIES TIMEOUT 600)

    add_executable(copy_cues_mirror_test tests/copy_cues_mirror_test.cpp)
    target_include_directories(copy_cues_mirror_test PRIVATE src)
    target_compile_definitions(copy_cues_mirror_test PRIVATE
        SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(copy_cues_mirror_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(copy_cues_mirror_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME copy_cues_mirror_test COMMAND copy_cues_mirror_test)

    # #308: the readers of the libraries on a stick whose folder is gone return at once.
    add_executable(pulled_readers_test tests/pulled_readers_test.cpp)
    target_include_directories(pulled_readers_test PRIVATE src tests)
    target_compile_definitions(pulled_readers_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(pulled_readers_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(pulled_readers_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME pulled_readers_test COMMAND pulled_readers_test)

    # Cues moved between copies of one song land on the sound they marked:
    # Cues on Duplicate Copies and Clean Up end to end on a scratch Engine
    # library made of pairs from tests/fixtures/alignment, every written
    # cue checked against the decoded file.
    if(TARGET seabass_audio_qt)
        add_executable(alignment_cue_lands_test tests/alignment_cue_lands_test.cpp)
        target_include_directories(alignment_cue_lands_test PRIVATE src tests)
        target_link_libraries(alignment_cue_lands_test PRIVATE seabass_edit seabass_audio_qt DjInterop Qt6::Core ZLIB::ZLIB)
        if(NOT WIN32)
            target_link_libraries(alignment_cue_lands_test PRIVATE ${CMAKE_DL_LIBS})
        endif()
        add_test(NAME alignment_cue_lands_test COMMAND alignment_cue_lands_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/alignment)
        set_tests_properties(alignment_cue_lands_test PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 900)
    endif()

    add_executable(save_backup_discard_under_lock_test tests/save_backup_discard_under_lock_test.cpp)
    target_include_directories(save_backup_discard_under_lock_test PRIVATE src)
    target_compile_definitions(save_backup_discard_under_lock_test PRIVATE
        SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(save_backup_discard_under_lock_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(save_backup_discard_under_lock_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME save_backup_discard_under_lock_test COMMAND save_backup_discard_under_lock_test)

    # SaveContext's records on a scratch stick: one archive per label per
    # save, what a failed or discarded backup leaves, space release, and
    # the finish hooks.
    add_executable(save_context_archive_test tests/save_context_archive_test.cpp)
    target_include_directories(save_context_archive_test PRIVATE src)
    target_link_libraries(save_context_archive_test PRIVATE seabass_edit Qt6::Core)
    add_test(NAME save_context_archive_test COMMAND save_context_archive_test)

    add_executable(junk_cue_mirror_failure_test tests/junk_cue_mirror_failure_test.cpp)
    target_include_directories(junk_cue_mirror_failure_test PRIVATE src)
    target_compile_definitions(junk_cue_mirror_failure_test PRIVATE
        SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(junk_cue_mirror_failure_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(junk_cue_mirror_failure_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME junk_cue_mirror_failure_test COMMAND junk_cue_mirror_failure_test)

    # Each change's cue write on a stick copy where one file has two
    # OneLibrary rows naming different analysis files: only the rows the
    # change means are written. One ctest per case.
    add_executable(onelibrary_row_writes_test tests/onelibrary_row_writes_test.cpp)
    target_include_directories(onelibrary_row_writes_test PRIVATE src tests)
    target_compile_definitions(onelibrary_row_writes_test PRIVATE
        SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}" SEABASS_CLI="$<TARGET_FILE:seabass-cli>")
    target_link_libraries(onelibrary_row_writes_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(onelibrary_row_writes_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_dependencies(onelibrary_row_writes_test seabass-cli)
    set(_onelibrary_row_write_cases writer-entry writer-lookups writer-sharing-files
        writer-other-spelling align-no-path align-spellings align-device-spellings
        align-sibling-table merge-cues-spellings remove-junk-mirror remove-junk-own
        add-cue-mirror add-cue-own add-cue-another-song repair-own adapter-own merge-cues-mirror
        repair-device restore-metadata-device cleanup-survivor cleanup-strays removal-spellings sync-device sync-device-spellings sync-own sync-twins sync-onelibrary-only
        sync-rows-unknown cli-sync cli-scan cli-scan-spellings cli-scan-damaged)
    foreach(_case IN LISTS _onelibrary_row_write_cases)
        add_test(NAME onelibrary_row_writes_${_case} COMMAND onelibrary_row_writes_test ${_case})
    endforeach()

    # Where the DJ first put every cue (#192): the rule, the record's file,
    # and each path that moves cues writing it, on a copy of
    # tests/fixtures/cue-offsets. One ctest per case.
    add_executable(cue_origins_test tests/cue_origins_test.cpp)
    target_include_directories(cue_origins_test PRIVATE src tests)
    target_compile_definitions(cue_origins_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
        SEABASS_CLI="$<TARGET_FILE:seabass-cli>")
    add_dependencies(cue_origins_test seabass-cli)
    target_link_libraries(cue_origins_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(cue_origins_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    foreach(_case first-wins before-by-dat dj-look backed-up-lines kept-lines player-edit unmoved file korean-old-key korean-old-key-undo align-rekordbox align-engine continue-only align-onelibrary
        read-back align-refused align-damaged align-unreadable shard put-back-rekordbox put-back-engine
        put-back-moved-since sync-records sync-skip copy-cues-records copy-cues-skip merge-cues-records
        damaged-add-cue damaged-copy-cues damaged-merge-cues damaged-junk-cue damaged-cleanup damaged-ext damaged-onelibrary damaged-cleanup-secondary
        undo-after-left-alone missing-still-fails start-cues-now
        repair-records restore-metadata-records restore-metadata-onelibrary-records restore-metadata-skip
        cleanup-records cli-sync codec-name put-back-name keyless-refused cli-sync-write-fails memory-inserted cli-sync-engine-half settle-rekordbox settle-onelibrary settle-unreadable file-with write-whole aside-hooks
        cli-sync-start-cue-rekordbox cli-sync-start-cue-onelibrary
        keeps-on-align keeps-on-put-back keeps-on-sync keeps-on-cue-offset keeps-on-copy-cues keeps-on-merge-cues
        keeps-on-repair keeps-on-restore-metadata keeps-on-cleanup keeps-engine-cues keeps-memory-step
        put-back-lost-name put-back-keeps-dj-name put-back-engine-label
        writer-rules legacy-memory-order flac-seek-data ahead-order replaced-cue add-cue-name
        first-on-align first-on-put-back first-on-sync first-on-cue-offset first-on-copy-cues first-on-merge-cues
        first-on-repair first-on-restore-metadata first-on-cleanup first-engine-align first-engine-put-back
        first-engine-sync first-engine-copy-cues first-engine-merge-cues first-engine-restore-metadata
        first-engine-repair)
        add_test(NAME cue_origins_${_case} COMMAND cue_origins_test ${_case})
    endforeach()

    # A track whose analysis file is damaged between the page's read and
    # Save: each change of the look before Save leaves it alone and says
    # the file is damaged, not that its cues changed or are gone.
    add_executable(damage_wording_test tests/damage_wording_test.cpp)
    target_include_directories(damage_wording_test PRIVATE src tests)
    target_compile_definitions(damage_wording_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(damage_wording_test PRIVATE seabass_edit Qt6::Core SQLite::SQLite3)
    foreach(_case copy-cues-onelibrary copy-cues-onelibrary-ext-gone copy-cues-engine-row-gone restore-metadata-onelibrary repair-onelibrary
        cleanup-onelibrary cleanup-onelibrary-damaged-at-scan cleanup-copy-names-another-file
        sync-onelibrary sync-export-onelibrary sync-from-onelibrary align-onelibrary
        align-onelibrary-files-gone)
        add_test(NAME damage_wording_${_case} COMMAND damage_wording_test ${_case})
    endforeach()

    # Bug #424: a change staged before the stick was pulled must not write
    # old cue rows over a cue the player added meanwhile. The exportsync case
    # drives RekordboxExportSyncController, so its sources are built in.
    add_executable(stale_cues_after_return_test
        src/gui/rekordbox_export_sync_controller.hpp
        src/gui/rekordbox_export_sync_controller.cpp
        src/gui/rekordbox_export_sync_list_model.hpp
        src/gui/rekordbox_export_sync_list_model.cpp
        src/gui/staged_cue_edit_controller.hpp
        src/gui/staged_cue_edit_controller.cpp
        src/gui/stick_catalogs.hpp
        src/gui/stick_catalogs.cpp
        src/gui/sync_plan_list_model.hpp
        src/gui/sync_plan_list_model.cpp
        tests/stale_cues_after_return_test.cpp)
    target_include_directories(stale_cues_after_return_test PRIVATE src tests)
    target_compile_definitions(stale_cues_after_return_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(stale_cues_after_return_test PRIVATE seabass_gui_edit_session_testing seabass_edit
        Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Test ZLIB::ZLIB SQLite::SQLite3)
    if(TARGET seabass_taglib)
        target_link_libraries(stale_cues_after_return_test PRIVATE seabass_taglib)
    endif()
    if(NOT WIN32)
        target_link_libraries(stale_cues_after_return_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    foreach(_case copies cleanup metadata control rating samesave unreadable looped twin consistency untouched exportanswer
                  exportsync exportall)
        add_test(NAME stale_cues_after_return_${_case}
                 COMMAND stale_cues_after_return_test ${_case} ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
        set_tests_properties(stale_cues_after_return_${_case} PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")
    endforeach()

    # Bug #466: Clean Up keeping a copy whose export.pdb and OneLibrary rows
    # share one analysis file writes both libraries one union of cues.
    add_executable(cleanup_shared_analysis_file_test
        src/gui/stick_catalogs.hpp
        src/gui/stick_catalogs.cpp
        tests/cleanup_shared_analysis_file_test.cpp)
    target_include_directories(cleanup_shared_analysis_file_test PRIVATE src tests)
    target_compile_definitions(cleanup_shared_analysis_file_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(cleanup_shared_analysis_file_test PRIVATE seabass_gui_edit_session_testing seabass_edit
        Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml ZLIB::ZLIB SQLite::SQLite3)
    if(TARGET seabass_taglib)
        target_link_libraries(cleanup_shared_analysis_file_test PRIVATE seabass_taglib)
    endif()
    if(NOT WIN32)
        target_link_libraries(cleanup_shared_analysis_file_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    foreach(_case three two apart apartb shifted pad untold)
        add_test(NAME cleanup_shared_analysis_file_${_case} COMMAND cleanup_shared_analysis_file_test ${_case})
        set_tests_properties(cleanup_shared_analysis_file_${_case} PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")
    endforeach()

    # Bug #464: Clean Up removing a copy OneLibrary does not list gives the
    # kept copy's OneLibrary row its cues, and tempo, key, cover where none.
    add_executable(cleanup_onelibrary_kept_row_test
        src/gui/stick_catalogs.hpp
        src/gui/stick_catalogs.cpp
        tests/cleanup_onelibrary_kept_row_test.cpp)
    target_include_directories(cleanup_onelibrary_kept_row_test PRIVATE src tests)
    target_compile_definitions(cleanup_onelibrary_kept_row_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(cleanup_onelibrary_kept_row_test PRIVATE seabass_gui_edit_session_testing seabass_edit
        Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml ZLIB::ZLIB SQLite::SQLite3)
    if(TARGET seabass_taglib)
        target_link_libraries(cleanup_onelibrary_kept_row_test PRIVATE seabass_taglib)
    endif()
    if(NOT WIN32)
        target_link_libraries(cleanup_onelibrary_kept_row_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    foreach(_case cues enginepage fields tempo engine strangekey spelling badrow listed undo unlisted)
        add_test(NAME cleanup_onelibrary_kept_row_${_case} COMMAND cleanup_onelibrary_kept_row_test ${_case})
        set_tests_properties(cleanup_onelibrary_kept_row_${_case} PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")
    endforeach()

    # Bug #625: Clean Up and Library Health's repair move a removed row's My
    # Tags in exportExt.pdb too. Bug #638: a deleted track's go with it.
    add_executable(moved_tag_links_test tests/moved_tag_links_test.cpp)
    target_include_directories(moved_tag_links_test PRIVATE src tests)
    target_compile_definitions(moved_tag_links_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(moved_tag_links_test PRIVATE seabass_gui_edit_session_testing seabass_edit
        Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml ZLIB::ZLIB SQLite::SQLite3)
    if(TARGET seabass_taglib)
        target_link_libraries(moved_tag_links_test PRIVATE seabass_taglib)
    endif()
    if(NOT WIN32)
        target_link_libraries(moved_tag_links_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    foreach(_case bytes chain strict only both two untagged damaged undo cancelled failed repair commit changed
            removed order delete several firstgone kept back mixed unread)
        add_test(NAME moved_tag_links_${_case} COMMAND moved_tag_links_test ${_case})
        set_tests_properties(moved_tag_links_${_case} PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")
    endforeach()

    add_executable(playlist_edit_import_new_test
        src/gui/playlist_edit_controller.hpp
        src/gui/playlist_edit_controller.cpp
        src/gui/edit/track_delete_plan.cpp
        src/gui/stick_catalogs.cpp
        tests/playlist_edit_import_new_test.cpp
    )
    target_include_directories(playlist_edit_import_new_test PRIVATE src tests)
    target_link_libraries(playlist_edit_import_new_test PRIVATE seabass_gui_edit_session_testing seabass_edit
        seabass_taglib Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Test)
    add_test(NAME playlist_edit_import_new_test COMMAND playlist_edit_import_new_test)
    set_tests_properties(playlist_edit_import_new_test PROPERTIES
        LABELS integration
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

    add_executable(playlist_edit_batch_test
        src/gui/playlist_edit_controller.hpp
        src/gui/playlist_edit_controller.cpp
        src/gui/edit/track_delete_plan.cpp
        src/gui/stick_catalogs.cpp
        src/gui/track_edit_controller.hpp
        src/gui/track_edit_controller.cpp
        tests/playlist_edit_batch_test.cpp
    )
    target_include_directories(playlist_edit_batch_test PRIVATE src tests)
    target_link_libraries(playlist_edit_batch_test PRIVATE seabass_gui_edit_session_testing seabass_edit
        seabass_taglib DjInterop ZLIB::ZLIB SQLite::SQLite3 Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Test)
    if(NOT WIN32)
        target_link_libraries(playlist_edit_batch_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME playlist_edit_batch_test COMMAND playlist_edit_batch_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/pdb_playlist_tree ${CMAKE_SOURCE_DIR}/tests/fixtures/onelibrary_playlist_tree)
    set_tests_properties(playlist_edit_batch_test PROPERTIES
        LABELS integration
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")

    add_executable(align_playlist_change_test tests/align_playlist_change_test.cpp)
    target_include_directories(align_playlist_change_test PRIVATE src tests)
    target_link_libraries(align_playlist_change_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(align_playlist_change_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME align_playlist_change_test COMMAND align_playlist_change_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/pdb_playlist_tree ${CMAKE_SOURCE_DIR}/tests/fixtures/onelibrary_playlist_tree)
    # #421: the playlist in different folders.
    add_test(NAME align_playlist_moved_test COMMAND align_playlist_change_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/pdb_playlist_tree ${CMAKE_SOURCE_DIR}/tests/fixtures/onelibrary_playlist_tree moved)
    # The states of #411 in four parts, side by side, and the folder moved
    # and renamed back and forth in them.
    foreach(part RANGE 3)
        add_test(NAME align_playlist_states_test_${part} COMMAND align_playlist_change_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/pdb_playlist_tree ${CMAKE_SOURCE_DIR}/tests/fixtures/onelibrary_playlist_tree
            states ${part} 4)
        # 253 to 280 s of CI's 300 on a slow runner (2026-12-28).
        set_tests_properties(align_playlist_states_test_${part} PROPERTIES TIMEOUT 1200)
        add_test(NAME align_playlist_folders_test_${part} COMMAND align_playlist_change_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/pdb_playlist_tree ${CMAKE_SOURCE_DIR}/tests/fixtures/onelibrary_playlist_tree
            folders ${part} 4)
        # What a conflict says to do, done, in every state (#420).
        add_test(NAME align_playlist_advice_test_${part} COMMAND align_playlist_change_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/pdb_playlist_tree ${CMAKE_SOURCE_DIR}/tests/fixtures/onelibrary_playlist_tree
            advice ${part} 4)
    endforeach()

    # Sync after Rekordbox Export's changes, each through the save loop on a
    # copy of the anonymized fixture, with Undo. OwnedChange first: the
    # session refuses the bare pair of another page's changes and takes
    # them wrapped.
    add_executable(owned_change_test tests/owned_change_test.cpp)
    target_include_directories(owned_change_test PRIVATE src tests)
    target_link_libraries(owned_change_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Test
        ZLIB::ZLIB DjInterop SQLite::SQLite3)
    add_test(NAME owned_change_test COMMAND owned_change_test ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(owned_change_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    # The rekordbox baseline the page's save records after its commit, and
    # the origin ledger every other save keeps in it, with Undo.
    add_executable(record_rekordbox_baseline_change_test tests/record_rekordbox_baseline_change_test.cpp)
    target_include_directories(record_rekordbox_baseline_change_test PRIVATE src tests)
    target_link_libraries(record_rekordbox_baseline_change_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop
        SQLite::SQLite3)
    add_test(NAME record_rekordbox_baseline_change_test COMMAND record_rekordbox_baseline_change_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(record_rekordbox_baseline_change_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    # #476: a stick backup restored over a younger Sync after Rekordbox
    # Export record. Sync then asks as with no record (a rating, a cue, a
    # playlist); a failed music file still takes the record away, and a
    # backup without a database leaves it.
    add_executable(restore_rekordbox_record_test
        src/gui/rekordbox_export_sync_controller.hpp
        src/gui/rekordbox_export_sync_controller.cpp
        src/gui/rekordbox_export_sync_list_model.hpp
        src/gui/rekordbox_export_sync_list_model.cpp
        src/gui/staged_cue_edit_controller.hpp
        src/gui/staged_cue_edit_controller.cpp
        src/gui/sync_plan_list_model.hpp
        src/gui/sync_plan_list_model.cpp
        tests/restore_rekordbox_record_test.cpp
    )
    target_include_directories(restore_rekordbox_record_test PRIVATE src tests)
    target_link_libraries(restore_rekordbox_record_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core
        Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Test)
    add_test(NAME restore_rekordbox_record_test COMMAND restore_rekordbox_record_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(restore_rekordbox_record_test PROPERTIES LABELS "integration" TIMEOUT 900
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")
    if(WIN32)
        # Measured on a laptop: 507 s on NTFS, 1145 s on FAT32 and 1259 to
        # 1409 s on exFAT with the processor at 95 %; 912 s on NTFS and
        # 1980 s on FAT32 with it at 26 %.
        set_tests_properties(restore_rekordbox_record_test PROPERTIES TIMEOUT 3600)
    endif()

    # #368 S3: the genres a save hands its record writers, read back after
    # the commit (gui/edit/genres_after_commit.hpp).
    add_executable(genres_after_commit_test tests/genres_after_commit_test.cpp)
    target_include_directories(genres_after_commit_test PRIVATE src tests)
    target_link_libraries(genres_after_commit_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop
        SQLite::SQLite3)
    add_test(NAME genres_after_commit_test COMMAND genres_after_commit_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(genres_after_commit_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    add_executable(rekordbox_baseline_ledger_test tests/rekordbox_baseline_ledger_test.cpp)
    target_include_directories(rekordbox_baseline_ledger_test PRIVATE src tests)
    target_link_libraries(rekordbox_baseline_ledger_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop
        SQLite::SQLite3)
    add_test(NAME rekordbox_baseline_ledger_test COMMAND rekordbox_baseline_ledger_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(rekordbox_baseline_ledger_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    # The WAV's rate is read through TagLib, as the page reads it, when
    # the build has it (seabass_edit carries seabass_taglib then).
    add_executable(add_engine_track_change_test tests/add_engine_track_change_test.cpp)
    target_include_directories(add_engine_track_change_test PRIVATE src tests)
    target_link_libraries(add_engine_track_change_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    add_test(NAME add_engine_track_change_test COMMAND add_engine_track_change_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(add_engine_track_change_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    add_executable(artwork_repair_left_rows_test tests/artwork_repair_left_rows_test.cpp)
    target_include_directories(artwork_repair_left_rows_test PRIVATE src tests)
    target_link_libraries(artwork_repair_left_rows_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    add_test(NAME artwork_repair_left_rows_test COMMAND artwork_repair_left_rows_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(artwork_repair_left_rows_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    add_executable(artwork_repair_not_read_whole_test tests/artwork_repair_not_read_whole_test.cpp)
    target_include_directories(artwork_repair_not_read_whole_test PRIVATE src tests)
    target_link_libraries(artwork_repair_not_read_whole_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    add_test(NAME artwork_repair_not_read_whole_test COMMAND artwork_repair_not_read_whole_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(artwork_repair_not_read_whole_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    add_executable(stick_speed_answer_test tests/stick_speed_answer_test.cpp)
    target_include_directories(stick_speed_answer_test PRIVATE src tests)
    target_link_libraries(stick_speed_answer_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent
        Qt6::Qml Qt6::Test)
    add_test(NAME stick_speed_answer_test COMMAND stick_speed_answer_test)

    add_executable(stick_write_errors_test tests/stick_write_errors_test.cpp)
    target_include_directories(stick_write_errors_test PRIVATE src tests)
    target_link_libraries(stick_write_errors_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent
        Qt6::Qml Qt6::Test)
    add_test(NAME stick_write_errors_test COMMAND stick_write_errors_test)

    # #470: saves on a stick that is nearly full. The full stick is made up
    # here; tests/full_stick_save_docker.sh runs the same on a real one.
    add_executable(full_stick_save_test
        src/gui/edit/changes/free_up_space_changes.cpp
        src/gui/stick_catalogs.cpp
        tests/full_stick_save_test.cpp
    )
    target_include_directories(full_stick_save_test PRIVATE src tests)
    target_link_libraries(full_stick_save_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core Qt6::Concurrent
        Qt6::Qml Qt6::Test ZLIB::ZLIB DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(full_stick_save_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME full_stick_save_test COMMAND full_stick_save_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/one_stick_two_catalogs)
    # Some twenty whole saves and undos.
    set_tests_properties(full_stick_save_test PROPERTIES
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1" TIMEOUT 1200)

    add_executable(artwork_repair_flush_count_test tests/artwork_repair_flush_count_test.cpp)
    target_include_directories(artwork_repair_flush_count_test PRIVATE src tests)
    target_link_libraries(artwork_repair_flush_count_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    add_test(NAME artwork_repair_flush_count_test COMMAND artwork_repair_flush_count_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(artwork_repair_flush_count_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    add_executable(scratch_database_vfs_test tests/scratch_database_vfs_test.cpp)
    target_include_directories(scratch_database_vfs_test PRIVATE src tests)
    target_link_libraries(scratch_database_vfs_test PRIVATE seabass_edit Qt6::Core SQLite::SQLite3)
    add_test(NAME scratch_database_vfs_test COMMAND scratch_database_vfs_test)

    add_executable(analysis_folder_move_test tests/analysis_folder_move_test.cpp tests/onelibrary_sql_apart.cpp)
    target_include_directories(analysis_folder_move_test PRIVATE src tests)
    target_link_libraries(analysis_folder_move_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    add_test(NAME analysis_folder_move_test COMMAND analysis_folder_move_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(analysis_folder_move_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    add_executable(import_track_change_test tests/import_track_change_test.cpp)
    target_include_directories(import_track_change_test PRIVATE src tests)
    target_link_libraries(import_track_change_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    add_test(NAME import_track_change_test COMMAND import_track_change_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(import_track_change_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    # #494: a stick pulled while a track is taken where it is.
    add_executable(import_in_place_pulled_test tests/import_in_place_pulled_test.cpp)
    target_include_directories(import_in_place_pulled_test PRIVATE src tests)
    target_link_libraries(import_in_place_pulled_test PRIVATE seabass_gui_edit_session_testing seabass_edit Qt6::Core
        Qt6::Concurrent Qt6::Qml Qt6::Test ZLIB::ZLIB DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(import_in_place_pulled_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME import_in_place_pulled_test COMMAND import_in_place_pulled_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(import_in_place_pulled_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    # #494: the libraries get the names the stick stores, not the ones a Mac
    # lists. On a Mac also on disk images the script makes and removes.
    if(TARGET seabass_taglib)
        add_executable(import_stored_names_test tests/import_stored_names_test.cpp
            src/gui/edit/track_import_prepare.cpp src/gui/stick_catalogs.cpp)
        target_include_directories(import_stored_names_test PRIVATE src tests)
        target_link_libraries(import_stored_names_test PRIVATE seabass_edit seabass_taglib Qt6::Core Qt6::Gui
            ZLIB::ZLIB DjInterop SQLite::SQLite3)
        if(NOT WIN32)
            target_link_libraries(import_stored_names_test PRIVATE ${CMAKE_DL_LIBS})
        endif()
        add_test(NAME import_stored_names_test COMMAND import_stored_names_test)
        set_tests_properties(import_stored_names_test PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")
        if(APPLE)
            foreach(volume exfat fat32)
                add_test(NAME import_stored_names_${volume}_test
                    COMMAND ${CMAKE_SOURCE_DIR}/tests/macos_on_volume.sh ${volume} $<TARGET_FILE:import_stored_names_test>)
            endforeach()
        endif()
    endif()

    # Empty libraries on a stick without one (#367), and an import into them.
    add_executable(empty_libraries_test tests/empty_libraries_test.cpp)
    target_include_directories(empty_libraries_test PRIVATE src tests)
    target_link_libraries(empty_libraries_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    add_test(NAME empty_libraries_test COMMAND empty_libraries_test)
    set_tests_properties(empty_libraries_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    add_executable(import_held_rows_test tests/import_held_rows_test.cpp)
    target_include_directories(import_held_rows_test PRIVATE src tests)
    target_link_libraries(import_held_rows_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    add_test(NAME import_held_rows_test COMMAND import_held_rows_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(import_held_rows_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    add_executable(held_playlist_saves_test tests/held_playlist_saves_test.cpp)
    target_include_directories(held_playlist_saves_test PRIVATE src tests)
    target_link_libraries(held_playlist_saves_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(held_playlist_saves_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME held_playlist_saves_test COMMAND held_playlist_saves_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library ${CMAKE_SOURCE_DIR}/tests/fixtures/pdb_playlist_tree
        ${CMAKE_SOURCE_DIR}/tests/fixtures/onelibrary_playlist_tree)
    set_tests_properties(held_playlist_saves_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    # Engine's write session plans for every change of a save that writes
    # m.db: a save of Add Cue changes, with and without a scratch copy.
    add_executable(engine_write_session_hint_test tests/engine_write_session_hint_test.cpp)
    target_include_directories(engine_write_session_hint_test PRIVATE src tests)
    target_link_libraries(engine_write_session_hint_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    add_test(NAME engine_write_session_hint_test COMMAND engine_write_session_hint_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(engine_write_session_hint_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    add_executable(track_import_staging_test tests/track_import_staging_test.cpp)
    target_include_directories(track_import_staging_test PRIVATE src tests)
    target_link_libraries(track_import_staging_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    add_test(NAME track_import_staging_test COMMAND track_import_staging_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(track_import_staging_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    add_executable(remove_engine_track_change_test tests/remove_engine_track_change_test.cpp)
    target_include_directories(remove_engine_track_change_test PRIVATE src tests)
    target_link_libraries(remove_engine_track_change_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    add_test(NAME remove_engine_track_change_test COMMAND remove_engine_track_change_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(remove_engine_track_change_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    add_executable(engine_playlist_changes_test tests/engine_playlist_changes_test.cpp)
    target_include_directories(engine_playlist_changes_test PRIVATE src tests)
    target_link_libraries(engine_playlist_changes_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    add_test(NAME engine_playlist_changes_test COMMAND engine_playlist_changes_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(engine_playlist_changes_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    add_executable(engine_tag_tree_change_test tests/engine_tag_tree_change_test.cpp)
    target_include_directories(engine_tag_tree_change_test PRIVATE src tests)
    target_link_libraries(engine_tag_tree_change_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    add_test(NAME engine_tag_tree_change_test COMMAND engine_tag_tree_change_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(engine_tag_tree_change_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    add_executable(engine_tag_staging_test tests/engine_tag_staging_test.cpp)
    target_include_directories(engine_tag_staging_test PRIVATE src tests)
    target_link_libraries(engine_tag_staging_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    add_test(NAME engine_tag_staging_test COMMAND engine_tag_staging_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(engine_tag_staging_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    # A save's own reads of the library it writes see what it wrote, with
    # m.db in WAL mode and a read copy made before (#110), in place and
    # through a scratch copy.
    add_executable(engine_save_reads_live_test tests/engine_save_reads_live_test.cpp)
    target_include_directories(engine_save_reads_live_test PRIVATE src tests)
    target_link_libraries(engine_save_reads_live_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    add_test(NAME engine_save_reads_live_test COMMAND engine_save_reads_live_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(engine_save_reads_live_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    add_executable(engine_membership_change_test tests/engine_membership_change_test.cpp)
    target_include_directories(engine_membership_change_test PRIVATE src tests)
    target_link_libraries(engine_membership_change_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    add_test(NAME engine_membership_change_test COMMAND engine_membership_change_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(engine_membership_change_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    add_executable(playlist_edit_changes_test tests/playlist_edit_changes_test.cpp)
    target_include_directories(playlist_edit_changes_test PRIVATE src tests)
    target_link_libraries(playlist_edit_changes_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(playlist_edit_changes_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME playlist_edit_changes_test COMMAND playlist_edit_changes_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/pdb_playlist_tree ${CMAKE_SOURCE_DIR}/tests/fixtures/onelibrary_playlist_tree)

    # Moving a playlist or folder and creating a folder, read back from all
    # three libraries with their own readers after every save.
    add_executable(playlist_move_test tests/playlist_move_test.cpp)
    target_include_directories(playlist_move_test PRIVATE src tests)
    target_link_libraries(playlist_move_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(playlist_move_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME playlist_move_test COMMAND playlist_move_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/pdb_playlist_tree ${CMAKE_SOURCE_DIR}/tests/fixtures/onelibrary_playlist_tree)

    # Putting a folder's playlists in the order Browse shows (#384), read
    # back from all three libraries after every save.
    add_executable(playlist_reorder_test tests/playlist_reorder_test.cpp)
    target_include_directories(playlist_reorder_test PRIVATE src tests)
    target_link_libraries(playlist_reorder_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(playlist_reorder_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME playlist_reorder_test COMMAND playlist_reorder_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/pdb_playlist_tree ${CMAKE_SOURCE_DIR}/tests/fixtures/onelibrary_playlist_tree)

    # Delete Tracks finds each library's rows at Save the way the plan read
    # them: rows stored out of normal form, in two letter cases, and a
    # stand-in library gaining the file, on a copy of a real stick.
    add_executable(delete_tracks_spelling_test tests/delete_tracks_spelling_test.cpp src/gui/stick_catalogs.cpp)
    target_include_directories(delete_tracks_spelling_test PRIVATE src tests)
    target_link_libraries(delete_tracks_spelling_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(delete_tracks_spelling_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME delete_tracks_spelling_test COMMAND delete_tracks_spelling_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(delete_tracks_spelling_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    # Browse's "Delete from Stick...": one track, in playlists, out of all
    # three libraries through the save loop, and back.
    add_executable(delete_track_from_stick_test
        src/gui/cleanup_controller.cpp
        src/gui/edit/changes/free_up_space_changes.cpp
        src/gui/edit/track_delete_plan.cpp
        src/gui/stick_catalogs.cpp
        tests/delete_track_from_stick_test.cpp
    )
    target_include_directories(delete_track_from_stick_test PRIVATE src tests)
    target_link_libraries(delete_track_from_stick_test PRIVATE seabass_gui_edit_session_testing seabass_edit
        Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Test ZLIB::ZLIB DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(delete_track_from_stick_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME delete_track_from_stick_test COMMAND delete_track_from_stick_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(delete_track_from_stick_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1" TIMEOUT 1200)

    # #479: Browse's edits where a row may mean either of two files.
    add_executable(twin_edits_test src/gui/stick_catalogs.cpp src/gui/track_edit_controller.hpp
        src/gui/track_edit_controller.cpp tests/twin_edits_test.cpp)
    target_include_directories(twin_edits_test PRIVATE src tests)
    target_link_libraries(twin_edits_test PRIVATE seabass_gui_edit_session_testing seabass_edit
        Qt6::Core Qt6::Concurrent Qt6::Qml Qt6::Test ZLIB::ZLIB DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(twin_edits_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME twin_edits_test COMMAND twin_edits_test ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(twin_edits_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1" TIMEOUT 900)

    # What Browse reads before it asks to delete one track, and each
    # reason it refuses for.
    add_executable(track_delete_plan_test tests/track_delete_plan_test.cpp src/gui/edit/track_delete_plan.cpp
        src/gui/stick_catalogs.cpp)
    target_include_directories(track_delete_plan_test PRIVATE src tests)
    target_link_libraries(track_delete_plan_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(track_delete_plan_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME track_delete_plan_test COMMAND track_delete_plan_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(track_delete_plan_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    # #347: a playlist exported from one copy of the fixture stick to
    # another, saved, and read back in all three libraries, then undone.
    add_executable(playlist_export_test tests/playlist_export_test.cpp
        src/gui/edit/playlist_export_prepare.cpp src/gui/stick_catalogs.cpp)
    target_include_directories(playlist_export_test PRIVATE src tests)
    target_link_libraries(playlist_export_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(playlist_export_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME playlist_export_test COMMAND playlist_export_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(playlist_export_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    # #348: two sticks read whole, and what the main one has otherwise.
    add_executable(sticks_compared_test tests/sticks_compared_test.cpp
        src/gui/edit/sticks_compared.cpp src/gui/stick_catalogs.cpp)
    target_include_directories(sticks_compared_test PRIVATE src tests)
    target_link_libraries(sticks_compared_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(sticks_compared_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME sticks_compared_test COMMAND sticks_compared_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(sticks_compared_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    # What its page shows of a comparison.
    add_executable(backup_update_overview_test tests/backup_update_overview_test.cpp)
    target_include_directories(backup_update_overview_test PRIVATE src tests)
    target_link_libraries(backup_update_overview_test PRIVATE seabass_edit)
    add_test(NAME backup_update_overview_test COMMAND backup_update_overview_test)

    # And what tells one beat grid or waveform from another there.
    add_executable(analysis_digests_test tests/analysis_digests_test.cpp)
    target_include_directories(analysis_digests_test PRIVATE src tests)
    target_link_libraries(analysis_digests_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(analysis_digests_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME analysis_digests_test COMMAND analysis_digests_test)
    set_tests_properties(analysis_digests_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    # #347: the rules the export decides by, without a stick.
    add_executable(playlist_export_rules_test tests/playlist_export_rules_test.cpp
        src/gui/edit/playlist_export_prepare.cpp src/gui/stick_catalogs.cpp)
    target_include_directories(playlist_export_rules_test PRIVATE src tests)
    target_link_libraries(playlist_export_rules_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(playlist_export_rules_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME playlist_export_rules_test COMMAND playlist_export_rules_test)

    # #152: every staged change finds a file's export.pdb and Engine rows
    # the way the readers list them, on a copy of a real stick.
    add_executable(keyed_row_lookup_test tests/keyed_row_lookup_test.cpp)
    target_include_directories(keyed_row_lookup_test PRIVATE src tests)
    target_link_libraries(keyed_row_lookup_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB DjInterop SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(keyed_row_lookup_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME keyed_row_lookup_test COMMAND keyed_row_lookup_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
    set_tests_properties(keyed_row_lookup_test PROPERTIES LABELS "integration"
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

    add_executable(level_cue_table_change_test tests/level_cue_table_change_test.cpp)
    target_include_directories(level_cue_table_change_test PRIVATE src tests)
    target_link_libraries(level_cue_table_change_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(level_cue_table_change_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME level_cue_table_change_test COMMAND level_cue_table_change_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)

    # A OneLibrary cue save keeps each cue's cue_id and so its hot cue bank
    # links, and says so when a linked cue goes (#452).
    add_executable(onelibrary_cue_bank_links_test tests/onelibrary_cue_bank_links_test.cpp)
    target_include_directories(onelibrary_cue_bank_links_test PRIVATE src tests)
    target_link_libraries(onelibrary_cue_bank_links_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(onelibrary_cue_bank_links_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    foreach(_case IN ITEMS writer memory microseconds swapped loop-flag colours orphan-link two-rows)
        add_test(NAME onelibrary_cue_bank_links_${_case} COMMAND onelibrary_cue_bank_links_test ${_case})
    endforeach()
    add_test(NAME onelibrary_cue_bank_links_save COMMAND onelibrary_cue_bank_links_test save
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)

    add_executable(mirror_failure_fails_the_change_test tests/mirror_failure_fails_the_change_test.cpp)
    target_include_directories(mirror_failure_fails_the_change_test PRIVATE src)
    target_compile_definitions(mirror_failure_fails_the_change_test PRIVATE
        SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(mirror_failure_fails_the_change_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(mirror_failure_fails_the_change_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME mirror_failure_fails_the_change_test COMMAND mirror_failure_fails_the_change_test)
    if(WIN32)
        # An MSVC Debug build takes 416 s for this test alone on a two-core
        # laptop (2026-11-07) and went past the rig's 900 s with six tests
        # running and the virus scanner reading along (Round 15). A limit
        # of its own, which ctest's --timeout does not override, so that a
        # slow machine is a slow test and not a failed one.
        set_tests_properties(mirror_failure_fails_the_change_test PROPERTIES TIMEOUT 2400)
    else()
        # 69 to 136 s as a rule, past CI's 300 on a slow runner (2026-12-28).
        set_tests_properties(mirror_failure_fails_the_change_test PROPERTIES TIMEOUT 1200)
    endif()

    add_executable(playlist_titles_read_test tests/playlist_titles_read_test.cpp)
    target_include_directories(playlist_titles_read_test PRIVATE src)
    target_compile_definitions(playlist_titles_read_test PRIVATE
        SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(playlist_titles_read_test PRIVATE seabass_core Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(playlist_titles_read_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME playlist_titles_read_test COMMAND playlist_titles_read_test)

    add_executable(catalog_digest_test tests/catalog_digest_test.cpp)
    target_include_directories(catalog_digest_test PRIVATE src)
    target_compile_definitions(catalog_digest_test PRIVATE
        SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(catalog_digest_test PRIVATE seabass_core Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(catalog_digest_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME catalog_digest_test COMMAND catalog_digest_test)

    add_executable(pending_deletion_unreadable_test tests/pending_deletion_unreadable_test.cpp)
    target_include_directories(pending_deletion_unreadable_test PRIVATE src)
    target_link_libraries(pending_deletion_unreadable_test PRIVATE seabass_core Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(pending_deletion_unreadable_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME pending_deletion_unreadable_test COMMAND pending_deletion_unreadable_test)

    add_executable(backup_unreadable_file_test tests/backup_unreadable_file_test.cpp)
    target_include_directories(backup_unreadable_file_test PRIVATE src)
    target_link_libraries(backup_unreadable_file_test PRIVATE seabass_core Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(backup_unreadable_file_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME backup_unreadable_file_test COMMAND backup_unreadable_file_test)

    add_executable(damage_filesystem_test tests/damage_filesystem_test.cpp src/cli/damage_filesystem.cpp
        src/cli/console.cpp)
    target_include_directories(damage_filesystem_test PRIVATE src)
    target_link_libraries(damage_filesystem_test PRIVATE seabass_core Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(damage_filesystem_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    # The committed FAT32 volume is under the source tree, and the tools
    # are the ones found above (see SEABASS_REQUIRE_FAT_TOOLS), as absolute
    # paths and empty where there is none. Baked in rather than looked up
    # on PATH when the test runs: that lookup is what used to turn into an
    # exit 77 on a machine with /usr/sbin off PATH.
    set(_seabass_mkfs_fat "")
    set(_seabass_fsck_fat "")
    set(_seabass_mcopy "")
    if(MKFS_FAT_EXECUTABLE)
        set(_seabass_mkfs_fat "${MKFS_FAT_EXECUTABLE}")
    endif()
    if(FSCK_FAT_EXECUTABLE)
        set(_seabass_fsck_fat "${FSCK_FAT_EXECUTABLE}")
    endif()
    if(MCOPY_EXECUTABLE)
        set(_seabass_mcopy "${MCOPY_EXECUTABLE}")
    endif()
    target_compile_definitions(damage_filesystem_test PRIVATE
        SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
        SEABASS_CONFIGURED_MKFS_FAT="${_seabass_mkfs_fat}"
        SEABASS_CONFIGURED_FSCK_FAT="${_seabass_fsck_fat}"
        SEABASS_CONFIGURED_MCOPY="${_seabass_mcopy}"
    )
    # Not on Windows at all: it runs mkfs.fat, fsck.fat and mcopy through
    # a POSIX shell, which std::system() there does not have, and the
    # command is itself Linux-only (see its own "On macOS and Windows"
    # message, and the rig's H1, left out on Windows for the same reason).
    # Built everywhere, registered where it can run.
    #
    # No SKIP_RETURN_CODE: the committed volume is always there, so there
    # is no legitimate reason for this test to do anything but run.
    if(NOT WIN32)
        add_test(NAME damage_filesystem_test COMMAND damage_filesystem_test)
    endif()
    # Taking the right to look away is what makes exists() fail: search
    # permission off a directory on POSIX, deny ACEs on Windows (see the
    # test's lockOut()). It does nothing as root or on a filesystem that
    # ignores the mode; the test says so and exits 77 rather than
    # reporting a pass it did not earn.
    set_tests_properties(pending_deletion_unreadable_test PROPERTIES SKIP_RETURN_CODE 77)
    set_tests_properties(backup_unreadable_file_test PROPERTIES SKIP_RETURN_CODE 77)

    # #14: syncing a track Device Library Plus does not list must not fail
    # the save. Sync wrote the mirror inline rather than through
    # mirrorCuesOrExplain(), so OneLibraryRowMissing read as a failure.
    add_executable(sync_mirror_claim_test tests/sync_mirror_claim_test.cpp)
    target_include_directories(sync_mirror_claim_test PRIVATE src)
    target_compile_definitions(sync_mirror_claim_test PRIVATE
        SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(sync_mirror_claim_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(sync_mirror_claim_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME sync_mirror_claim_test COMMAND sync_mirror_claim_test)

    # #335: a pad a Sync creates in rekordbox that rekordbox did not have
    # gets Engine's cue name and colour with it; a pad rekordbox already has
    # keeps its own name.
    add_executable(sync_new_pad_names_test tests/sync_new_pad_names_test.cpp)
    target_include_directories(sync_new_pad_names_test PRIVATE src)
    target_compile_definitions(sync_new_pad_names_test PRIVATE
        SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(sync_new_pad_names_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(sync_new_pad_names_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME sync_new_pad_names_test COMMAND sync_new_pad_names_test)

    add_executable(onelibrary_wal_checkpoint_test tests/onelibrary_wal_checkpoint_test.cpp)
    target_include_directories(onelibrary_wal_checkpoint_test PRIVATE src)
    target_compile_definitions(onelibrary_wal_checkpoint_test PRIVATE
        SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(onelibrary_wal_checkpoint_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(onelibrary_wal_checkpoint_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME onelibrary_wal_checkpoint_test COMMAND onelibrary_wal_checkpoint_test)

    # The key Seabass derives for a OneLibrary database against the
    # passphrase rekordbox and the players open it with.
    add_executable(onelibrary_key_test tests/onelibrary_key_test.cpp)
    target_include_directories(onelibrary_key_test PRIVATE src tests)
    target_compile_definitions(onelibrary_key_test PRIVATE
        SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(onelibrary_key_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(onelibrary_key_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME onelibrary_key_test COMMAND onelibrary_key_test)

    # A OneLibrary cue write lands in the analysis file first (#59); a
    # change that then fails must put that file back too.
    add_executable(onelibrary_cue_file_backup_test tests/onelibrary_cue_file_backup_test.cpp)
    target_include_directories(onelibrary_cue_file_backup_test PRIVATE src tests)
    target_compile_definitions(onelibrary_cue_file_backup_test PRIVATE
        SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(onelibrary_cue_file_backup_test PRIVATE seabass_edit Qt6::Core ZLIB::ZLIB)
    if(NOT WIN32)
        target_link_libraries(onelibrary_cue_file_backup_test PRIVATE ${CMAKE_DL_LIBS})
    endif()
    add_test(NAME onelibrary_cue_file_backup_test COMMAND onelibrary_cue_file_backup_test)
    set_tests_properties(onelibrary_cue_file_backup_test PROPERTIES LABELS "integration")
endif()

add_executable(rekordbox_process_detector_test
    src/infrastructure/system/rekordbox_process_detector.cpp
    tests/rekordbox_process_detector_test.cpp
)
target_include_directories(rekordbox_process_detector_test PRIVATE src)
add_test(NAME rekordbox_process_detector_test COMMAND rekordbox_process_detector_test)
# The test forks a child called "Engine DJ"; a save in any test running
# alongside would be refused by the write guard that looks for that name.
set_tests_properties(rekordbox_process_detector_test PROPERTIES RUN_SERIAL TRUE)

add_executable(rekordbox_settings_test
    src/infrastructure/rekordbox/rekordbox_settings_fields.cpp
    src/infrastructure/rekordbox/rekordbox_settings_reader.cpp
    src/infrastructure/rekordbox/rekordbox_settings_writer.cpp
    tests/rekordbox_settings_test.cpp
)
target_link_libraries(rekordbox_settings_test PRIVATE seabass_core_testing)
target_include_directories(rekordbox_settings_test PRIVATE src)
add_test(NAME rekordbox_settings_test COMMAND rekordbox_settings_test)

# --- stick performance: the pure scoring model, and the two probes against
# real (scratch) files ---

add_executable(stick_performance_test
    src/infrastructure/local/stick_performance_history.cpp
    tests/stick_performance_test.cpp
)
target_link_libraries(stick_performance_test PRIVATE seabass_core_testing)
target_include_directories(stick_performance_test PRIVATE src)
target_link_libraries(stick_performance_test PRIVATE storageprobe)
add_test(NAME stick_performance_test COMMAND stick_performance_test)

add_executable(stick_performance_probe_test
    src/infrastructure/local/stick_performance_history.cpp
    tests/stick_performance_probe_test.cpp
)
target_link_libraries(stick_performance_probe_test PRIVATE seabass_core_testing)
target_include_directories(stick_performance_probe_test PRIVATE src)
target_link_libraries(stick_performance_probe_test PRIVATE storageprobe)
add_test(NAME stick_performance_probe_test COMMAND stick_performance_probe_test)

add_executable(stick_write_speed_test
    src/infrastructure/local/stick_write_speed_history.cpp
    tests/stick_write_speed_test.cpp
)
target_link_libraries(stick_write_speed_test PRIVATE seabass_core_testing)
target_include_directories(stick_write_speed_test PRIVATE src)
add_test(NAME stick_write_speed_test COMMAND stick_write_speed_test)

add_executable(stick_speed_advice_test tests/stick_speed_advice_test.cpp)
target_link_libraries(stick_speed_advice_test PRIVATE seabass_core_testing)
target_include_directories(stick_speed_advice_test PRIVATE src)
add_test(NAME stick_speed_advice_test COMMAND stick_speed_advice_test)

add_executable(stick_speed_series_test tests/stick_speed_series_test.cpp)
target_link_libraries(stick_speed_series_test PRIVATE seabass_core_testing)
target_include_directories(stick_speed_series_test PRIVATE src)
add_test(NAME stick_speed_series_test COMMAND stick_speed_series_test)

# Both probes against a real stick; skips itself unless SEABASS_LIVE_STICK
# (and, for the write half, SEABASS_LIVE_WRITE=1) is set.
add_executable(stick_performance_live_test
    tests/stick_performance_live_test.cpp
)
target_link_libraries(stick_performance_live_test PRIVATE seabass_core_testing)
target_include_directories(stick_performance_live_test PRIVATE src)
target_link_libraries(stick_performance_live_test PRIVATE storageprobe)
add_test(NAME stick_performance_live_test COMMAND stick_performance_live_test)

add_executable(local_cue_store_test
    src/infrastructure/compression/zlib_compressor.cpp
    src/infrastructure/local/local_cue_store.cpp
    tests/local_cue_store_test.cpp
)
target_link_libraries(local_cue_store_test PRIVATE seabass_core_testing)
target_include_directories(local_cue_store_test PRIVATE src)
target_link_libraries(local_cue_store_test PRIVATE SQLite::SQLite3 ZLIB::ZLIB)
add_test(NAME local_cue_store_test COMMAND local_cue_store_test)

add_executable(pdb_append_playlist_entries_test tests/pdb_append_playlist_entries_test.cpp)
target_link_libraries(pdb_append_playlist_entries_test PRIVATE seabass_core_testing rekordbox_format ZLIB::ZLIB)
target_include_directories(pdb_append_playlist_entries_test PRIVATE src tests)
add_test(NAME pdb_append_playlist_entries_test COMMAND pdb_append_playlist_entries_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/one_stick_two_catalogs/rekordbox/rekordbox/export.pdb
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library/rekordbox/rekordbox/export.pdb
    ${CMAKE_SOURCE_DIR}/tests/fixtures/pdb_new_page)

add_executable(pdb_track_comment_test tests/pdb_track_comment_test.cpp)
target_link_libraries(pdb_track_comment_test PRIVATE seabass_core seabass_core_testing rekordbox_format ZLIB::ZLIB)
target_include_directories(pdb_track_comment_test PRIVATE src tests)
add_test(NAME pdb_track_comment_test COMMAND pdb_track_comment_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/one_stick_two_catalogs/rekordbox/rekordbox/export.pdb
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library/rekordbox/rekordbox/export.pdb
    ${CMAKE_SOURCE_DIR}/tests/fixtures/testshark_t73/stick/PIONEER/rekordbox/export.pdb
    ${CMAKE_SOURCE_DIR}/tests/fixtures/cue-offsets/stick/PIONEER/rekordbox/export.pdb)

add_executable(pdb_playlist_tree_test tests/pdb_playlist_tree_test.cpp)
target_link_libraries(pdb_playlist_tree_test PRIVATE seabass_core seabass_core_testing rekordbox_format ZLIB::ZLIB)
target_include_directories(pdb_playlist_tree_test PRIVATE src tests)
add_test(NAME pdb_playlist_tree_test COMMAND pdb_playlist_tree_test ${CMAKE_SOURCE_DIR}/tests/fixtures/pdb_playlist_tree)

add_executable(pdb_row_writer_test
    tests/pdb_row_writer_test.cpp
)
target_link_libraries(pdb_row_writer_test PRIVATE seabass_core_testing)
target_include_directories(pdb_row_writer_test PRIVATE src)
target_link_libraries(pdb_row_writer_test PRIVATE rekordbox_format ZLIB::ZLIB)
add_test(NAME pdb_row_writer_test COMMAND pdb_row_writer_test)

# Uses the committed real-library fixture rather than a synthetic .pdb:
# the staleness guard compares the whole file's bytes, so exercising it
# against a real 1.5MB export.pdb is closer to what it actually protects
# than a hand-built two-page buffer would be. SEABASS_SOURCE_DIR is how
# it finds that fixture, same as the corpus runner below.
add_executable(pdb_deleted_rows_test
    tests/pdb_deleted_rows_test.cpp
)
target_link_libraries(pdb_deleted_rows_test PRIVATE seabass_core rekordbox_format ZLIB::ZLIB)
target_include_directories(pdb_deleted_rows_test PRIVATE src)
target_compile_definitions(pdb_deleted_rows_test PRIVATE
    SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME pdb_deleted_rows_test COMMAND pdb_deleted_rows_test)

add_executable(pdb_row_writer_staleness_test
    tests/pdb_row_writer_staleness_test.cpp
)
target_link_libraries(pdb_row_writer_staleness_test PRIVATE seabass_core_testing)
target_include_directories(pdb_row_writer_staleness_test PRIVATE src)
target_link_libraries(pdb_row_writer_staleness_test PRIVATE rekordbox_format ZLIB::ZLIB)
target_compile_definitions(pdb_row_writer_staleness_test PRIVATE
    SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME pdb_row_writer_staleness_test COMMAND pdb_row_writer_staleness_test)

add_executable(pdb_row_writer_string_test
    tests/pdb_row_writer_string_test.cpp
)
target_link_libraries(pdb_row_writer_string_test PRIVATE seabass_core_testing)
target_include_directories(pdb_row_writer_string_test PRIVATE src)
target_link_libraries(pdb_row_writer_string_test PRIVATE rekordbox_format ZLIB::ZLIB)
add_test(NAME pdb_row_writer_string_test COMMAND pdb_row_writer_string_test)

add_executable(rekordbox_library_anonymizer_test tests/rekordbox_library_anonymizer_test.cpp)
target_include_directories(rekordbox_library_anonymizer_test PRIVATE src)
# Reads tests/fixtures/exportExt.pdb: the exportExt cases need a real one,
# because a synthetic pdb cannot show a scrub that works.
target_compile_definitions(rekordbox_library_anonymizer_test PRIVATE
    SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(rekordbox_library_anonymizer_test PRIVATE seabass_core)
add_test(NAME rekordbox_library_anonymizer_test COMMAND rekordbox_library_anonymizer_test)

add_executable(rekordbox_cleanup_writer_test
    src/infrastructure/rekordbox/rekordbox_cleanup_writer.cpp
    tests/rekordbox_cleanup_writer_test.cpp
)
target_link_libraries(rekordbox_cleanup_writer_test PRIVATE seabass_core_testing)
target_include_directories(rekordbox_cleanup_writer_test PRIVATE src)
target_link_libraries(rekordbox_cleanup_writer_test PRIVATE rekordbox_format ZLIB::ZLIB)
add_test(NAME rekordbox_cleanup_writer_test COMMAND rekordbox_cleanup_writer_test)

# The four targets below build libdjinterop_engine_reader.cpp or
# libdjinterop_engine_anonymizer.cpp directly (not through seabass_core,
# which already gets sqlite3.h from the amalgamation source/include it
# adds for itself in the WIN32 branch above -- PRIVATE, so it does not
# reach these). Both files #include <sqlite3.h> straight, with nothing
# here to satisfy it except SQLite::SQLite3's own include path. That
# worked anyway under MinGW/MSYS2 purely by accident: GCC's ucrt64
# toolchain always searches its own prefix's include/ by default, so
# .../ucrt64/include/sqlite3.h resolved with no -I naming it. MSVC has
# no equivalent implicit search path, and fails outright without this.
add_executable(libdjinterop_engine_library_creator_test
    tests/libdjinterop_engine_library_creator_test.cpp
)
target_link_libraries(libdjinterop_engine_library_creator_test PRIVATE seabass_core_testing)
target_include_directories(libdjinterop_engine_library_creator_test PRIVATE src)
target_link_libraries(libdjinterop_engine_library_creator_test PRIVATE DjInterop SQLite::SQLite3)
add_test(NAME libdjinterop_engine_library_creator_test COMMAND libdjinterop_engine_library_creator_test)

# Issue #100: rekordbox's trailing NUL on a cue comment is read off, on the
# ANLZ side and on Engine's, and never written into a label.
add_executable(cue_comment_trailing_nul_test
    tests/cue_comment_trailing_nul_test.cpp
)
target_link_libraries(cue_comment_trailing_nul_test PRIVATE seabass_core_testing)
target_include_directories(cue_comment_trailing_nul_test PRIVATE src)
target_link_libraries(cue_comment_trailing_nul_test PRIVATE DjInterop SQLite::SQLite3)
add_test(NAME cue_comment_trailing_nul_test COMMAND cue_comment_trailing_nul_test)

add_executable(libdjinterop_engine_sync_scratch_replace_test
    tests/libdjinterop_engine_sync_scratch_replace_test.cpp
)
target_link_libraries(libdjinterop_engine_sync_scratch_replace_test PRIVATE seabass_core_testing)
target_include_directories(libdjinterop_engine_sync_scratch_replace_test PRIVATE src)
target_link_libraries(libdjinterop_engine_sync_scratch_replace_test PRIVATE DjInterop SQLite::SQLite3)
add_test(NAME libdjinterop_engine_sync_scratch_replace_test COMMAND libdjinterop_engine_sync_scratch_replace_test)

add_executable(libdjinterop_engine_loop_cue_test
    tests/libdjinterop_engine_loop_cue_test.cpp
)
target_link_libraries(libdjinterop_engine_loop_cue_test PRIVATE seabass_core_testing)
target_include_directories(libdjinterop_engine_loop_cue_test PRIVATE src)
target_link_libraries(libdjinterop_engine_loop_cue_test PRIVATE DjInterop SQLite::SQLite3)
add_test(NAME libdjinterop_engine_loop_cue_test COMMAND libdjinterop_engine_loop_cue_test)

# #50 at the Engine boundary: cues on an MP3 stored on Engine's timeline
# and read on rekordbox's, through a scratch library and the committed
# lead-in fixtures; a WAV untouched; the setting off as before.
add_executable(libdjinterop_engine_mp3_lead_in_test
    tests/libdjinterop_engine_mp3_lead_in_test.cpp
)
target_link_libraries(libdjinterop_engine_mp3_lead_in_test PRIVATE seabass_core_testing)
target_include_directories(libdjinterop_engine_mp3_lead_in_test PRIVATE src)
target_link_libraries(libdjinterop_engine_mp3_lead_in_test PRIVATE DjInterop SQLite::SQLite3)
add_test(NAME libdjinterop_engine_mp3_lead_in_test COMMAND libdjinterop_engine_mp3_lead_in_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/mp3-lead-in)

# #123: a cue added by a click on the details pane's waveform, which
# draws an Engine MP3 on Engine's timeline, is stored where the click was
# and drawn there again; a WAV is not moved.
add_executable(engine_cue_click_timeline_test
    tests/engine_cue_click_timeline_test.cpp
)
target_link_libraries(engine_cue_click_timeline_test PRIVATE seabass_core_testing)
target_include_directories(engine_cue_click_timeline_test PRIVATE src)
target_link_libraries(engine_cue_click_timeline_test PRIVATE DjInterop)
add_test(NAME engine_cue_click_timeline_test COMMAND engine_cue_click_timeline_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/beat-click ${CMAKE_SOURCE_DIR}/tests/fixtures/mp3-lead-in)

add_executable(libdjinterop_engine_cleanup_writer_test
    tests/libdjinterop_engine_cleanup_writer_test.cpp
)
target_link_libraries(libdjinterop_engine_cleanup_writer_test PRIVATE seabass_core_testing)
target_include_directories(libdjinterop_engine_cleanup_writer_test PRIVATE src)
target_link_libraries(libdjinterop_engine_cleanup_writer_test PRIVATE DjInterop SQLite::SQLite3)
add_test(NAME libdjinterop_engine_cleanup_writer_test COMMAND libdjinterop_engine_cleanup_writer_test)

add_executable(engine_unlookable_database_test
    src/infrastructure/engine/engine_sample_rates.cpp
    tests/engine_unlookable_database_test.cpp
)
target_link_libraries(engine_unlookable_database_test PRIVATE seabass_core_testing)
target_include_directories(engine_unlookable_database_test PRIVATE src tests)
target_link_libraries(engine_unlookable_database_test PRIVATE DjInterop SQLite::SQLite3 ZLIB::ZLIB)
add_test(NAME engine_unlookable_database_test COMMAND engine_unlookable_database_test)

add_executable(duplicate_cleanup_interruption_test tests/duplicate_cleanup_interruption_test.cpp)
target_link_libraries(duplicate_cleanup_interruption_test PRIVATE seabass_core_testing)
target_include_directories(duplicate_cleanup_interruption_test PRIVATE src)
target_link_libraries(duplicate_cleanup_interruption_test PRIVATE DjInterop ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME duplicate_cleanup_interruption_test COMMAND duplicate_cleanup_interruption_test)

add_executable(libdjinterop_engine_anonymizer_test
    src/infrastructure/anonymization_text_columns.cpp
    src/infrastructure/engine/libdjinterop_engine_anonymizer.cpp
    # The anonymizer counts a file as dropped only once removeEntry()
    # says it is gone, so this test links the real one rather than
    # asserting against a remove() that answers a different question.
    tests/libdjinterop_engine_anonymizer_test.cpp
)
target_link_libraries(libdjinterop_engine_anonymizer_test PRIVATE seabass_core_testing)
target_compile_definitions(libdjinterop_engine_anonymizer_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_include_directories(libdjinterop_engine_anonymizer_test PRIVATE src)
target_link_libraries(libdjinterop_engine_anonymizer_test PRIVATE DjInterop SQLite::SQLite3)
add_test(NAME libdjinterop_engine_anonymizer_test COMMAND libdjinterop_engine_anonymizer_test)

add_executable(anonymize_library_test tests/anonymize_library_test.cpp)
target_include_directories(anonymize_library_test PRIVATE src)
target_compile_definitions(anonymize_library_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(anonymize_library_test PRIVATE seabass_core)
add_test(NAME anonymize_library_test COMMAND anonymize_library_test)

# Real analysis data (tier 2), read through the app's own readers. The
# fixture directory comes from cmake/SeabassFixtures.cmake. Built
# wherever Qt is, so it keeps compiling; a test only where a fixture was
# configured, so a build without one has no test that does not run. The
# directory is set in the test's environment, so a value left in the
# calling shell cannot stand in for the configured one.
if(TARGET Qt6::Core)
    add_executable(real_analysis_fixture_test tests/real_analysis_fixture_test.cpp)
    target_include_directories(real_analysis_fixture_test PRIVATE src)
    target_link_libraries(real_analysis_fixture_test PRIVATE seabass_core Qt6::Core)
    if(SEABASS_REAL_ANALYSIS_FIXTURE_DIR)
        add_test(NAME real_analysis_fixture_test COMMAND real_analysis_fixture_test)
        set_tests_properties(real_analysis_fixture_test PROPERTIES
            ENVIRONMENT "SEABASS_REAL_ANALYSIS_FIXTURE=${SEABASS_REAL_ANALYSIS_FIXTURE_DIR}")
    endif()
endif()

add_executable(libdjinterop_engine_cue_writer_propagate_test
    tests/libdjinterop_engine_cue_writer_propagate_test.cpp
)
target_link_libraries(libdjinterop_engine_cue_writer_propagate_test PRIVATE seabass_core_testing)
target_include_directories(libdjinterop_engine_cue_writer_propagate_test PRIVATE src)
target_link_libraries(libdjinterop_engine_cue_writer_propagate_test PRIVATE DjInterop)
add_test(NAME libdjinterop_engine_cue_writer_propagate_test COMMAND libdjinterop_engine_cue_writer_propagate_test)

add_executable(libdjinterop_engine_cue_writer_main_cue_test
    tests/libdjinterop_engine_cue_writer_main_cue_test.cpp
)
target_link_libraries(libdjinterop_engine_cue_writer_main_cue_test PRIVATE seabass_core_testing)
target_include_directories(libdjinterop_engine_cue_writer_main_cue_test PRIVATE src)
target_link_libraries(libdjinterop_engine_cue_writer_main_cue_test PRIVATE DjInterop SQLite::SQLite3)
add_test(NAME libdjinterop_engine_cue_writer_main_cue_test COMMAND libdjinterop_engine_cue_writer_main_cue_test)

# Property-style round-trip tests for cue conversion (#52): random cue
# sets from a seed, written as rekordbox ANLZ and read back, converted to
# Engine and back, asserting nothing is lost or moved. The seed is an
# argument, and printed on every failure, so a case can be replayed.
add_executable(cue_conversion_roundtrip_test
    tests/cue_conversion_roundtrip_test.cpp
)
target_link_libraries(cue_conversion_roundtrip_test PRIVATE seabass_core_testing)
target_include_directories(cue_conversion_roundtrip_test PRIVATE src)
target_link_libraries(cue_conversion_roundtrip_test PRIVATE DjInterop SQLite::SQLite3)
add_test(NAME cue_conversion_roundtrip_test COMMAND cue_conversion_roundtrip_test)

# writeBeatGrid() over scratch copies of the fixture's Engine library: the
# adjusted grid only, Denon's numbering, the refusals, and the same time
# base as the cues (with the LAME file from mp3-lead-in for the shift).
add_executable(libdjinterop_engine_beat_grid_writer_test
    tests/libdjinterop_engine_beat_grid_writer_test.cpp
)
target_link_libraries(libdjinterop_engine_beat_grid_writer_test PRIVATE seabass_core_testing)
target_include_directories(libdjinterop_engine_beat_grid_writer_test PRIVATE src)
target_link_libraries(libdjinterop_engine_beat_grid_writer_test PRIVATE DjInterop SQLite::SQLite3)
add_test(NAME libdjinterop_engine_beat_grid_writer_test COMMAND libdjinterop_engine_beat_grid_writer_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures)

# importAnalysis() over scratch copies of the fixture's Engine library
# with synthetic rekordbox previews: an analysed row's waveform replaced,
# an unanalysed row completed all or nothing, the overview file and its
# sink, the hook's order, a preview, 2.18 and 1.x, and a Denon overview
# file decoded by the code that encodes ours.
add_executable(libdjinterop_engine_analysis_import_test
    tests/libdjinterop_engine_analysis_import_test.cpp
)
target_link_libraries(libdjinterop_engine_analysis_import_test PRIVATE seabass_core_testing)
target_include_directories(libdjinterop_engine_analysis_import_test PRIVATE src)
target_link_libraries(libdjinterop_engine_analysis_import_test PRIVATE DjInterop SQLite::SQLite3 ZLIB::ZLIB)
# The player's own analysis kept before a copy replaces it, and put back,
# on scratch copies of testshark_t73's Engine database.
add_executable(engine_analysis_keep_test tests/engine_analysis_keep_test.cpp)
target_link_libraries(engine_analysis_keep_test PRIVATE seabass_core_testing DjInterop SQLite::SQLite3)
target_include_directories(engine_analysis_keep_test PRIVATE src)
add_test(NAME engine_analysis_keep_test COMMAND engine_analysis_keep_test ${CMAKE_SOURCE_DIR}/tests/fixtures)
# Every compressed Engine blob of the real fixtures passes the cue writer's
# decodability check, and libdjinterop decodes it too.
add_executable(engine_blob_check_fixtures_test tests/engine_blob_check_fixtures_test.cpp)
target_link_libraries(engine_blob_check_fixtures_test PRIVATE seabass_core_testing DjInterop SQLite::SQLite3)
target_include_directories(engine_blob_check_fixtures_test PRIVATE src)
add_test(NAME engine_blob_check_fixtures_test COMMAND engine_blob_check_fixtures_test ${CMAKE_SOURCE_DIR}/tests/fixtures)

# One damaged blob never hangs, crashes or stops a pass over an Engine
# library (#107). See the test's own header. Each pass has its own limit
# inside the test, which names the one that hangs; the TIMEOUT is the
# backstop.
add_executable(engine_damaged_blob_test tests/engine_damaged_blob_test.cpp)
target_include_directories(engine_damaged_blob_test PRIVATE src tests)
target_link_libraries(engine_damaged_blob_test PRIVATE seabass_core DjInterop SQLite::SQLite3 ZLIB::ZLIB)
add_test(NAME engine_damaged_blob_test COMMAND engine_damaged_blob_test ${CMAKE_SOURCE_DIR}/tests/fixtures)
set_tests_properties(engine_damaged_blob_test PROPERTIES TIMEOUT 600)

add_test(NAME libdjinterop_engine_analysis_import_test COMMAND libdjinterop_engine_analysis_import_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures)

# Copy Beat Grids' plan and run, with a fake writer: every outcome in
# its own bucket, the buckets adding up, the ledger in and out.
add_executable(copy_beat_grids_test tests/copy_beat_grids_test.cpp)
target_link_libraries(copy_beat_grids_test PRIVATE seabass_core_testing)
target_include_directories(copy_beat_grids_test PRIVATE src)
add_test(NAME copy_beat_grids_test COMMAND copy_beat_grids_test)

# The beat grid ledger on the stick: round trip, a missing file, and
# every malformed one read as empty with an error.
add_executable(beat_grid_ledger_file_test tests/beat_grid_ledger_file_test.cpp)
target_link_libraries(beat_grid_ledger_file_test PRIVATE seabass_core_testing)
target_include_directories(beat_grid_ledger_file_test PRIVATE src)
add_test(NAME beat_grid_ledger_file_test COMMAND beat_grid_ledger_file_test)

# The pairing of "<name> tracks" playlists with Engine playlists on the
# stick (#361): round trip, a missing file, and every malformed one an
# error, never an empty set.
add_executable(playlist_tracks_children_file_test tests/playlist_tracks_children_file_test.cpp)
target_link_libraries(playlist_tracks_children_file_test PRIVATE seabass_core_testing)
target_include_directories(playlist_tracks_children_file_test PRIVATE src)
add_test(NAME playlist_tracks_children_file_test COMMAND playlist_tracks_children_file_test)

# The analysis ledger on the stick: round trip, a missing file, every
# damaged one refused with an error naming it, the writer's refusals.
add_executable(analysis_ledger_file_test tests/analysis_ledger_file_test.cpp)
target_link_libraries(analysis_ledger_file_test PRIVATE seabass_core_testing)
target_include_directories(analysis_ledger_file_test PRIVATE src)
add_test(NAME analysis_ledger_file_test COMMAND analysis_ledger_file_test)

# What the analysis ledger says of a track today: every state, "-" never
# a change, the modification time a hint only.
add_executable(analysis_ledger_status_test tests/analysis_ledger_status_test.cpp)
target_link_libraries(analysis_ledger_status_test PRIVATE seabass_core_testing)
target_include_directories(analysis_ledger_status_test PRIVATE src)
add_test(NAME analysis_ledger_status_test COMMAND analysis_ledger_status_test)

# The player's own analyses kept on the stick: round trip of every SQLite
# value, damaged files refused, the hook before each change.
add_executable(kept_engine_analysis_file_test tests/kept_engine_analysis_file_test.cpp)
target_link_libraries(kept_engine_analysis_file_test PRIVATE seabass_core_testing)
target_include_directories(kept_engine_analysis_file_test PRIVATE src)
add_test(NAME kept_engine_analysis_file_test COMMAND kept_engine_analysis_file_test)

add_executable(pending_deletion_manifest_test
    tests/pending_deletion_manifest_test.cpp
)
target_link_libraries(pending_deletion_manifest_test PRIVATE seabass_core_testing)
target_include_directories(pending_deletion_manifest_test PRIVATE src)
add_test(NAME pending_deletion_manifest_test COMMAND pending_deletion_manifest_test)

add_executable(fs_remove_test
    tests/fs_remove_test.cpp
)
target_link_libraries(fs_remove_test PRIVATE seabass_core_testing)
target_include_directories(fs_remove_test PRIVATE src tests)
add_test(NAME fs_remove_test COMMAND fs_remove_test)

# The rename that never replaces (Own Recordings places its FLAC with it),
# through each of its ways: the atomic call, a hard link, a look and a
# rename.
add_executable(no_replace_rename_test
    tests/no_replace_rename_test.cpp
)
target_link_libraries(no_replace_rename_test PRIVATE seabass_core_testing)
target_include_directories(no_replace_rename_test PRIVATE src tests)
add_test(NAME no_replace_rename_test COMMAND no_replace_rename_test)

add_executable(pending_deletion_applier_test
    src/infrastructure/cleanup/pending_deletion_applier.cpp
    tests/pending_deletion_applier_test.cpp
)
target_link_libraries(pending_deletion_applier_test PRIVATE seabass_core_testing)
target_include_directories(pending_deletion_applier_test PRIVATE src)
add_test(NAME pending_deletion_applier_test COMMAND pending_deletion_applier_test)

# Clean Up Recordings: which folders count, what is left alone, what is
# refused, and that a file is counted deleted only when the stick agrees.
add_executable(clean_up_recordings_test tests/clean_up_recordings_test.cpp)
target_link_libraries(clean_up_recordings_test PRIVATE seabass_core_testing)
target_include_directories(clean_up_recordings_test PRIVATE src)
add_test(NAME clean_up_recordings_test COMMAND clean_up_recordings_test)

# Keep this recording: the job's order, every point it can stop at and
# what it leaves behind there, the free space refusal and the file name,
# with fake ports (no Qt, no audio).
add_executable(keep_recording_test tests/keep_recording_test.cpp)
target_link_libraries(keep_recording_test PRIVATE seabass_core_testing)
target_include_directories(keep_recording_test PRIVATE src)
add_test(NAME keep_recording_test COMMAND keep_recording_test)

# Keep this recording's files on a real folder: the sweep of leftover
# temporary files and whether a folder is on the stick.
add_executable(local_keep_recording_files_test tests/local_keep_recording_files_test.cpp
    src/infrastructure/local/local_keep_recording_files.cpp)
target_link_libraries(local_keep_recording_files_test PRIVATE seabass_core_testing)
target_include_directories(local_keep_recording_files_test PRIVATE src tests)
add_test(NAME local_keep_recording_files_test COMMAND local_keep_recording_files_test)

# The reader too (from seabass_core_testing): case 5 is about what it does
# with an archive whose offsets are damaged, which is the other half of
# this format.
add_executable(zip_archive_writer_test tests/zip_archive_writer_test.cpp)
target_link_libraries(zip_archive_writer_test PRIVATE seabass_core_testing)
target_include_directories(zip_archive_writer_test PRIVATE src)
target_link_libraries(zip_archive_writer_test PRIVATE ZLIB::ZLIB)
add_test(NAME zip_archive_writer_test COMMAND zip_archive_writer_test)

# The reader's refusals, one malformed field at a time, and its
# path-traversal guard.
add_executable(zip_archive_reader_refusals_test tests/zip_archive_reader_refusals_test.cpp)
target_link_libraries(zip_archive_reader_refusals_test PRIVATE seabass_core_testing)
target_include_directories(zip_archive_reader_refusals_test PRIVATE src)
target_link_libraries(zip_archive_reader_refusals_test PRIVATE ZLIB::ZLIB)
add_test(NAME zip_archive_reader_refusals_test COMMAND zip_archive_reader_refusals_test)

# --- stick backup (docs/stick-backup-plan.md) ---

add_executable(sha1_test tests/sha1_test.cpp)
target_link_libraries(sha1_test PRIVATE seabass_core_testing)
target_include_directories(sha1_test PRIVATE src)
add_test(NAME sha1_test COMMAND sha1_test)

add_executable(sha256_test
    tests/sha256_test.cpp
)
target_link_libraries(sha256_test PRIVATE seabass_core_testing)
target_include_directories(sha256_test PRIVATE src)
add_test(NAME sha256_test COMMAND sha256_test)

add_executable(undo_fingerprint_test
    tests/undo_fingerprint_test.cpp
)
target_link_libraries(undo_fingerprint_test PRIVATE seabass_core_testing)
target_include_directories(undo_fingerprint_test PRIVATE src)
add_test(NAME undo_fingerprint_test COMMAND undo_fingerprint_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library
    ${CMAKE_BINARY_DIR}/test-scratch/undo_fingerprint_test)

add_executable(background_checksum_test
    tests/background_checksum_test.cpp
)
target_link_libraries(background_checksum_test PRIVATE seabass_core_testing ZLIB::ZLIB)
target_include_directories(background_checksum_test PRIVATE src)
add_test(NAME background_checksum_test COMMAND background_checksum_test)

# SHA-512 is compiled optimised in every build: OneLibrary's SQLCipher key
# is derived with it (256,000 rounds of PBKDF2), 155 ms optimised against
# 1.2 s at -O0, and a Debug build opening a fresh database must not pay
# ten times what SQLCipher's own OpenSSL derivation costs (115 ms). MSVC
# refuses /O2 beside its Debug runtime checks; its packages are Release.
if(NOT MSVC)
    set_source_files_properties(src/infrastructure/hashing/sha512.cpp PROPERTIES COMPILE_OPTIONS "-O2")
endif()

add_executable(sha512_test
    tests/sha512_test.cpp
)
target_link_libraries(sha512_test PRIVATE seabass_core_testing)
target_include_directories(sha512_test PRIVATE src)
add_test(NAME sha512_test COMMAND sha512_test)

# The icons the QML names are all bundled (see the script for why a
# missing one would otherwise go unnoticed). A script, not a target, so
# the -UNDEBUG check at the end of this file has nothing to say about it.
add_test(NAME breeze_icons_test
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_SOURCE_DIR} -P ${CMAKE_SOURCE_DIR}/tests/breeze_icons_test.cmake)

# Windows-only: WindowsRemovableMediaMonitor has no Linux equivalent
# target (see infrastructure/media/linux_udev_media_monitor.cpp for that
# one), and links against nothing but the Win32 API itself.
if(WIN32)
    add_executable(windows_removable_media_monitor_test
        src/infrastructure/media/windows_removable_media_monitor.cpp
        tests/windows_removable_media_monitor_test.cpp
    )
    target_include_directories(windows_removable_media_monitor_test PRIVATE src)
    add_test(NAME windows_removable_media_monitor_test COMMAND windows_removable_media_monitor_test)

    # Against this machine's own drives: never the system drive, and quick.
    add_executable(windows_removable_media_locator_test tests/windows_removable_media_locator_test.cpp)
    target_link_libraries(windows_removable_media_locator_test PRIVATE seabass_core)
    target_include_directories(windows_removable_media_locator_test PRIVATE src)
    add_test(NAME windows_removable_media_locator_test COMMAND windows_removable_media_locator_test)
endif()

add_executable(archive_file_test
    tests/archive_file_test.cpp
)
target_link_libraries(archive_file_test PRIVATE seabass_core_testing)
target_include_directories(archive_file_test PRIVATE src)
add_test(NAME archive_file_test COMMAND archive_file_test)


add_executable(backup_manifest_name_test tests/backup_manifest_name_test.cpp)
target_link_libraries(backup_manifest_name_test PRIVATE seabass_core_testing)
target_include_directories(backup_manifest_name_test PRIVATE src)
target_link_libraries(backup_manifest_name_test PRIVATE ZLIB::ZLIB)
add_test(NAME backup_manifest_name_test COMMAND backup_manifest_name_test)

add_executable(backup_archive_roundtrip_test tests/backup_archive_roundtrip_test.cpp)
target_link_libraries(backup_archive_roundtrip_test PRIVATE seabass_core_testing)
target_include_directories(backup_archive_roundtrip_test PRIVATE src)
target_link_libraries(backup_archive_roundtrip_test PRIVATE ZLIB::ZLIB)
add_test(NAME backup_archive_roundtrip_test COMMAND backup_archive_roundtrip_test)

add_executable(backup_archive_deflate_test tests/backup_archive_deflate_test.cpp)
target_link_libraries(backup_archive_deflate_test PRIVATE seabass_core_testing)
target_include_directories(backup_archive_deflate_test PRIVATE src)
target_link_libraries(backup_archive_deflate_test PRIVATE ZLIB::ZLIB)
add_test(NAME backup_archive_deflate_test COMMAND backup_archive_deflate_test)

add_executable(backup_archive_crossvalidation_test tests/backup_archive_crossvalidation_test.cpp)
target_link_libraries(backup_archive_crossvalidation_test PRIVATE seabass_core_testing)
target_include_directories(backup_archive_crossvalidation_test PRIVATE src)
target_link_libraries(backup_archive_crossvalidation_test PRIVATE ZLIB::ZLIB)
# Baked in as well as passed through the environment. The environment only
# reaches the test when ctest runs it; the definitions travel with the
# binary, so running it by hand exercises the same tools instead of
# skipping every case. They also let the test tell "no python here" apart
# from "python moved since this build was configured" -- one is a skip and
# the other is a failure.
target_compile_definitions(backup_archive_crossvalidation_test PRIVATE
    SEABASS_CONFIGURED_PYTHON3="${Python3_EXECUTABLE}"
    SEABASS_CONFIGURED_UNZIP="${UNZIP_EXECUTABLE}"
    SEABASS_CONFIGURED_SEVENZIP="${SEVENZIP_EXECUTABLE}"
)
add_executable(assertions_live_test tests/assertions_live_test.cpp)
target_include_directories(assertions_live_test PRIVATE src)
add_test(NAME assertions_live_test COMMAND assertions_live_test)

if(TARGET seabass_edit)
    add_executable(change_summary_wording_test tests/change_summary_wording_test.cpp)
    target_include_directories(change_summary_wording_test PRIVATE src)
    target_link_libraries(change_summary_wording_test PRIVATE seabass_edit seabass_core Qt6::Core)
    add_test(NAME change_summary_wording_test COMMAND change_summary_wording_test)
endif()

# When a new playlist name is one the stick has already (#512).
add_executable(playlist_name_rule_test tests/playlist_name_rule_test.cpp)
target_link_libraries(playlist_name_rule_test PRIVATE seabass_core_testing)
add_test(NAME playlist_name_rule_test COMMAND playlist_name_rule_test)

add_executable(path_key_test
    tests/path_key_test.cpp
)
target_link_libraries(path_key_test PRIVATE seabass_core_testing)
target_include_directories(path_key_test PRIVATE src)
add_test(NAME path_key_test COMMAND path_key_test)

add_executable(seabass_paths_test
    tests/seabass_paths_test.cpp
)
target_link_libraries(seabass_paths_test PRIVATE seabass_core_testing)
target_include_directories(seabass_paths_test PRIVATE src)
add_test(NAME seabass_paths_test COMMAND seabass_paths_test)

add_test(NAME backup_archive_crossvalidation_test COMMAND backup_archive_crossvalidation_test)
# No SKIP_RETURN_CODE: python3 is required at configure time above (and
# unzip and 7z with it, unless SEABASS_REQUIRE_ZIP_TOOLS is OFF), so
# there is no legitimate reason for this test to do anything but run.
set_tests_properties(backup_archive_crossvalidation_test PROPERTIES
    ENVIRONMENT "SEABASS_PYTHON3=${Python3_EXECUTABLE};SEABASS_UNZIP=${UNZIP_EXECUTABLE};SEABASS_SEVENZIP=${SEVENZIP_EXECUTABLE}"
)

add_executable(backup_archive_incremental_update_test tests/backup_archive_incremental_update_test.cpp)
target_link_libraries(backup_archive_incremental_update_test PRIVATE seabass_core_testing)
target_include_directories(backup_archive_incremental_update_test PRIVATE src)
target_link_libraries(backup_archive_incremental_update_test PRIVATE ZLIB::ZLIB)
add_test(NAME backup_archive_incremental_update_test COMMAND backup_archive_incremental_update_test)

add_executable(backup_archive_truncation_fuzz_test tests/backup_archive_truncation_fuzz_test.cpp)
target_link_libraries(backup_archive_truncation_fuzz_test PRIVATE seabass_core_testing)
target_include_directories(backup_archive_truncation_fuzz_test PRIVATE src)
target_link_libraries(backup_archive_truncation_fuzz_test PRIVATE ZLIB::ZLIB)
add_test(NAME backup_archive_truncation_fuzz_test COMMAND backup_archive_truncation_fuzz_test)

add_executable(library_catalog_mtime_test tests/library_catalog_mtime_test.cpp)
target_link_libraries(library_catalog_mtime_test PRIVATE seabass_core_testing)
target_include_directories(library_catalog_mtime_test PRIVATE src)
add_test(NAME library_catalog_mtime_test COMMAND library_catalog_mtime_test)

add_executable(long_paths_test
    tests/long_paths_test.cpp
)
target_link_libraries(long_paths_test PRIVATE seabass_core_testing)
target_include_directories(long_paths_test PRIVATE src)
add_test(NAME long_paths_test COMMAND long_paths_test)

# #308: no writer makes folders where a stick was (paths::makeFolderOnStick).
add_executable(stick_folder_rule_test tests/stick_folder_rule_test.cpp)
target_link_libraries(stick_folder_rule_test PRIVATE seabass_core)
target_include_directories(stick_folder_rule_test PRIVATE src tests)
add_test(NAME stick_folder_rule_test COMMAND stick_folder_rule_test)

add_executable(stat_diff_test tests/stat_diff_test.cpp)
target_link_libraries(stat_diff_test PRIVATE seabass_core_testing)
target_include_directories(stat_diff_test PRIVATE src)
add_test(NAME stat_diff_test COMMAND stat_diff_test)

# FileEntrySource::readFailed() on every standard library: libc++ reports a
# refused read with the flags of a clean end of file (#36 follow-up).
add_executable(file_entry_source_test tests/file_entry_source_test.cpp)
target_link_libraries(file_entry_source_test PRIVATE seabass_core_testing)
target_include_directories(file_entry_source_test PRIVATE src)
add_test(NAME file_entry_source_test COMMAND file_entry_source_test)

add_executable(backup_database_capture_test tests/backup_database_capture_test.cpp)
target_link_libraries(backup_database_capture_test PRIVATE seabass_core_testing)
target_include_directories(backup_database_capture_test PRIVATE src)
target_link_libraries(backup_database_capture_test PRIVATE ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME backup_database_capture_test COMMAND backup_database_capture_test)

# A backup lets go of a journal between two reads (#515).
add_executable(backup_lets_go_test tests/backup_lets_go_test.cpp)
target_link_libraries(backup_lets_go_test PRIVATE seabass_core_testing ZLIB::ZLIB SQLite::SQLite3)
target_include_directories(backup_lets_go_test PRIVATE src)
add_test(NAME backup_lets_go_test COMMAND backup_lets_go_test)

# Manage Backups over real archives: listing (this stick first, counts
# from the fingerprint) and deleting under the archive's own write lock.
add_executable(manage_stick_backups_test tests/manage_stick_backups_test.cpp)
target_include_directories(manage_stick_backups_test PRIVATE src)
target_link_libraries(manage_stick_backups_test PRIVATE seabass_core)
add_test(NAME manage_stick_backups_test COMMAND manage_stick_backups_test)

# The archive-path bug: a named backup has to be findable again.
add_executable(stick_hardware_info_test tests/stick_hardware_info_test.cpp)
target_include_directories(stick_hardware_info_test PRIVATE src tests)
target_link_libraries(stick_hardware_info_test PRIVATE seabass_core)
add_test(NAME stick_hardware_info_test COMMAND stick_hardware_info_test)

# Linux only, like the product's use of sysfs (stick_hardware_info.cpp): the tree it lays out has ':' in
# its directory names ("1-0:1.0") and symlinks, neither of which Windows makes.
if(UNIX AND NOT APPLE)
    add_executable(usb_sysfs_test tests/usb_sysfs_test.cpp)
    target_include_directories(usb_sysfs_test PRIVATE src tests)
    target_link_libraries(usb_sysfs_test PRIVATE seabass_core)
    add_test(NAME usb_sysfs_test COMMAND usb_sysfs_test)
endif()

add_executable(find_stick_archive_test tests/find_stick_archive_test.cpp)
target_include_directories(find_stick_archive_test PRIVATE src)
target_link_libraries(find_stick_archive_test PRIVATE seabass_core)
add_test(NAME find_stick_archive_test COMMAND find_stick_archive_test)

add_executable(backup_same_collection_test tests/backup_same_collection_test.cpp)
target_include_directories(backup_same_collection_test PRIVATE src)
target_link_libraries(backup_same_collection_test PRIVATE seabass_core)
add_test(NAME backup_same_collection_test COMMAND backup_same_collection_test)

# Issue #1: My Tag names in an exportExt.pdb. Needs the source dir for
# tests/fixtures/exportExt.pdb, which tools/anonymize_export_ext produces
# from a real stick and the anonymizer now keeps instead of deleting.
add_executable(pdb_tag_names_test tests/pdb_tag_names_test.cpp)
target_include_directories(pdb_tag_names_test PRIVATE src)
target_link_libraries(pdb_tag_names_test PRIVATE seabass_core)
target_compile_definitions(pdb_tag_names_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME pdb_tag_names_test COMMAND pdb_tag_names_test)

# Reads the committed fixture's real catalogs, so it needs the source dir
# and the two catalog readers -- a fingerprint over filler bytes would
# agree with itself whatever the code did.
add_executable(backup_fingerprint_describes_archive_test tests/backup_fingerprint_describes_archive_test.cpp)
target_include_directories(backup_fingerprint_describes_archive_test PRIVATE src)
target_link_libraries(backup_fingerprint_describes_archive_test PRIVATE seabass_core)
target_compile_definitions(backup_fingerprint_describes_archive_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME backup_fingerprint_describes_archive_test COMMAND backup_fingerprint_describes_archive_test)
# "integration", with library_backup_roundtrip_test (127 s) and the other
# fixture-backed ones: this backs up 2725 real tracks, restores them and
# reads the catalogs on both sides, so it costs minutes rather than
# milliseconds. Deliberately not trimmed to fit the fast lane -- reading
# a SMALL library would not exercise the fingerprint, and reading the
# source stick instead of the restored archive would pass however wrong
# the header was. The label is what that cost is for: skipped on an
# ordinary push, run on a schedule and on every tag, which is where a
# backup's correctness has to hold.
set_tests_properties(backup_fingerprint_describes_archive_test PROPERTIES LABELS "integration")
if(WIN32)
    # 866 s in an MSVC Debug build with five tests beside it on a two-core
    # laptop (2026-11-21), under the rig's 900 s by 34 s, and past it the
    # day before. A limit of its own, as mirror_failure_fails_the_change_test
    # has.
    set_tests_properties(backup_fingerprint_describes_archive_test PROPERTIES TIMEOUT 2400)
endif()

add_executable(backup_stick_test tests/backup_stick_test.cpp)
target_link_libraries(backup_stick_test PRIVATE seabass_core_testing)
target_include_directories(backup_stick_test PRIVATE src)
target_link_libraries(backup_stick_test PRIVATE ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME backup_stick_test COMMAND backup_stick_test)

# BackupStick's refusals: unreadable, manifest-less or damaged archives, a
# held lock, a write that fails half-way (and the lock free after it).
add_executable(backup_stick_error_paths_test tests/backup_stick_error_paths_test.cpp)
target_link_libraries(backup_stick_error_paths_test PRIVATE seabass_core_testing)
target_include_directories(backup_stick_error_paths_test PRIVATE src)
target_link_libraries(backup_stick_error_paths_test PRIVATE ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME backup_stick_error_paths_test COMMAND backup_stick_error_paths_test)

# Hashing a large entry on a second thread changes neither the archive nor
# what a failure or a cancel leaves behind.
add_executable(backup_threaded_hash_test tests/backup_threaded_hash_test.cpp)
target_link_libraries(backup_threaded_hash_test PRIVATE seabass_core_testing)
target_include_directories(backup_threaded_hash_test PRIVATE src)
target_link_libraries(backup_threaded_hash_test PRIVATE ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME backup_threaded_hash_test COMMAND backup_threaded_hash_test)

# Reading the carried entries' local headers in large reads gives every
# entry the same checks, and a damaged one the same error.
add_executable(backup_carried_header_test tests/backup_carried_header_test.cpp)
target_link_libraries(backup_carried_header_test PRIVATE seabass_core_testing)
target_include_directories(backup_carried_header_test PRIVATE src)
target_link_libraries(backup_carried_header_test PRIVATE ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME backup_carried_header_test COMMAND backup_carried_header_test)

# A stick or a folder that cannot be read is not one whose files were
# deleted (#249).
add_executable(backup_unreadable_stick_test tests/backup_unreadable_stick_test.cpp)
target_link_libraries(backup_unreadable_stick_test PRIVATE seabass_core SQLite::SQLite3)
target_include_directories(backup_unreadable_stick_test PRIVATE src)
add_test(NAME backup_unreadable_stick_test COMMAND backup_unreadable_stick_test)

# An update that does not finish leaves the old library whole (#252).
add_executable(backup_unfinished_update_test tests/backup_unfinished_update_test.cpp)
target_link_libraries(backup_unfinished_update_test PRIVATE seabass_core SQLite::SQLite3)
target_include_directories(backup_unfinished_update_test PRIVATE src)
add_test(NAME backup_unfinished_update_test COMMAND backup_unfinished_update_test)

add_executable(backup_archive_concurrent_reader_test tests/backup_archive_concurrent_reader_test.cpp)
target_link_libraries(backup_archive_concurrent_reader_test PRIVATE seabass_core_testing)
target_include_directories(backup_archive_concurrent_reader_test PRIVATE src)
target_link_libraries(backup_archive_concurrent_reader_test PRIVATE ZLIB::ZLIB SQLite::SQLite3 Threads::Threads)
add_test(NAME backup_archive_concurrent_reader_test COMMAND backup_archive_concurrent_reader_test)

add_executable(backup_archive_compaction_test tests/backup_archive_compaction_test.cpp)
target_link_libraries(backup_archive_compaction_test PRIVATE seabass_core_testing)
target_include_directories(backup_archive_compaction_test PRIVATE src)
target_link_libraries(backup_archive_compaction_test PRIVATE ZLIB::ZLIB)
add_test(NAME backup_archive_compaction_test COMMAND backup_archive_compaction_test)

add_executable(backup_archive_barrier_test tests/backup_archive_barrier_test.cpp)
target_link_libraries(backup_archive_barrier_test PRIVATE seabass_core_testing)
target_include_directories(backup_archive_barrier_test PRIVATE src)
target_link_libraries(backup_archive_barrier_test PRIVATE ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME backup_archive_barrier_test COMMAND backup_archive_barrier_test)

add_executable(backup_archive_vacuum_test tests/backup_archive_vacuum_test.cpp)
target_link_libraries(backup_archive_vacuum_test PRIVATE seabass_core_testing)
target_include_directories(backup_archive_vacuum_test PRIVATE src)
target_link_libraries(backup_archive_vacuum_test PRIVATE ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME backup_archive_vacuum_test COMMAND backup_archive_vacuum_test)

# What is refused on a write-protected or linked archive (#233).
add_executable(backup_archive_refusals_test
    src/application/use_cases/clone_stick.cpp
    tests/backup_archive_refusals_test.cpp
)
target_link_libraries(backup_archive_refusals_test PRIVATE seabass_core_testing)
target_include_directories(backup_archive_refusals_test PRIVATE src)
target_link_libraries(backup_archive_refusals_test PRIVATE ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME backup_archive_refusals_test COMMAND backup_archive_refusals_test)

add_executable(backup_restore_test tests/backup_restore_test.cpp)
target_link_libraries(backup_restore_test PRIVATE seabass_core_testing)
target_include_directories(backup_restore_test PRIVATE src)
target_compile_definitions(backup_restore_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(backup_restore_test PRIVATE ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME backup_restore_test COMMAND backup_restore_test)

# #489: a stick backup that holds its accented names decomposed, as a Mac
# makes one, restored and updated from a stick that has them composed.
add_executable(backup_mac_spelling_test tests/backup_mac_spelling_test.cpp)
target_link_libraries(backup_mac_spelling_test PRIVATE seabass_core)
target_include_directories(backup_mac_spelling_test PRIVATE src)
target_link_libraries(backup_mac_spelling_test PRIVATE ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME backup_mac_spelling_test COMMAND backup_mac_spelling_test)

# #487: records that store path keys fold the keys they read again.
add_executable(stored_path_keys_test tests/stored_path_keys_test.cpp)
target_link_libraries(stored_path_keys_test PRIVATE seabass_core_testing)
target_include_directories(stored_path_keys_test PRIVATE src tests)
target_link_libraries(stored_path_keys_test PRIVATE ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME stored_path_keys_test COMMAND stored_path_keys_test)

# #486, #487: names a Mac lists and cannot read, through seams that stand in for macOS.
add_executable(backup_mac_names_test tests/backup_mac_names_test.cpp)
target_link_libraries(backup_mac_names_test PRIVATE seabass_core_testing)
target_include_directories(backup_mac_names_test PRIVATE src tests)
target_link_libraries(backup_mac_names_test PRIVATE ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME backup_mac_names_test COMMAND backup_mac_names_test)

# #484: a backup that could not read everything notes what it did not get, where Seabass 1.0 does not look.
add_executable(backup_not_read_note_test tests/backup_not_read_note_test.cpp)
target_link_libraries(backup_not_read_note_test PRIVATE seabass_core_testing)
target_include_directories(backup_not_read_note_test PRIVATE src tests)
target_link_libraries(backup_not_read_note_test PRIVATE ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME backup_not_read_note_test COMMAND backup_not_read_note_test)

add_executable(restore_over_old_log_test src/application/use_cases/clone_stick.cpp tests/restore_over_old_log_test.cpp)
target_link_libraries(restore_over_old_log_test PRIVATE seabass_core_testing)
target_include_directories(restore_over_old_log_test PRIVATE src tests)
target_link_libraries(restore_over_old_log_test PRIVATE ZLIB::ZLIB SQLite::SQLite3 ${CMAKE_DL_LIBS})
add_test(NAME restore_over_old_log_test COMMAND restore_over_old_log_test)
# 156 to 245 s as a rule, past CI's 300 on a slow runner (2026-12-28).
set_tests_properties(restore_over_old_log_test PROPERTIES TIMEOUT 1200)

# #518: another program at the Engine library while a restore prepares its covers.
add_executable(restore_cover_step_test tests/restore_cover_step_test.cpp)
target_link_libraries(restore_cover_step_test PRIVATE seabass_core_testing)
target_include_directories(restore_cover_step_test PRIVATE src tests)
target_link_libraries(restore_cover_step_test PRIVATE ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME restore_cover_step_test COMMAND restore_cover_step_test)

# #386: A full restore flushes the drive in groups (about 2000 files or 64 MB) and once more at the end, not per file or per folder.
add_executable(restore_flush_count_test tests/restore_flush_count_test.cpp)
target_include_directories(restore_flush_count_test PRIVATE src tests)
target_link_libraries(restore_flush_count_test PRIVATE seabass_core_testing ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME restore_flush_count_test COMMAND restore_flush_count_test)

# #308: Restore a stick backup with the target pulled at every durable step, then asked again.
add_executable(pulled_restore_sweep_test tests/pulled_restore_sweep_test.cpp)
target_include_directories(pulled_restore_sweep_test PRIVATE src tests)
target_link_libraries(pulled_restore_sweep_test PRIVATE seabass_core_testing ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME pulled_restore_sweep_test COMMAND pulled_restore_sweep_test)

# #232: a restore cut off by a pull and carried on ends byte for byte as an uncut one.
add_executable(restore_stick_backup_pulled_test tests/restore_stick_backup_pulled_test.cpp)
target_include_directories(restore_stick_backup_pulled_test PRIVATE src tests)
target_link_libraries(restore_stick_backup_pulled_test PRIVATE seabass_core_testing ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME restore_stick_backup_pulled_test COMMAND restore_stick_backup_pulled_test)

# #232: which files a player changed on the stick since a restore began.
add_executable(restore_library_stamps_test tests/restore_library_stamps_test.cpp)
target_include_directories(restore_library_stamps_test PRIVATE src tests)
target_link_libraries(restore_library_stamps_test PRIVATE seabass_core_testing ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME restore_library_stamps_test COMMAND restore_library_stamps_test)

# #308: Backup a stick with the stick pulled at every report, then asked again once it is back.
add_executable(pulled_backup_sweep_test tests/pulled_backup_sweep_test.cpp)
target_include_directories(pulled_backup_sweep_test PRIVATE src tests)
target_link_libraries(pulled_backup_sweep_test PRIVATE seabass_core_testing ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME pulled_backup_sweep_test COMMAND pulled_backup_sweep_test)

# #308: Clone a stick with the source or the target pulled at every report, then asked again.
add_executable(pulled_clone_sweep_test
    src/application/use_cases/clone_stick.cpp
    tests/pulled_clone_sweep_test.cpp
)
target_include_directories(pulled_clone_sweep_test PRIVATE src tests)
target_link_libraries(pulled_clone_sweep_test PRIVATE seabass_core_testing ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME pulled_clone_sweep_test COMMAND pulled_clone_sweep_test)

add_executable(archive_write_lock_test tests/archive_write_lock_test.cpp)
target_link_libraries(archive_write_lock_test PRIVATE seabass_core_testing)
target_include_directories(archive_write_lock_test PRIVATE src)
target_link_libraries(archive_write_lock_test PRIVATE ZLIB::ZLIB SQLite::SQLite3 Threads::Threads)
add_test(NAME archive_write_lock_test COMMAND archive_write_lock_test)

add_executable(clone_stick_test
    src/application/use_cases/clone_stick.cpp
    tests/clone_stick_test.cpp
)
target_link_libraries(clone_stick_test PRIVATE seabass_core_testing)
target_include_directories(clone_stick_test PRIVATE src)
target_link_libraries(clone_stick_test PRIVATE ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME clone_stick_test COMMAND clone_stick_test)

add_executable(clone_target_state_test tests/clone_target_state_test.cpp)
target_link_libraries(clone_target_state_test PRIVATE seabass_core)
target_include_directories(clone_target_state_test PRIVATE src)
target_link_libraries(clone_target_state_test PRIVATE ZLIB::ZLIB SQLite::SQLite3)
add_test(NAME clone_target_state_test COMMAND clone_target_state_test)

add_executable(pending_deletion_resolver_test
    src/application/use_cases/find_unreferenced_files.cpp
    src/infrastructure/stick_layout.cpp
    src/infrastructure/cleanup/pending_deletion_resolver.cpp
    tests/pending_deletion_resolver_test.cpp
)
target_link_libraries(pending_deletion_resolver_test PRIVATE seabass_core_testing)
target_include_directories(pending_deletion_resolver_test PRIVATE src)
add_test(NAME pending_deletion_resolver_test COMMAND pending_deletion_resolver_test)

# Cross-platform now, talks to libsqlcipher via runtime LoadLibrary/
# dlopen, same as seabass_core's own onelibrary sources above. Needs
# libsqlcipher's runtime library actually present on whichever machine
# runs this test (see the target_sources block above for package names).
add_executable(onelibrary_cue_writer_test tests/onelibrary_cue_writer_test.cpp)
target_link_libraries(onelibrary_cue_writer_test PRIVATE seabass_core_testing)
target_include_directories(onelibrary_cue_writer_test PRIVATE src)
target_link_libraries(onelibrary_cue_writer_test PRIVATE ZLIB::ZLIB)
if(NOT WIN32)
    target_link_libraries(onelibrary_cue_writer_test PRIVATE ${CMAKE_DL_LIBS})
endif()
target_compile_definitions(onelibrary_cue_writer_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME onelibrary_cue_writer_test COMMAND onelibrary_cue_writer_test)

# The CLI's own OneLibrary writers (sync, scan's cue consolidation) report a
# read-back that could not be made as "written but not checked" (#161):
# warning, log line, separate count. Console and the log come from the CLI's
# own sources, compiled in here the way seabass-cli links them.
add_executable(cli_onelibrary_write_report_test
    tests/cli_onelibrary_write_report_test.cpp
    src/cli/console.cpp
    src/infrastructure/logging/file_operation_log.cpp
)
target_link_libraries(cli_onelibrary_write_report_test PRIVATE seabass_core_testing)
target_include_directories(cli_onelibrary_write_report_test PRIVATE src tests "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(cli_onelibrary_write_report_test PRIVATE ZLIB::ZLIB)
if(NOT WIN32)
    target_link_libraries(cli_onelibrary_write_report_test PRIVATE ${CMAKE_DL_LIBS})
endif()
target_compile_definitions(cli_onelibrary_write_report_test PRIVATE SEABASS_SOURCE_DIR=\"${CMAKE_SOURCE_DIR}\")
add_test(NAME cli_onelibrary_write_report_test COMMAND cli_onelibrary_write_report_test)

# #308: the CLI refuses an "Apply?" answered after the library's stick was pulled and left an empty mount
# point. Drives the binary through a pseudo-terminal, so not on Windows.
if(NOT WIN32)
    add_executable(cli_library_gone_at_prompt_test tests/cli_library_gone_at_prompt_test.cpp)
    target_include_directories(cli_library_gone_at_prompt_test PRIVATE src tests)
    target_link_libraries(cli_library_gone_at_prompt_test PRIVATE seabass_core_testing)
    if(NOT APPLE)
        target_link_libraries(cli_library_gone_at_prompt_test PRIVATE util)
    endif()
    add_test(NAME cli_library_gone_at_prompt COMMAND cli_library_gone_at_prompt_test $<TARGET_FILE:seabass-cli>
             ${_cli_fixture})
    set_tests_properties(cli_library_gone_at_prompt PROPERTIES TIMEOUT 300)
endif()

# #472: a seabass-cli command that fails puts back what it wrote, and does not
# start without room for that. In the test's own process, which makes the
# stick full and lets writes fail; linked as seabass-cli itself is.
add_executable(cli_put_back_test
    tests/cli_put_back_test.cpp
    tests/cli_main_for_test.cpp
    src/cli/console.cpp
    src/cli/terminal_progress_reporter.cpp
    src/cli/damage_filesystem.cpp
    src/cli/undoable_write.cpp
)
target_include_directories(cli_put_back_test PRIVATE src tests)
target_link_libraries(cli_put_back_test PRIVATE seabass_core seabass_commit ZLIB::ZLIB SQLite::SQLite3)
if(NOT WIN32)
    target_link_libraries(cli_put_back_test PRIVATE ${CMAKE_DL_LIBS})
endif()
if(TARGET seabass_taglib)
    target_link_libraries(cli_put_back_test PRIVATE seabass_taglib)
endif()
if(TARGET seabass_audio_qt)
    target_link_libraries(cli_put_back_test PRIVATE seabass_audio_qt)
endif()
foreach(_case sync_onelibrary_fails sync_mirror_fails sync_onelibrary_row_fails sync_engine_fails sync_analysis_file_fails sync_damaged_tracks sync_damaged_engine_rows
        sync_put_back_fails sync_two_sticks sync_two_sticks_one_put_back_fails sync_no_room
        sync_after_unfinished_save sync_forced sync_forced_put_back consolidate_fails consolidate_no_room
        consolidate_not_taken consolidate_put_back_not_taken
        consolidate_room_to_the_byte consolidate_one_byte_short
        consolidate_engine_fails_after_rekordbox consolidate_engine_refused_after_rekordbox consolidate_two_sticks
        copy_grids_record_fails copy_grids_row_fails copy_grids_no_room let_player_analyse_fails
        let_player_analyse_locked let_player_analyse_moved_then_waveform
        let_player_analyse_rows_swapped export_xml_playlists_unread
        sync_after_export_playlists_unread)
    add_test(NAME cli_put_back_${_case} COMMAND cli_put_back_test ${CMAKE_SOURCE_DIR}/tests/fixtures ${_case})
    # A bare flag with no PATH would look for a real stick.
    set_tests_properties(cli_put_back_${_case} PROPERTIES
        ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen" TIMEOUT 300)
endforeach()

add_executable(onelibrary_playlist_tree_test tests/onelibrary_playlist_tree_test.cpp)
target_link_libraries(onelibrary_playlist_tree_test PRIVATE seabass_core_testing ZLIB::ZLIB)
target_include_directories(onelibrary_playlist_tree_test PRIVATE src tests)
if(NOT WIN32)
    target_link_libraries(onelibrary_playlist_tree_test PRIVATE ${CMAKE_DL_LIBS})
endif()
add_test(NAME onelibrary_playlist_tree_test COMMAND onelibrary_playlist_tree_test ${CMAKE_SOURCE_DIR}/tests/fixtures/onelibrary_playlist_tree)

add_executable(onelibrary_slash_name_playlists_test tests/onelibrary_slash_name_playlists_test.cpp)
target_link_libraries(onelibrary_slash_name_playlists_test PRIVATE seabass_core_testing ZLIB::ZLIB)
target_include_directories(onelibrary_slash_name_playlists_test PRIVATE src tests)
if(NOT WIN32)
    target_link_libraries(onelibrary_slash_name_playlists_test PRIVATE ${CMAKE_DL_LIBS})
endif()
add_test(NAME onelibrary_slash_name_playlists_test COMMAND onelibrary_slash_name_playlists_test ${CMAKE_SOURCE_DIR}/tests/fixtures/onelibrary_playlist_tree)

add_executable(pdb_add_track_test tests/pdb_add_track_test.cpp)
target_link_libraries(pdb_add_track_test PRIVATE seabass_core seabass_core_testing rekordbox_format ZLIB::ZLIB)
target_include_directories(pdb_add_track_test PRIVATE src tests)
add_test(NAME pdb_add_track_test COMMAND pdb_add_track_test ${CMAKE_SOURCE_DIR}/tests/fixtures/testshark_t73)

add_executable(pdb_row_index_test tests/pdb_row_index_test.cpp)
target_link_libraries(pdb_row_index_test PRIVATE seabass_core seabass_core_testing rekordbox_format ZLIB::ZLIB)
target_include_directories(pdb_row_index_test PRIVATE src tests)
add_test(NAME pdb_row_index_test COMMAND pdb_row_index_test ${CMAKE_SOURCE_DIR}/tests/fixtures/testshark_t73
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)

add_executable(pdb_row_encoding_test tests/pdb_row_encoding_test.cpp)
target_link_libraries(pdb_row_encoding_test PRIVATE seabass_core_testing)
target_include_directories(pdb_row_encoding_test PRIVATE src tests)
add_test(NAME pdb_row_encoding_test COMMAND pdb_row_encoding_test ${CMAKE_SOURCE_DIR}/tests/fixtures)

# The empty export.pdb and exportLibrary.db (#367) against rekordbox's own.
add_executable(empty_export_test tests/empty_export_test.cpp)
target_link_libraries(empty_export_test PRIVATE seabass_core_testing)
target_include_directories(empty_export_test PRIVATE src tests)
if(NOT WIN32)
    target_link_libraries(empty_export_test PRIVATE ${CMAKE_DL_LIBS})
endif()
add_test(NAME empty_export_test COMMAND empty_export_test ${CMAKE_SOURCE_DIR}/tests/fixtures/testshark_t73)

add_executable(onelibrary_add_track_test tests/onelibrary_add_track_test.cpp)
target_link_libraries(onelibrary_add_track_test PRIVATE seabass_core_testing ZLIB::ZLIB)
target_include_directories(onelibrary_add_track_test PRIVATE src tests)
if(NOT WIN32)
    target_link_libraries(onelibrary_add_track_test PRIVATE ${CMAKE_DL_LIBS})
endif()
add_test(NAME onelibrary_add_track_test COMMAND onelibrary_add_track_test ${CMAKE_SOURCE_DIR}/tests/fixtures/testshark_t73)

add_executable(genre_readers_test tests/genre_readers_test.cpp)
target_link_libraries(genre_readers_test PRIVATE seabass_core seabass_core_testing rekordbox_format DjInterop SQLite::SQLite3 ZLIB::ZLIB)
target_include_directories(genre_readers_test PRIVATE src tests)
if(NOT WIN32)
    target_link_libraries(genre_readers_test PRIVATE ${CMAKE_DL_LIBS})
endif()
add_test(NAME genre_readers_test COMMAND genre_readers_test ${CMAKE_SOURCE_DIR}/tests/fixtures/testshark_t73)

# My Tags (#369): what they mean once read, and the two readers.
add_executable(my_tags_test tests/my_tags_test.cpp)
target_include_directories(my_tags_test PRIVATE src)
target_link_libraries(my_tags_test PRIVATE seabass_core)
add_test(NAME my_tags_test COMMAND my_tags_test)

add_executable(my_tag_readers_test tests/my_tag_readers_test.cpp)
target_link_libraries(my_tag_readers_test PRIVATE seabass_core seabass_core_testing rekordbox_format ZLIB::ZLIB)
target_include_directories(my_tag_readers_test PRIVATE src tests)
if(NOT WIN32)
    target_link_libraries(my_tag_readers_test PRIVATE ${CMAKE_DL_LIBS})
endif()
add_test(NAME my_tag_readers_test COMMAND my_tag_readers_test ${CMAKE_SOURCE_DIR}/tests/fixtures)

add_executable(pdb_damaged_entries_test tests/pdb_damaged_entries_test.cpp)
target_link_libraries(pdb_damaged_entries_test PRIVATE seabass_core seabass_core_testing rekordbox_format ZLIB::ZLIB)
target_include_directories(pdb_damaged_entries_test PRIVATE src tests)
add_test(NAME pdb_damaged_entries_test COMMAND pdb_damaged_entries_test ${CMAKE_SOURCE_DIR}/tests/fixtures/testshark_t73)

# A text whose length runs past its page costs that text or its row (#566).
add_executable(pdb_damaged_text_test tests/pdb_damaged_text_test.cpp)
target_link_libraries(pdb_damaged_text_test PRIVATE seabass_core seabass_core_testing rekordbox_format ZLIB::ZLIB)
target_include_directories(pdb_damaged_text_test PRIVATE src tests)
add_test(NAME pdb_damaged_text_test COMMAND pdb_damaged_text_test ${CMAKE_SOURCE_DIR}/tests/fixtures/testshark_t73)

add_executable(pdb_genre_write_test tests/pdb_genre_write_test.cpp)
target_link_libraries(pdb_genre_write_test PRIVATE seabass_core seabass_core_testing rekordbox_format ZLIB::ZLIB)
target_include_directories(pdb_genre_write_test PRIVATE src tests)
add_test(NAME pdb_genre_write_test COMMAND pdb_genre_write_test ${CMAKE_SOURCE_DIR}/tests/fixtures/testshark_t73)

add_executable(onelibrary_genre_write_test tests/onelibrary_genre_write_test.cpp)
target_link_libraries(onelibrary_genre_write_test PRIVATE seabass_core seabass_core_testing ZLIB::ZLIB)
target_include_directories(onelibrary_genre_write_test PRIVATE src tests)
if(NOT WIN32)
    target_link_libraries(onelibrary_genre_write_test PRIVATE ${CMAKE_DL_LIBS})
endif()
add_test(NAME onelibrary_genre_write_test COMMAND onelibrary_genre_write_test ${CMAKE_SOURCE_DIR}/tests/fixtures/testshark_t73)

add_executable(onelibrary_cue_writer_adapter_test tests/onelibrary_cue_writer_adapter_test.cpp)
target_link_libraries(onelibrary_cue_writer_adapter_test PRIVATE seabass_core_testing)
target_include_directories(onelibrary_cue_writer_adapter_test PRIVATE src)
target_link_libraries(onelibrary_cue_writer_adapter_test PRIVATE ZLIB::ZLIB)
if(NOT WIN32)
    target_link_libraries(onelibrary_cue_writer_adapter_test PRIVATE ${CMAKE_DL_LIBS})
endif()
add_test(NAME onelibrary_cue_writer_adapter_test COMMAND onelibrary_cue_writer_adapter_test)

# Covers OneLibraryReader::readAll(), the read side (content/artist/key/
# image/playlist/cue joins), independent of the write-path fixture above.
add_executable(onelibrary_reader_test tests/onelibrary_reader_test.cpp)
target_link_libraries(onelibrary_reader_test PRIVATE seabass_core_testing)
target_include_directories(onelibrary_reader_test PRIVATE src)
target_link_libraries(onelibrary_reader_test PRIVATE ZLIB::ZLIB)
if(NOT WIN32)
    target_link_libraries(onelibrary_reader_test PRIVATE ${CMAKE_DL_LIBS})
endif()
add_test(NAME onelibrary_reader_test COMMAND onelibrary_reader_test)

# Reads of OneLibrary at the same moment all get their rows: a read
# waits for the first connection to a fresh read copy to set it up
# (SqlCipherDb::BusyTimeoutMs), it is not refused with "database is
# locked".
add_executable(onelibrary_reads_together_test tests/onelibrary_reads_together_test.cpp)
target_link_libraries(onelibrary_reads_together_test PRIVATE seabass_core_testing Threads::Threads)
target_include_directories(onelibrary_reads_together_test PRIVATE src tests)
target_link_libraries(onelibrary_reads_together_test PRIVATE ZLIB::ZLIB)
if(NOT WIN32)
    target_link_libraries(onelibrary_reads_together_test PRIVATE ${CMAKE_DL_LIBS})
endif()
add_test(NAME onelibrary_reads_together_test COMMAND onelibrary_reads_together_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(onelibrary_reads_together_test PROPERTIES LABELS "integration")

# And a write waits for another connection's write.
add_executable(onelibrary_write_waits_test tests/onelibrary_write_waits_test.cpp)
target_link_libraries(onelibrary_write_waits_test PRIVATE seabass_core_testing Threads::Threads ZLIB::ZLIB)
target_include_directories(onelibrary_write_waits_test PRIVATE src tests)
if(NOT WIN32)
    target_link_libraries(onelibrary_write_waits_test PRIVATE ${CMAKE_DL_LIBS})
endif()
add_test(NAME onelibrary_write_waits_test COMMAND onelibrary_write_waits_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(onelibrary_write_waits_test PROPERTIES LABELS "integration")

# SQLCipher is loaded for each read and write: 400 times in one process.
add_executable(sqlcipher_load_again_test tests/sqlcipher_load_again_test.cpp)
target_link_libraries(sqlcipher_load_again_test PRIVATE seabass_core_testing)
target_include_directories(sqlcipher_load_again_test PRIVATE src tests)
if(NOT WIN32)
    target_link_libraries(sqlcipher_load_again_test PRIVATE ${CMAKE_DL_LIBS})
endif()
add_test(NAME sqlcipher_load_again_test COMMAND sqlcipher_load_again_test)

# Issue #59: OneLibrary's cues are its analysis files', read, written and
# paired for Sync as such, on a copy of the anonymized fixture.
add_executable(onelibrary_anlz_cues_test tests/onelibrary_anlz_cues_test.cpp)
target_link_libraries(onelibrary_anlz_cues_test PRIVATE seabass_core_testing)
target_include_directories(onelibrary_anlz_cues_test PRIVATE src tests)
target_link_libraries(onelibrary_anlz_cues_test PRIVATE ZLIB::ZLIB)
if(NOT WIN32)
    target_link_libraries(onelibrary_anlz_cues_test PRIVATE ${CMAKE_DL_LIBS})
endif()
add_test(NAME onelibrary_anlz_cues_test COMMAND onelibrary_anlz_cues_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(onelibrary_anlz_cues_test PROPERTIES LABELS "integration")

# --- Integration suite: the real use cases against whole real libraries ---
# --- -- slower, and tagged with the CTest LABEL "integration" so they ---
# --- can be selected (`ctest -L integration`) or excluded (`ctest -LE ---
# --- integration`). A label excludes nothing on its own: a bare ---
# --- `ctest` runs these too, and is the run that counts. See ---
# --- docs/testing.md and docs/real-data-testing.md. Links the whole ---
# --- seabass_core (unlike every test above, which links just the ---
# --- handful of .cpp files it needs) since this genuinely exercises ---
# --- most of the real app's read/write/sync/stats/consistency ---
# --- machinery together, the same way seabass-cli itself does. ---

# The corpus runner: the committed anonymized fixture plus every set under
# $SEABASS_CORPUS (real, un-anonymized libraries extracted with
# tools/extract_testdata -- see docs/real-data-testing.md). Qt-free, runs
# from local disk, asserts read-backs and work counts rather than seconds.
# Each set records its own expected counts in SET-EXPECTATIONS.txt beside
# it, so a real library nobody inspects by hand still gets a regression
# guard on what the readers return.
# Checks an anonymized export against the promise its manifest makes.
# The export flow calls the same function before it writes the zip; this
# is for checking an export somebody already produced.
# Copies a real stick's library metadata into the local corpus directory,
# verbatim and NOT anonymized. C++ rather than a shell script because the
# same program has to run on Windows and eventually macOS.
add_executable(extract_testdata tools/extract_testdata.cpp)
target_include_directories(extract_testdata PRIVATE src)
target_link_libraries(extract_testdata PRIVATE seabass_core)

add_executable(verify_anonymized_export tools/verify_anonymized_export.cpp)
target_include_directories(verify_anonymized_export PRIVATE src)
target_link_libraries(verify_anonymized_export PRIVATE seabass_core)

# Release rig: restore a reference full stick backup onto a test stick and
# prove it arrived -- nothing left to restore, and every catalog file matches
# the backup's manifest checksums. Reads only, apart from the restore itself.
add_executable(rig_restore tools/rig_restore.cpp)
target_include_directories(rig_restore PRIVATE src)
target_link_libraries(rig_restore PRIVATE seabass_core)

# Release rig: the read-only paths on a restored test stick -- catalog counts,
# Library Health, stray cues and duplicates, timed -- without writing to it.
# #62 hardware check: edits TESTRIG's export.pdb playlists with
# PdbRowWriter so a player can show the result.
# Read-only: counts what Seabass builds before 6e0f1c09 / 05d71bbd (up to
# the 0.7.12 and 0.7.13 alphas) left on a stick (#55, #56), with the checks
# Library Health had until 2026-10-04.
add_executable(stick_damage_audit tools/stick_damage_audit.cpp)
target_include_directories(stick_damage_audit PRIVATE src)
target_link_libraries(stick_damage_audit PRIVATE seabass_core rekordbox_format)
if(SEABASS_BASH)
    add_test(NAME stick_damage_audit_test
        COMMAND ${SEABASS_BASH} ${CMAKE_CURRENT_SOURCE_DIR}/tests/stick_damage_audit_test.sh $<TARGET_FILE:stick_damage_audit>)
endif()

add_executable(pdb_playlist_edit tools/pdb_playlist_edit.cpp)
target_include_directories(pdb_playlist_edit PRIVATE src)
target_link_libraries(pdb_playlist_edit PRIVATE seabass_core rekordbox_format)

# #50: what readMp3LeadIn() and the lead-in model make of each MP3 given
# (tests/fixtures/mp3-click, tests/fixtures/mp3-lead-in, or real files).
add_executable(mp3_lead_in_dump tools/mp3_lead_in_dump.cpp)
target_link_libraries(mp3_lead_in_dump PRIVATE seabass_mp3_lead_in)

# #50, the lead-in model against the decoders it describes: decodes each
# click MP3 with libmpg123 (as rekordbox) and libavformat/libavcodec (as
# Engine), measures the lag between the two clicks and compares it with
# engineToRekordboxOffsetMs(). Built only where the four libraries and
# their headers are; without them the check is not registered at all.
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(SEABASS_MP3_DECODERS QUIET IMPORTED_TARGET libmpg123 libavformat libavcodec libavutil)
endif()
if(SEABASS_MP3_DECODERS_FOUND)
    seabass_pkg_built_for_compiler(SEABASS_MP3_DECODERS _seabass_mp3_decoders_usable)
    if(NOT _seabass_mp3_decoders_usable)
        set(SEABASS_MP3_DECODERS_FOUND FALSE)
    endif()
endif()
if(SEABASS_MP3_DECODERS_FOUND)
    message(STATUS "mp3_decoder_offset_check: built (libmpg123, libavformat, libavcodec, libavutil found)")
    add_executable(mp3_decoder_offset_check tools/mp3_decoder_offset_check.cpp)
    target_link_libraries(mp3_decoder_offset_check PRIVATE seabass_mp3_lead_in PkgConfig::SEABASS_MP3_DECODERS)
    file(GLOB SEABASS_MP3_CLICK_FILES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/fixtures/mp3-click/*.mp3)
    add_test(NAME mp3_decoder_offset_check_test
        COMMAND mp3_decoder_offset_check ${SEABASS_MP3_CLICK_FILES})
else()
    message(STATUS "mp3_decoder_offset_check: NOT built, test mp3_decoder_offset_check_test not registered "
        "(needs pkg-config modules libmpg123 libavformat libavcodec libavutil)")
endif()

# #50 layer 3: for every MP3 both catalogs on a stick hold, the first beat
# and hot cues as rekordbox and Engine each analysed them, and the
# residual left after the lead-in correction. Reads only.
add_executable(click_positions tools/click_positions.cpp)
target_include_directories(click_positions PRIVATE src tools)
target_link_libraries(click_positions PRIVATE seabass_core)
add_executable(click_positions_test tests/click_positions_test.cpp)
target_include_directories(click_positions_test PRIVATE src tests)
target_link_libraries(click_positions_test PRIVATE seabass_core)
add_test(NAME click_positions_test COMMAND click_positions_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/one_stick_two_catalogs
    ${CMAKE_SOURCE_DIR}/tests/fixtures/mp3-click/click-D-lame-44100.mp3
    $<TARGET_FILE:click_positions>)
set_tests_properties(click_positions_test PROPERTIES LABELS "integration"
    ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

add_executable(rig_read tools/rig_read.cpp)
target_include_directories(rig_read PRIVATE src)
target_link_libraries(rig_read PRIVATE seabass_core)

# X3: plants a directory where a track's file should be, and asks whether
# the app tells anyone. Needs the catalog readers, like rig_read.
add_executable(rig_file_failure tools/rig_file_failure.cpp)
target_include_directories(rig_file_failure PRIVATE src)
target_link_libraries(rig_file_failure PRIVATE seabass_core)

# X5 (#103): moves one track's file to another folder on the stick and asks
# whether the moved-file check finds it, with one high-confidence match,
# and finds nothing once it is back. Needs the catalog readers, like X3.
add_executable(rig_moved_file tools/rig_moved_file.cpp)
target_include_directories(rig_moved_file PRIVATE src)
target_link_libraries(rig_moved_file PRIVATE seabass_core)

# X3 and X5 on a folder laid out as a stick, so the normal rig round does
# not need them on a real one.
add_executable(rig_checks_on_folder_test tests/rig_checks_on_folder_test.cpp)
target_include_directories(rig_checks_on_folder_test PRIVATE src tests)
target_link_libraries(rig_checks_on_folder_test PRIVATE seabass_core Qt6::Core)
set(RIG_FOLDER_FIXTURE ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/one_stick_two_catalogs)
add_test(NAME rig_file_failure_on_folder_test
    COMMAND rig_checks_on_folder_test ${RIG_FOLDER_FIXTURE} $<TARGET_FILE:rig_file_failure>)
add_test(NAME rig_moved_file_on_folder_test
    COMMAND rig_checks_on_folder_test ${RIG_FOLDER_FIXTURE} $<TARGET_FILE:rig_moved_file>)
add_test(NAME rig_moved_file_decoy_on_folder_test
    COMMAND rig_checks_on_folder_test ${RIG_FOLDER_FIXTURE} $<TARGET_FILE:rig_moved_file> decoy)
set_tests_properties(rig_file_failure_on_folder_test rig_moved_file_on_folder_test rig_moved_file_decoy_on_folder_test
    PROPERTIES ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1" TIMEOUT 1200)

# Issue #1: rewrites the My Tag names in an exportExt.pdb in place, so a
# real one can be kept as a fixture instead of deleted. Separate from the
# anonymizer so a fixture can be regenerated from a stick on its own.
add_executable(anonymize_export_ext tools/anonymize_export_ext.cpp)
target_include_directories(anonymize_export_ext PRIVATE src)
target_link_libraries(anonymize_export_ext PRIVATE seabass_core)

# Create Engine Library, headless: build a candidate library from a stick's
# rekordbox export into a folder, at a chosen schema generation, and read it
# back. The feature is otherwise GUI-only and needs real hardware to judge.
add_executable(make_engine_library tools/make_engine_library.cpp)
target_include_directories(make_engine_library PRIVATE src)
# On Windows seabass_core's own sqlite3 include is PRIVATE (see the
# WIN32 branch above), so a direct #include <sqlite3.h> here needs its
# own link to the PUBLIC SQLite::SQLite3 alias; elsewhere seabass_core
# already exposes it PUBLIC, so this is a harmless no-op there.
target_link_libraries(make_engine_library PRIVATE seabass_core SQLite::SQLite3)
# The sample rate of a cued file that is not an MP3 (an MP3's comes from
# its header): read with TagLib when the build has it.
if(TARGET seabass_taglib)
    target_link_libraries(make_engine_library PRIVATE seabass_taglib)
endif()

# Track analysis (docs/track-analysis-plan.md). Synthetic tracks with a
# known grid, made when a test or the benchmark runs: a library for tools
# and tests, never shipped. Rendering is the hot loop of every test that
# uses one, so it is built optimised even in a Debug build, as the
# cross-correlation above is.
add_library(seabass_synth_track STATIC tools/synth_track/synth_track.cpp)
target_include_directories(seabass_synth_track PUBLIC src tools)
# A beat is the analysis library's type (domain/beat_grid.hpp).
target_link_libraries(seabass_synth_track PUBLIC musicanalyze)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(tools/synth_track/synth_track.cpp PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Debug>:-O2>")
endif()
add_executable(synth_track tools/synth_track/synth_track_main.cpp)
target_link_libraries(synth_track PRIVATE seabass_synth_track)

# The grid comparison on grids whose answer is known by construction.
add_executable(beat_grid_comparison_test tests/beat_grid_comparison_test.cpp)
target_link_libraries(beat_grid_comparison_test PRIVATE seabass_core_testing)
target_include_directories(beat_grid_comparison_test PRIVATE src)
add_test(NAME beat_grid_comparison_test COMMAND beat_grid_comparison_test)

# The synthetic tracks against their own description: the same seed gives
# the same track, the grid follows the tempo programme, and the drums are
# in the audio where the grid says.
add_executable(synth_track_test tests/synth_track_test.cpp)
target_link_libraries(synth_track_test PRIVATE seabass_synth_track)
add_test(NAME synth_track_test COMMAND synth_track_test)

# Seabass's own grid analyser on the generated tracks, whose grids are
# known: the tempo, the place of the beat, and the tracks it must not put
# half a beat out.
add_executable(seabass_grid_analyser_test tests/seabass_grid_analyser_test.cpp)
target_include_directories(seabass_grid_analyser_test PRIVATE src tools)
target_link_libraries(seabass_grid_analyser_test PRIVATE seabass_core seabass_synth_track)
add_test(NAME seabass_grid_analyser_test COMMAND seabass_grid_analyser_test)

# Phase 5: Seabass's key detector on audio made for the test, whose key is
# known: chords in every key, off concert pitch, at other sample rates.
add_executable(key_from_audio_test tests/key_from_audio_test.cpp)
target_include_directories(key_from_audio_test PRIVATE src tools)
target_link_libraries(key_from_audio_test PRIVATE seabass_core seabass_synth_track)
add_test(NAME key_from_audio_test COMMAND key_from_audio_test)
# Two minutes on an idle laptop: more than five on a busy CI runner.
set_tests_properties(key_from_audio_test PROPERTIES TIMEOUT 1200)

# Matching's mix measures of one file, as its listen pass takes them
# (tools/mix_measure.cpp says how).
if(TARGET seabass_audio_qt)
    add_executable(mix_measure tools/mix_measure.cpp src/gui/mix_fit_listen.cpp src/gui/analysis_resources.cpp)
    target_include_directories(mix_measure PRIVATE src)
    target_link_libraries(mix_measure PRIVATE seabass_core seabass_audio_qt Qt6::Core Threads::Threads)
    # A grid line that is not a beat is said, never read as a beat at 0 ms.
    add_test(NAME mix_measure_refuses_a_bad_grid COMMAND mix_measure no-such-audio.wav
        ${CMAKE_SOURCE_DIR}/tests/fixtures/mix/bad_grid.tsv)
    set_tests_properties(mix_measure_refuses_a_bad_grid PROPERTIES PASS_REGULAR_EXPRESSION "bad_grid.tsv:2: not a beat"
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
    # --stats keeps what the grid-fit rules measured on a refused grid, and
    # which refused it, the on-beat ratio among them: a click track (a
    # click every 500 ms from 1 s) on a grid half a beat out of it.
    # kicks_within_reach may read null there: the grid is half a beat out,
    # so the 150 ms looked at around each beat holds only the stretch
    # between the clicks, where the climbAfter edge rule leaves no climb,
    # and there is nothing to divide by (MixGridFit keeps none then).
    # kicks_on_the_beat reads 0 there and is allowed null for the same
    # reason elsewhere.
    add_test(NAME mix_measure_stats_on_a_refused_grid COMMAND mix_measure --stats
        ${CMAKE_SOURCE_DIR}/tests/fixtures/cue-offsets/stick/Contents/UnknownArtist/UnknownAlbum/beats-A-notag-44100.mp3
        ${CMAKE_SOURCE_DIR}/tests/fixtures/mix/clicks_half_beat_out.tsv)
    set_tests_properties(mix_measure_stats_on_a_refused_grid PROPERTIES PASS_REGULAR_EXPRESSION
        "\"error\":\"grid does not fit\".*\"on_beat\":[0-9][^,]*,\"kicks_within_reach\":(null|[0-9][^,]*),\"kicks_on_the_beat\":(null|[0-9][^,]*),\"low_on_the_beat\":[0-9][^,]*,\"low_in_both_places\":[0-9][^,]*,\"band_on_the_beat\":\\[[^]]*\\],\"refused_by\":\\[[^]]*\"on_beat\""
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

# Phase 1's benchmark: rekordbox's grids against Engine's on a stick, and
# every registered analyser against synthetic tracks. Reads only. The
# test runs its self-check: an oracle that answers the true grid moved by
# a set amount must come back as exactly that shift, constant grids and
# moving ones alike.
add_executable(analysis_benchmark tools/analysis_benchmark.cpp)
target_include_directories(analysis_benchmark PRIVATE src tools)
target_link_libraries(analysis_benchmark PRIVATE seabass_core seabass_synth_track)
add_test(NAME analysis_benchmark_synth_check COMMAND analysis_benchmark synth --preset all --shift-ms 7.25 --check)
add_test(NAME analysis_benchmark_synth_check_negative COMMAND analysis_benchmark synth --preset all --shift-ms -0.5
    --check)
# The libraries mode on a scratch stick with a planted MP3 and grid: the
# lead-in correction applied, the planted residual found, the stick left
# as it was.
add_executable(analysis_benchmark_libraries_test tests/analysis_benchmark_libraries_test.cpp)
target_include_directories(analysis_benchmark_libraries_test PRIVATE src tests)
target_link_libraries(analysis_benchmark_libraries_test PRIVATE seabass_core)
add_test(NAME analysis_benchmark_libraries_test COMMAND analysis_benchmark_libraries_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/one_stick_two_catalogs
    ${CMAKE_SOURCE_DIR}/tests/fixtures/mp3-click/click-D-lame-44100.mp3
    $<TARGET_FILE:analysis_benchmark>)
set_tests_properties(analysis_benchmark_libraries_test PROPERTIES LABELS "integration"
    ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")

# The decoder behind the PcmSource port, against the click MP3s, the
# alignment WAVs and a synthetic track written as a WAV. Scratch files go
# to the build tree, not /tmp.
if(TARGET seabass_audio_qt)
    add_executable(qt_multimedia_pcm_source_test tests/qt_multimedia_pcm_source_test.cpp)
    target_include_directories(qt_multimedia_pcm_source_test PRIVATE src)
    target_link_libraries(qt_multimedia_pcm_source_test PRIVATE seabass_audio_qt seabass_synth_track seabass_mp3_lead_in
        Qt6::Core)
    add_test(NAME qt_multimedia_pcm_source_test COMMAND qt_multimedia_pcm_source_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/mp3-click ${CMAKE_SOURCE_DIR}/tests/fixtures/alignment
        ${CMAKE_BINARY_DIR}/test-scratch)
    set_tests_properties(qt_multimedia_pcm_source_test PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
    # The other three decoders start again after a start that gave
    # nothing, as the PCM source does.
    add_executable(qt_decoder_start_test tests/qt_decoder_start_test.cpp)
    target_include_directories(qt_decoder_start_test PRIVATE src)
    target_link_libraries(qt_decoder_start_test PRIVATE seabass_audio_qt seabass_core Qt6::Core)
    add_test(NAME qt_decoder_start_test COMMAND qt_decoder_start_test ${CMAKE_SOURCE_DIR}/tests/fixtures/alignment)
    set_tests_properties(qt_decoder_start_test PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

    # The decoder on FFmpeg's libraries, compared sample for sample with
    # Qt Multimedia's (ticket 154).
    if(TARGET seabass_audio_ffmpeg)
        add_executable(ffmpeg_pcm_source_test tests/ffmpeg_pcm_source_test.cpp)
        target_include_directories(ffmpeg_pcm_source_test PRIVATE src tests)
        target_link_libraries(ffmpeg_pcm_source_test PRIVATE seabass_audio_ffmpeg seabass_audio_qt Qt6::Core)
        add_test(NAME ffmpeg_pcm_source_test COMMAND ffmpeg_pcm_source_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/alignment ${CMAKE_SOURCE_DIR}/tests/fixtures/mp3-click
            ${CMAKE_SOURCE_DIR}/tests/fixtures/decoders)
        set_tests_properties(ffmpeg_pcm_source_test PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
        # And the three classes that decode for something other than
        # analysis, each through both decoders.
        add_executable(ffmpeg_decoders_test tests/ffmpeg_decoders_test.cpp)
        target_include_directories(ffmpeg_decoders_test PRIVATE src tests)
        target_link_libraries(ffmpeg_decoders_test PRIVATE seabass_audio_qt seabass_core Qt6::Core)
        add_test(NAME ffmpeg_decoders_test COMMAND ffmpeg_decoders_test
            ${CMAKE_SOURCE_DIR}/tests/fixtures/alignment ${CMAKE_SOURCE_DIR}/tests/fixtures/mp3-click
            ${CMAKE_SOURCE_DIR}/tests/fixtures/decoders)
        set_tests_properties(ffmpeg_decoders_test PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
    endif()
endif()

# Keeping a recording: WAVs the test writes (tones and noise, 16 and 24
# bit, mono and stereo, four rates) encoded to FLAC and decoded back, the
# refusals (cut short, not a WAV, a target that exists, a folder in the
# way, a cancel), and the tags and cover written and read back. No
# encoding backend is a FAIL, not a skip. The long run encodes a WAV of
# several minutes in a process of its own, so that its peak memory is the
# encoder's.
if(TARGET seabass_recording_qt)
    add_executable(recording_encoder_test tests/recording_encoder_test.cpp)
    target_include_directories(recording_encoder_test PRIVATE src)
    target_link_libraries(recording_encoder_test PRIVATE seabass_recording_qt Qt6::Core)
    # Both checks in one binary (setOwnDecoderInUseForTesting), and the
    # reader's integers on their own.
    if(TARGET seabass_audio_ffmpeg)
        target_link_libraries(recording_encoder_test PRIVATE seabass_audio_qt seabass_audio_ffmpeg)
    endif()
    add_test(NAME recording_encoder_test COMMAND recording_encoder_test ${CMAKE_BINARY_DIR}/test-scratch)
    add_test(NAME recording_encoder_long_test COMMAND recording_encoder_test ${CMAKE_BINARY_DIR}/test-scratch --long)
    set_tests_properties(recording_encoder_test recording_encoder_long_test PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 300)

    # Keep this recording through its controller with the real encoder,
    # cover preparer and tag writer on short WAVs the test writes: the
    # tagged FLAC, the progress, the queue, a cancel and the controller
    # destroyed mid-job.
    if(SEABASS_TESTS)
        add_executable(keep_recording_controller_test
            src/gui/keep_recording_controller.cpp
            src/gui/recordings_changes.cpp
            src/gui/sleep_inhibitor.cpp
            tests/keep_recording_controller_test.cpp)
        target_include_directories(keep_recording_controller_test PRIVATE src tests)
        target_link_libraries(keep_recording_controller_test PRIVATE seabass_gui_edit_session_testing seabass_edit
            seabass_recording_qt Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml Qt6::Test)
        # The test's own decoder (recording_test_support.hpp: decodeAll).
        if(TARGET seabass_audio_ffmpeg)
            target_link_libraries(keep_recording_controller_test PRIVATE seabass_audio_qt seabass_audio_ffmpeg)
        endif()
        if(UNIX AND NOT APPLE)
            target_link_libraries(keep_recording_controller_test PRIVATE Qt6::DBus)
        endif()
        add_test(NAME keep_recording_controller_test COMMAND keep_recording_controller_test
            ${CMAKE_BINARY_DIR}/test-scratch)
        set_tests_properties(keep_recording_controller_test PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;SEABASS_IGNORE_REMOVABLE_MEDIA=1" TIMEOUT 1200)
    endif()

    add_executable(recording_tag_writer_test tests/recording_tag_writer_test.cpp)
    target_include_directories(recording_tag_writer_test PRIVATE src)
    target_link_libraries(recording_tag_writer_test PRIVATE seabass_recording_qt Qt6::Core Qt6::Gui)
    if(TARGET seabass_audio_ffmpeg)
        target_link_libraries(recording_tag_writer_test PRIVATE seabass_audio_qt seabass_audio_ffmpeg)
    endif()
    add_test(NAME recording_tag_writer_test COMMAND recording_tag_writer_test ${CMAKE_BINARY_DIR}/test-scratch)
    set_tests_properties(recording_tag_writer_test PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

# Phase 2's baseline: Mixxx's beat and key analysis on qm-dsp, fetched at
# configure time, in analysis_benchmark and its tests only (see
# cmake/SeabassAnalysisBaseline.cmake). Off by default, and with it off
# neither the tool nor the test list changes. The audio mode decodes real
# files, so it needs the Qt audio library as well.
option(SEABASS_ANALYSIS_BASELINE "Build Mixxx's analysis (qm-dsp, fetched) into analysis_benchmark, for measuring" OFF)
if(SEABASS_ANALYSIS_BASELINE)
    include(cmake/SeabassAnalysisBaseline.cmake)
    target_link_libraries(analysis_benchmark PRIVATE seabass_analysis_baseline)
    target_compile_definitions(analysis_benchmark PRIVATE SEABASS_ANALYSIS_BASELINE)
    if(TARGET seabass_audio_qt)
        target_link_libraries(analysis_benchmark PRIVATE seabass_audio_qt Qt6::Core)
        target_compile_definitions(analysis_benchmark PRIVATE SEABASS_ANALYSIS_AUDIO)
    endif()
    # The three beat analysers on generated tracks, the ported ironing on
    # beat lists made by hand, and the key detector on a generated track.
    add_executable(analysis_baseline_test tests/analysis_baseline_test.cpp)
    target_link_libraries(analysis_baseline_test PRIVATE seabass_analysis_baseline seabass_synth_track seabass_core)
    add_test(NAME analysis_baseline_test COMMAND analysis_baseline_test)
endif()

# Hardware probe for Copy Beat Grids: a grid of the caller's making on one
# Engine row, through the feature's own writer, to ask a player what a
# copied grid on a click track cannot (does it play by this grid at all).
add_executable(beat_grid_probe tools/beat_grid_probe.cpp)
target_include_directories(beat_grid_probe PRIVATE src)
target_link_libraries(beat_grid_probe PRIVATE seabass_core SQLite::SQLite3)
# --anlz reads the audio file's own sample count, as the page does.
if(TARGET seabass_taglib)
    target_link_libraries(beat_grid_probe PRIVATE seabass_taglib)
endif()

# Calibration check for the rekordbox-to-Denon overview conversion: runs
# domain/engine_overview over reference tracks made by the measuring
# scripts and compares with what those predicted and what the player
# wrote. The reference tracks are real ones from a private library and so
# are not in the repository, which is why this is not a test.
add_executable(waveform_calibration_check
    src/domain/engine_overview.cpp
    tools/waveform_calibration_check.cpp
)
target_include_directories(waveform_calibration_check PRIVATE src)
target_link_libraries(waveform_calibration_check PRIVATE Qt6::Core ZLIB::ZLIB)

# Release rig: a full stick backup as the app takes it, then verified, checked
# for holes, previewed for leftovers and compared with the stick's catalogs.
add_executable(rig_backup tools/rig_backup.cpp)
target_include_directories(rig_backup PRIVATE src)
target_link_libraries(rig_backup PRIVATE seabass_core)

# Release rig: the emergency copy of a damaged, read-only stick and its restore
# (issue #36). Needs a stick that is really damaged; see the tool's header.
add_executable(rig_salvage tools/rig_salvage.cpp)
target_include_directories(rig_salvage PRIVATE src)
target_link_libraries(rig_salvage PRIVATE seabass_core)

# Release rig: compact a full stick backup; it must shrink by exactly the dead
# space it reported and still verify with the same entries.
# Release rig: the filesystem repair, end to end, on a FAT32 loopback image
# this tool damages itself -- no stick, no root. Not built on Windows: see
# the file's own header.
if(NOT WIN32)
    add_executable(rig_fs_repair tools/rig_fs_repair.cpp)
    target_include_directories(rig_fs_repair PRIVATE src)
    target_link_libraries(rig_fs_repair PRIVATE seabass_core)
endif()

# D1: formats a real stick, so it is built everywhere the rig runs but
# only ever erases anything when handed --execute.
# The rig half of issue #42: reads only, so it is built and run
# everywhere, and it is what makes a save that re-arms the player's
# import prompt fail a round instead of surfacing on a player weeks later.
add_executable(rig_import_prompt tools/rig_import_prompt.cpp)
target_include_directories(rig_import_prompt PRIVATE src)
target_link_libraries(rig_import_prompt PRIVATE seabass_core)

# Hardware probe: what a Denon player's "update the Rekordbox library"
# prompt does to the Engine side when accepted. Plants a matrix of
# differences, records a stick, compares two records; see
# docs/engine-import-prompt.md. SQLite::SQLite3 for the direct
# #include <sqlite3.h>, as make_engine_library.
add_executable(engine_import_probe tools/engine_import_probe.cpp tools/engine_import_probe_onelibrary.cpp)
target_include_directories(engine_import_probe PRIVATE src tools)
target_link_libraries(engine_import_probe PRIVATE seabass_core SQLite::SQLite3)

add_executable(rig_format tools/rig_format.cpp)
target_include_directories(rig_format PRIVATE src)
target_link_libraries(rig_format PRIVATE seabass_core)

add_executable(rig_compact tools/rig_compact.cpp)
target_include_directories(rig_compact PRIVATE src)
target_link_libraries(rig_compact PRIVATE seabass_core)

# Release rig: move one copy of a duplicate aside so Library Health
# has something to repair, and put it back.
add_executable(rig_plant_repairable tools/rig_plant_repairable.cpp)
target_include_directories(rig_plant_repairable PRIVATE src)
target_link_libraries(rig_plant_repairable PRIVATE seabass_core)

# Release rig: write OneLibrary cue-table rows the analysis file does not
# hold (#57) so Library Health's cue-table check has something to repair,
# and put the library back.
add_executable(rig_plant_cue_drift tools/rig_plant_cue_drift.cpp)
target_include_directories(rig_plant_cue_drift PRIVATE src)
target_link_libraries(rig_plant_cue_drift PRIVATE seabass_core)

# Release rig: every save left an automatic backup on the stick, and each
# one is restorable.
add_executable(rig_save_backups tools/rig_save_backups.cpp)
target_include_directories(rig_save_backups PRIVATE src)
target_link_libraries(rig_save_backups PRIVATE seabass_core)

# Release rig: what an interrupted save left on the stick -- journals, logs
# and the save's note -- for check F6 (tools/rig-interrupted-save.sh).
# Reads bytes only, so a hot journal is described before anything rolls it
# back.
add_executable(rig_journal_state tools/rig_journal_state.cpp)
target_include_directories(rig_journal_state PRIVATE src)
target_link_libraries(rig_journal_state PRIVATE seabass_core)

# A process the DJ-software guard recognises, for the rig's refusal checks
# (see tools/rig_fake_dj.cpp): named for what the detector matches.
add_executable(rig_fake_dj tools/rig_fake_dj.cpp)
set_target_properties(rig_fake_dj PROPERTIES OUTPUT_NAME rekordbox)

# The held-open round (tools/rig-held-open.sh, #520), on Windows: a program
# that has a library open as Engine DJ does, named "Engine DJ" for what
# Seabass has to show, and the checks that ask Windows who has it.
add_executable(rig_hold_library tools/rig_hold_library.cpp)
set_target_properties(rig_hold_library PROPERTIES OUTPUT_NAME "Engine DJ")
target_link_libraries(rig_hold_library PRIVATE SQLite::SQLite3)
add_executable(rig_held_open tools/rig_held_open.cpp)
target_include_directories(rig_held_open PRIVATE src)
target_link_libraries(rig_held_open PRIVATE seabass_core SQLite::SQLite3)

# Release rig: Manage Backups deletes one test archive -- refused while
# another process is writing it, archive and journal gone afterwards.
add_executable(rig_delete_backup tools/rig_delete_backup.cpp)
target_include_directories(rig_delete_backup PRIVATE src)
target_link_libraries(rig_delete_backup PRIVATE seabass_core)

# Release rig: Create / Update Backup USB Stick from one stick onto another,
# and what the stick list advises for each mounted stick.
add_executable(rig_clone tools/rig_clone.cpp)
target_include_directories(rig_clone PRIVATE src)
target_link_libraries(rig_clone PRIVATE seabass_core)
add_executable(rig_advise tools/rig_advise.cpp)
target_include_directories(rig_advise PRIVATE src)
target_link_libraries(rig_advise PRIVATE seabass_core)

# The rig tools that read Engine's cues do it at each file's own sample
# rate, through rig_catalog.hpp's EngineReaderAtFileRates, which probes a
# file with TagLib where the stick's metadata cache does not know it.
if(TARGET seabass_taglib)
    foreach(rig_tool rig_read rig_restore rig_backup rig_salvage rig_plant_repairable rig_clone rig_advise click_positions)
        target_link_libraries(${rig_tool} PRIVATE seabass_taglib)
    endforeach()
endif()

# Release rig: Sync after Rekordbox Export on a test stick, headless (rig
# check W10 in tools/rig-edits.sh): plants "rekordbox added this track
# since the last save", drives RekordboxExportSyncController through
# analyze, stage and save, undoes, and compares the catalogs. The page's
# controller and its session are not in a library, so their sources are
# listed as rekordbox_export_sync_controller_test lists them.
if(TARGET seabass_edit)
    add_executable(rig_engine_update
        tools/rig_engine_update.cpp
        src/gui/rekordbox_export_sync_controller.hpp
        src/gui/rekordbox_export_sync_controller.cpp
        src/gui/rekordbox_export_sync_list_model.hpp
        src/gui/rekordbox_export_sync_list_model.cpp
        src/gui/staged_cue_edit_controller.hpp
        src/gui/staged_cue_edit_controller.cpp
        src/gui/sync_plan_list_model.hpp
        src/gui/sync_plan_list_model.cpp
        src/gui/edit/edit_session_registry.cpp
        src/gui/edit/open_page_rows.cpp
        src/gui/edit/library_edit_session.cpp
        src/gui/edit/direct_write_hold.cpp
        src/gui/media_controller.cpp
        src/gui/library_access.cpp
        src/gui/stick_events.cpp
        src/gui/write_guard.cpp
        src/gui/qt_progress_reporter.hpp
    )
    target_include_directories(rig_engine_update PRIVATE src tools)
    target_link_libraries(rig_engine_update PRIVATE seabass_edit Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml)
endif()

# A1 to A4 (#245): Analyse again and Restore original analysis, Analyse
# again killed in the middle of its save, Sync Cue Points with Engine
# winning a conflict, and Align Cue Points with its cues put back, through
# the pages' controllers on a virtual stick made from tests/fixtures/testshark_t73. tools/rig-analysis.sh runs them
# in the rig; here they run nightly.
if(TARGET seabass_gui_edit_session_testing AND TARGET seabass_taglib)
    add_executable(rig_analysis
        tools/rig_analysis.cpp
        tools/rig_check.hpp
        tools/rig_virtual_stick.hpp
        tools/rig_virtual_stick.cpp
        src/gui/track_import_controller.hpp
        src/gui/track_import_controller.cpp
        src/gui/playlist_import_model.hpp
        src/gui/playlist_import_model.cpp
        src/gui/edit/playlist_import_look.cpp
        src/gui/track_import_analysis.cpp
        src/gui/analysis_resources.cpp
        src/gui/track_import_cover.cpp
        src/gui/edit/track_import_prepare.cpp
        src/gui/edit/track_reanalysis_prepare.cpp
        src/gui/edit/analysis_restore_prepare.cpp
        src/gui/original_analysis_controller.hpp
        src/gui/original_analysis_controller.cpp
        src/gui/edit/changes/free_up_space_changes.cpp
        src/gui/cue_alignment_controller.hpp
        src/gui/cue_alignment_controller.cpp
        src/gui/cue_origins_controller.hpp
        src/gui/cue_origins_controller.cpp
        src/gui/metadata_backup_controller.hpp
        src/gui/metadata_backup_controller.cpp
        src/gui/metadata_backup_proposal_model.hpp
        src/gui/metadata_backup_proposal_model.cpp
        src/gui/metadata_restore_controller.hpp
        src/gui/metadata_restore_controller.cpp
        src/gui/metadata_restore_proposal_model.hpp
        src/gui/metadata_restore_proposal_model.cpp
        src/gui/rekordbox_export_sync_controller.hpp
        src/gui/rekordbox_export_sync_controller.cpp
        src/gui/rekordbox_export_sync_list_model.hpp
        src/gui/rekordbox_export_sync_list_model.cpp
        src/gui/duplicates_controller.hpp
        src/gui/duplicates_controller.cpp
        src/gui/cleanup_controller.hpp
        src/gui/cleanup_controller.cpp
        src/gui/stick_catalogs.cpp
        src/gui/damaged_audio_view.hpp
        src/gui/damaged_audio_view.cpp
        src/gui/staged_cue_edit_controller.hpp
        src/gui/staged_cue_edit_controller.cpp
        src/gui/sync_plan_list_model.hpp
        src/gui/sync_plan_list_model.cpp
        src/gui/cue_offset_list_model.hpp
        src/gui/cue_offset_list_model.cpp
        src/gui/sync_controller.hpp
        src/gui/sync_controller.cpp
    )
    target_include_directories(rig_analysis PRIVATE src tests tools)
    target_link_libraries(rig_analysis PRIVATE seabass_gui_edit_session_testing seabass_edit seabass_taglib
        Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml)
    if(TARGET seabass_audio_qt)
        target_link_libraries(rig_analysis PRIVATE seabass_audio_qt)
    endif()
    set(_rig_analysis_checks A1 A2 A3 A4 A6 A7 A8 A9 A10)
    # A5 needs two folders that are two sticks: Windows goes by the volume.
    if(NOT WIN32)
        list(APPEND _rig_analysis_checks A5)
    endif()
    foreach(_rig_analysis_check ${_rig_analysis_checks})
        add_test(NAME rig_analysis_${_rig_analysis_check} COMMAND rig_analysis
            ${CMAKE_SOURCE_DIR}/tests/fixtures/testshark_t73 ${_rig_analysis_check})
        set_tests_properties(rig_analysis_${_rig_analysis_check} PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")
    endforeach()
endif()

# FB10 to FB12 (#245): Full Stick Backup and Manage Backups with two
# backups under one name, write-protected and linked ones, a stick pulled
# or exchanged, and an update killed halfway. On virtual sticks like A1's.
if(TARGET seabass_gui_edit_session_testing)
    add_executable(rig_backups
        tools/rig_backups.cpp
        tools/rig_check.hpp
        tools/rig_virtual_stick.hpp
        tools/rig_virtual_stick.cpp
        src/gui/stick_backup_controller.hpp
        src/gui/stick_backup_controller.cpp
        src/gui/full_backups_controller.hpp
        src/gui/full_backups_controller.cpp
        src/gui/backup_changelog_text.cpp
        src/gui/library_fingerprint_reader.cpp
        src/gui/sleep_inhibitor.cpp
    )
    target_include_directories(rig_backups PRIVATE src tests tools)
    target_link_libraries(rig_backups PRIVATE seabass_gui_edit_session_testing seabass_edit
        Qt6::Core Qt6::Gui Qt6::Concurrent Qt6::Qml)
    set(_rig_backups_checks FB10 FB12)
    # FB11 pulls the stick by renaming its folder while the update has files
    # open in it; Windows refuses to rename a folder with open files.
    if(NOT WIN32)
        list(APPEND _rig_backups_checks FB11)
    endif()
    foreach(_rig_backups_check ${_rig_backups_checks})
        add_test(NAME rig_backups_${_rig_backups_check} COMMAND rig_backups
            ${CMAKE_SOURCE_DIR}/tests/fixtures/testshark_t73 ${_rig_backups_check})
        set_tests_properties(rig_backups_${_rig_backups_check} PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen")
    endforeach()
endif()

# Issue #59 on hardware: plants five tracks on a test stick that say where
# a OneLibrary player takes its cues from (table or analysis file, PCOB or
# PCO2, file-only loops, Seabass's own Add Cue, table against file), and
# reads back what the deck changed. T4 goes through AddCueChange and the
# save loop, so it needs seabass_edit.
if(TARGET seabass_edit)
    add_library(onelibrary_cue_source_probe_lib STATIC tools/onelibrary_cue_source_probe_lib.cpp)
    target_include_directories(onelibrary_cue_source_probe_lib PUBLIC src tools)
    target_link_libraries(onelibrary_cue_source_probe_lib PUBLIC seabass_edit Qt6::Core ZLIB::ZLIB SQLite::SQLite3)
    if(NOT WIN32)
        target_link_libraries(onelibrary_cue_source_probe_lib PUBLIC ${CMAKE_DL_LIBS})
    endif()
    add_executable(onelibrary_cue_source_probe tools/onelibrary_cue_source_probe.cpp)
    target_link_libraries(onelibrary_cue_source_probe PRIVATE onelibrary_cue_source_probe_lib)

    if(SEABASS_TESTS)
        add_executable(onelibrary_cue_source_probe_test tests/onelibrary_cue_source_probe_test.cpp)
        target_include_directories(onelibrary_cue_source_probe_test PRIVATE tests)
        target_compile_definitions(onelibrary_cue_source_probe_test PRIVATE
            SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
        target_link_libraries(onelibrary_cue_source_probe_test PRIVATE onelibrary_cue_source_probe_lib)
        add_test(NAME onelibrary_cue_source_probe_test COMMAND onelibrary_cue_source_probe_test)
        set_tests_properties(onelibrary_cue_source_probe_test PROPERTIES LABELS "integration"
            ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1")
    endif()
endif()
# Two different things, and the names now say which is which. The tool
# run proves the committed fixture is clean; it cannot prove the verifier
# would refuse anything, because the fixture never leaks.
#
# The fixture was exported by Seabass 0.6, which left real names in it.
# tools/clean-library-fixtures.py took them out (#563); --check says
# whether anything is left to do.
#
# It verifies a byte-for-byte copy, because the verifier reads
# exportLibrary.db, and the first SQLite connection to a WAL database
# truncates its -shm and rebuilds it: a cli_* test hashing the committed
# fixture at that moment saw the -shm changed (CI, 2026-11-24).
set(_anonymized_clean_copy "${CMAKE_BINARY_DIR}/test-fixture-copies/anonymized_fixture_is_clean")
add_test(NAME anonymized_fixture_is_clean_test
    COMMAND ${CMAKE_COMMAND} "-DCLI=$<TARGET_FILE:verify_anonymized_export>" "-DARGS=${_anonymized_clean_copy}"
            "-DEXIT=0" "-DUNCHANGED=${_cli_catalogs}" "-DCOPY_FROM=${_cli_fixture}" "-DCOPY_TO=${_anonymized_clean_copy}"
            -P ${CMAKE_SOURCE_DIR}/tests/cli_expect.cmake)
set_tests_properties(anonymized_fixture_is_clean_test PROPERTIES LABELS "integration")

# Plants a specific leak per case and asserts the verifier catches it.
add_executable(onelibrary_anonymizer_test tests/onelibrary_anonymizer_test.cpp)
target_include_directories(onelibrary_anonymizer_test PRIVATE src)
target_link_libraries(onelibrary_anonymizer_test PRIVATE seabass_core)
add_test(NAME onelibrary_anonymizer_test COMMAND onelibrary_anonymizer_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library/rekordbox/rekordbox/exportLibrary.db)
set_tests_properties(onelibrary_anonymizer_test PROPERTIES LABELS "integration")

add_executable(anonymization_verifier_test tests/anonymization_verifier_test.cpp)
target_include_directories(anonymization_verifier_test PRIVATE src)
target_link_libraries(anonymization_verifier_test PRIVATE seabass_core)
add_test(NAME anonymization_verifier_test COMMAND anonymization_verifier_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(anonymization_verifier_test PROPERTIES LABELS "integration")
if(WIN32)
    # 286 s alone in an MSVC Debug build on a two-core laptop (2026-11-07),
    # past the rig's 900 s with six tests running (Round 15): see
    # mirror_failure_fails_the_change_test.
    set_tests_properties(anonymization_verifier_test PROPERTIES TIMEOUT 2400)
endif()

# An Engine row with no relative path names no file, not the Engine Library
# folder -- see the test's own header.
# An Engine track with nothing cued must read back with no cues: -1 is
# "not set", not a position. See the test's own header.
add_executable(engine_reader_unset_cue_test tests/engine_reader_unset_cue_test.cpp)
target_include_directories(engine_reader_unset_cue_test PRIVATE src tests)
target_link_libraries(engine_reader_unset_cue_test PRIVATE seabass_core DjInterop SQLite::SQLite3)
add_test(NAME engine_reader_unset_cue_test COMMAND engine_reader_unset_cue_test)

# The Engine reader asks its sample rate source only about a row with a
# cue or a loop and no stored rate. See the test's own header.
add_executable(engine_reader_sample_rate_source_test tests/engine_reader_sample_rate_source_test.cpp)
target_include_directories(engine_reader_sample_rate_source_test PRIVATE src tests)
target_link_libraries(engine_reader_sample_rate_source_test PRIVATE seabass_core DjInterop SQLite::SQLite3)
add_test(NAME engine_reader_sample_rate_source_test COMMAND engine_reader_sample_rate_source_test)

add_executable(engine_reader_paths_test tests/engine_reader_paths_test.cpp)
target_include_directories(engine_reader_paths_test PRIVATE src)
target_compile_definitions(engine_reader_paths_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(engine_reader_paths_test PRIVATE seabass_core SQLite::SQLite3)
add_test(NAME engine_reader_paths_test COMMAND engine_reader_paths_test)

add_executable(engine_reader_db_artwork_test tests/engine_reader_db_artwork_test.cpp)
target_include_directories(engine_reader_db_artwork_test PRIVATE src tests)
target_compile_definitions(engine_reader_db_artwork_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(engine_reader_db_artwork_test PRIVATE seabass_core SQLite::SQLite3 Threads::Threads)
add_test(NAME engine_reader_db_artwork_test COMMAND engine_reader_db_artwork_test)

# #48, found by rig check F6: the Engine reader keeps a copy of a database
# and its hot journal before anything rolls the journal back.
add_executable(engine_pending_journal_test tests/engine_pending_journal_test.cpp)
target_include_directories(engine_pending_journal_test PRIVATE src)
target_compile_definitions(engine_pending_journal_test PRIVATE SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(engine_pending_journal_test PRIVATE seabass_core SQLite::SQLite3)
add_test(NAME engine_pending_journal_test COMMAND engine_pending_journal_test)

# Browsing a stick backup in place: cues read through the archive must
# match cues read off the folder, byte for byte, with nothing extracted.
# Real fixture data, both compression methods -- see the test's own header.
add_executable(archive_anlz_source_test tests/archive_anlz_source_test.cpp)
target_include_directories(archive_anlz_source_test PRIVATE src)
target_link_libraries(archive_anlz_source_test PRIVATE seabass_core)
add_test(NAME archive_anlz_source_test COMMAND archive_anlz_source_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(archive_anlz_source_test PROPERTIES LABELS "integration")

# One analysis file whose legacy cue list does not parse costs that list
# alone, never the library (WHALESHARK, 2026-09-26).
add_executable(damaged_legacy_cue_list_test tests/damaged_legacy_cue_list_test.cpp)
target_include_directories(damaged_legacy_cue_list_test PRIVATE src tests)
target_compile_definitions(damaged_legacy_cue_list_test PRIVATE
    SEABASS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(damaged_legacy_cue_list_test PRIVATE seabass_core)
add_test(NAME damaged_legacy_cue_list_test COMMAND damaged_legacy_cue_list_test)

# RekordboxCueWriter over every real analysis file in the fixture, each
# written twice and parsed strictly after each write (the WHALESHARK
# memory-list damage of 2026-09-26 is the shape it looks for).
add_executable(rekordbox_cue_writer_every_track_test tests/rekordbox_cue_writer_every_track_test.cpp)
target_include_directories(rekordbox_cue_writer_every_track_test PRIVATE src tests)
target_link_libraries(rekordbox_cue_writer_every_track_test PRIVATE seabass_core rekordbox_format kaitai_cpp_stl_runtime)
add_test(NAME rekordbox_cue_writer_every_track_test COMMAND rekordbox_cue_writer_every_track_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(rekordbox_cue_writer_every_track_test PROPERTIES LABELS "integration")

# The writer handed legacy cue lists rekordbox never writes: whatever it
# finds, what it leaves must be strictly well formed.
add_executable(rekordbox_cue_writer_malformed_lists_test tests/rekordbox_cue_writer_malformed_lists_test.cpp)
target_include_directories(rekordbox_cue_writer_malformed_lists_test PRIVATE src tests)
target_link_libraries(rekordbox_cue_writer_malformed_lists_test PRIVATE seabass_core rekordbox_format kaitai_cpp_stl_runtime)
add_test(NAME rekordbox_cue_writer_malformed_lists_test COMMAND rekordbox_cue_writer_malformed_lists_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(rekordbox_cue_writer_malformed_lists_test PROPERTIES LABELS "integration")

# A cue the writer is told has moved keeps its comment (Align Cue Points).
add_executable(rekordbox_moved_cue_test tests/rekordbox_moved_cue_test.cpp)
target_include_directories(rekordbox_moved_cue_test PRIVATE src tests)
target_link_libraries(rekordbox_moved_cue_test PRIVATE seabass_core rekordbox_format kaitai_cpp_stl_runtime)
add_test(NAME rekordbox_moved_cue_test COMMAND rekordbox_moved_cue_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/cue-offsets/stick)
set_tests_properties(rekordbox_moved_cue_test PROPERTIES LABELS "integration")

# The writer reads back each file it wrote and puts both back when one
# is not what it meant.
add_executable(rekordbox_cue_writer_read_back_test tests/rekordbox_cue_writer_read_back_test.cpp)
target_include_directories(rekordbox_cue_writer_read_back_test PRIVATE src tests)
target_link_libraries(rekordbox_cue_writer_read_back_test PRIVATE seabass_core rekordbox_format kaitai_cpp_stl_runtime)
add_test(NAME rekordbox_cue_writer_read_back_test COMMAND rekordbox_cue_writer_read_back_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(rekordbox_cue_writer_read_back_test PROPERTIES LABELS "integration")

# #560: a cue rekordbox's export brought back goes again when Sync writes
# Engine's over it; never two cues on one pad, in PCOB or PCO2.
add_executable(rekordbox_cue_drop_list_test tests/rekordbox_cue_drop_list_test.cpp)
target_include_directories(rekordbox_cue_drop_list_test PRIVATE src tests)
target_link_libraries(rekordbox_cue_drop_list_test PRIVATE seabass_core rekordbox_format kaitai_cpp_stl_runtime)
add_test(NAME rekordbox_cue_drop_list_test COMMAND rekordbox_cue_drop_list_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(rekordbox_cue_drop_list_test PROPERTIES LABELS "integration")

# A cue before the start of the track is left out, not wrapped to a time
# some 49 days in.
add_executable(rekordbox_cue_writer_negative_position_test tests/rekordbox_cue_writer_negative_position_test.cpp)
target_include_directories(rekordbox_cue_writer_negative_position_test PRIVATE src tests)
target_link_libraries(rekordbox_cue_writer_negative_position_test PRIVATE seabass_core rekordbox_format kaitai_cpp_stl_runtime)
add_test(NAME rekordbox_cue_writer_negative_position_test COMMAND rekordbox_cue_writer_negative_position_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(rekordbox_cue_writer_negative_position_test PROPERTIES LABELS "integration")

# End to end: back a library up, open the backup, read it. Asserts the
# cues match the original folder even though USBANLZ was never extracted.
add_executable(backup_artwork_lookup_test tests/backup_artwork_lookup_test.cpp src/gui/artwork_rescue_sources.cpp)
target_include_directories(backup_artwork_lookup_test PRIVATE src tests)
target_link_libraries(backup_artwork_lookup_test PRIVATE seabass_core SQLite::SQLite3)
add_test(NAME backup_artwork_lookup_test COMMAND backup_artwork_lookup_test)

add_executable(open_stick_backup_test tests/open_stick_backup_test.cpp)
target_include_directories(open_stick_backup_test PRIVATE src)
target_link_libraries(open_stick_backup_test PRIVATE seabass_core)
add_test(NAME open_stick_backup_test COMMAND open_stick_backup_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(open_stick_backup_test PROPERTIES LABELS "integration")

add_executable(backup_damaged_manifest_test tests/backup_damaged_manifest_test.cpp)
target_include_directories(backup_damaged_manifest_test PRIVATE src)
target_link_libraries(backup_damaged_manifest_test PRIVATE seabass_core)
add_test(NAME backup_damaged_manifest_test COMMAND backup_damaged_manifest_test
    ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library)
set_tests_properties(backup_damaged_manifest_test PROPERTIES LABELS "integration" TIMEOUT 1800)

# Browsing a full stick backup, the parts that live outside the catalogs
# (#226): cover art out of the archive, a track played from a temporary
# extract of its archive entry, the waveform popup's data. Real fixture
# library, audio and image bytes at the paths the catalog names.
if(TARGET seabass_audio_qt AND SEABASS_TESTS)
    set(SEABASS_BROWSE_TEST_SOURCES
        tests/browsed_backup_browse_test.cpp
        src/gui/playback_controller.cpp
        src/gui/cover_cache.cpp
        src/gui/track_analysis_cache.cpp
        src/gui/beat_grid_display.cpp
        src/gui/stick_events.cpp
        src/application/use_cases/open_stick_backup.cpp
        src/domain/audio_levels.cpp
        src/infrastructure/local/metadata_cache.cpp
        src/infrastructure/rekordbox/rekordbox_waveform_reader.cpp
    )
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        list(APPEND SEABASS_BROWSE_TEST_SOURCES src/gui/mpris_service.cpp)
    endif()
    add_executable(browsed_backup_browse_test ${SEABASS_BROWSE_TEST_SOURCES})
    target_include_directories(browsed_backup_browse_test PRIVATE src tests)
    target_compile_options(browsed_backup_browse_test PRIVATE ${SEABASS_TESTING_LIBRARY_OPTIONS})
    target_link_libraries(browsed_backup_browse_test PRIVATE
        seabass_core_testing seabass_audio_qt
        Qt6::Core Qt6::Gui Qt6::Multimedia Qt6::Qml Qt6::Concurrent)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_link_libraries(browsed_backup_browse_test PRIVATE Qt6::DBus)
    endif()
    add_test(NAME browsed_backup_browse_test COMMAND browsed_backup_browse_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/anonymized_library
        ${CMAKE_SOURCE_DIR}/tests/fixtures/alignment)
    set_tests_properties(browsed_backup_browse_test PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 1200 LABELS "integration")

    # The other library's side of the track that plays, shown without the
    # player hearing of it (#397). On the real player, as above.
    set(SEABASS_SWITCH_SIDE_TEST_SOURCES ${SEABASS_BROWSE_TEST_SOURCES})
    list(REMOVE_ITEM SEABASS_SWITCH_SIDE_TEST_SOURCES tests/browsed_backup_browse_test.cpp)
    add_executable(playback_switch_side_test tests/playback_switch_side_test.cpp ${SEABASS_SWITCH_SIDE_TEST_SOURCES})
    target_include_directories(playback_switch_side_test PRIVATE src tests)
    target_compile_options(playback_switch_side_test PRIVATE ${SEABASS_TESTING_LIBRARY_OPTIONS})
    target_link_libraries(playback_switch_side_test PRIVATE
        seabass_core_testing seabass_audio_qt
        Qt6::Core Qt6::Gui Qt6::Multimedia Qt6::Qml Qt6::Concurrent)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_link_libraries(playback_switch_side_test PRIVATE Qt6::DBus)
    endif()
    add_test(NAME playback_switch_side_test COMMAND playback_switch_side_test
        ${CMAKE_SOURCE_DIR}/tests/fixtures/beat-click)
    set_tests_properties(playback_switch_side_test PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 1200 LABELS "integration")

    # A folder's track is looked at in the background, a library's is not
    # (#458). On the real player, as above.
    add_executable(playback_folder_check_test tests/playback_folder_check_test.cpp ${SEABASS_SWITCH_SIDE_TEST_SOURCES})
    target_include_directories(playback_folder_check_test PRIVATE src tests)
    target_compile_options(playback_folder_check_test PRIVATE ${SEABASS_TESTING_LIBRARY_OPTIONS})
    if(TARGET seabass_taglib)
        target_link_libraries(playback_folder_check_test PRIVATE seabass_taglib)
    endif()
    target_link_libraries(playback_folder_check_test PRIVATE
        seabass_core_testing seabass_audio_qt
        Qt6::Core Qt6::Gui Qt6::Multimedia Qt6::Qml Qt6::Concurrent)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_link_libraries(playback_folder_check_test PRIVATE Qt6::DBus)
    endif()
    add_test(NAME playback_folder_check_test COMMAND playback_folder_check_test)
    set_tests_properties(playback_folder_check_test PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 1200 LABELS "integration")

    # Open Music Folder (#458) leaves the folder as it was, read and
    # played on the real player.
    add_executable(folder_player_unchanged_test tests/folder_player_unchanged_test.cpp
        src/gui/folder_player_controller.cpp src/infrastructure/cleanup/audio_file_walk.cpp
        src/infrastructure/playlist_file_reader.cpp
        ${SEABASS_SWITCH_SIDE_TEST_SOURCES})
    target_include_directories(folder_player_unchanged_test PRIVATE src tests)
    target_compile_options(folder_player_unchanged_test PRIVATE ${SEABASS_TESTING_LIBRARY_OPTIONS})
    if(TARGET seabass_taglib)
        target_link_libraries(folder_player_unchanged_test PRIVATE seabass_taglib)
    endif()
    target_link_libraries(folder_player_unchanged_test PRIVATE
        seabass_core_testing seabass_audio_qt
        Qt6::Core Qt6::Gui Qt6::Multimedia Qt6::Qml Qt6::Concurrent)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_link_libraries(folder_player_unchanged_test PRIVATE Qt6::DBus)
    endif()
    add_test(NAME folder_player_unchanged_test COMMAND folder_player_unchanged_test)
    set_tests_properties(folder_player_unchanged_test PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 1200 LABELS "integration")

    # The loaded track's row read again after a write (#394), by hand and
    # through the edit session: a save, a failed one, Undo Last Save, Analyse
    # Again and Restore Original Analysis. And hot cues set on the player
    # (#102): where one is written, the beat it goes to, and how one that is
    # not saved yet is shown.
    if(TARGET seabass_gui_edit_session_testing)
        set(SEABASS_CUES_AFTER_WRITE_TEST_SOURCES
            tests/playback_cues_after_write_test.cpp
            src/gui/playback_controller.cpp
            src/gui/track_analysis_cache.cpp
            src/gui/beat_grid_display.cpp
            src/gui/cue_alignment_controller.hpp
            src/gui/cue_alignment_controller.cpp
            src/gui/track_import_controller.hpp
            src/gui/track_import_controller.cpp
            src/gui/playlist_import_model.hpp
            src/gui/playlist_import_model.cpp
            src/gui/edit/playlist_import_look.cpp
            src/gui/track_import_analysis.cpp
            src/gui/analysis_resources.cpp
            src/gui/track_import_cover.cpp
            src/gui/edit/track_import_prepare.cpp
            src/gui/edit/track_reanalysis_prepare.cpp
            src/gui/edit/analysis_restore_prepare.cpp
            src/gui/original_analysis_controller.hpp
            src/gui/original_analysis_controller.cpp
            src/gui/edit/changes/free_up_space_changes.cpp
            src/gui/stick_catalogs.cpp
            src/gui/damaged_audio_view.hpp
            src/gui/damaged_audio_view.cpp
        )
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            list(APPEND SEABASS_CUES_AFTER_WRITE_TEST_SOURCES src/gui/mpris_service.cpp)
        endif()
        add_executable(playback_cues_after_write_test ${SEABASS_CUES_AFTER_WRITE_TEST_SOURCES})
        target_include_directories(playback_cues_after_write_test PRIVATE src tests)
        target_compile_options(playback_cues_after_write_test PRIVATE ${SEABASS_TESTING_LIBRARY_OPTIONS})
        target_link_libraries(playback_cues_after_write_test PRIVATE
            seabass_gui_edit_session_testing seabass_edit seabass_taglib seabass_audio_qt DjInterop
            SQLite::SQLite3 Qt6::Core Qt6::Gui Qt6::Multimedia Qt6::Qml Qt6::Concurrent Qt6::Test)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            target_link_libraries(playback_cues_after_write_test PRIVATE Qt6::DBus)
        endif()
        foreach(_cues_after_write_case formats untouched late writes kept gone save failed another
                grid grid-writes grid-kept analysed
                rekordbox-mp3-place engine-mp3-place setting-off-place place-known snap-on-drawn-grid
                overlay-never-written overlay-file overlay-after-write)
            add_test(NAME playback_cues_after_write_${_cues_after_write_case}_test
                COMMAND playback_cues_after_write_test
                ${CMAKE_SOURCE_DIR}/tests/fixtures/cue-offsets ${_cues_after_write_case})
            set_tests_properties(playback_cues_after_write_${_cues_after_write_case}_test PROPERTIES
                ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen"
                TIMEOUT 1200 LABELS "integration")
        endforeach()

        # The hot cue pads of a track (#102): what is read, staged, refused
        # and said, through the edit session and with the player.
        set(SEABASS_CUE_PAD_CONTROLLER_TEST_SOURCES ${SEABASS_CUES_AFTER_WRITE_TEST_SOURCES})
        list(REMOVE_ITEM SEABASS_CUE_PAD_CONTROLLER_TEST_SOURCES tests/playback_cues_after_write_test.cpp)
        add_executable(cue_pad_controller_test
            tests/cue_pad_controller_test.cpp
            src/gui/cue_pad_controller.hpp
            src/gui/cue_pad_controller.cpp
            src/gui/add_cue_controller.hpp
            src/gui/add_cue_controller.cpp
            ${SEABASS_CUE_PAD_CONTROLLER_TEST_SOURCES}
        )
        target_include_directories(cue_pad_controller_test PRIVATE src tests)
        target_compile_options(cue_pad_controller_test PRIVATE ${SEABASS_TESTING_LIBRARY_OPTIONS})
        target_link_libraries(cue_pad_controller_test PRIVATE
            seabass_gui_edit_session_testing seabass_edit seabass_taglib seabass_audio_qt DjInterop
            SQLite::SQLite3 Qt6::Core Qt6::Gui Qt6::Multimedia Qt6::Qml Qt6::Concurrent Qt6::Test)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            target_link_libraries(cue_pad_controller_test PRIVATE Qt6::DBus)
        endif()
        foreach(_cue_pad_case staged-then-saved merged apart left-alone failed-save between-edits refusals damaged
                late mp3-setting add-cue player stick-gone details rows-again rows-refused twins pairs)
            add_test(NAME cue_pad_controller_${_cue_pad_case}_test
                COMMAND cue_pad_controller_test
                ${CMAKE_SOURCE_DIR}/tests/fixtures/cue-offsets ${_cue_pad_case})
            set_tests_properties(cue_pad_controller_${_cue_pad_case}_test PROPERTIES
                ENVIRONMENT "SEABASS_IGNORE_REMOVABLE_MEDIA=1;QT_QPA_PLATFORM=offscreen"
                TIMEOUT 1200 LABELS "integration")
        endforeach()
    endif()
endif()

add_executable(corpus_test tests/corpus_test.cpp tests/engine_edit_times.cpp)
target_include_directories(corpus_test PRIVATE src)
# engine_edit_times.cpp #includes <sqlite3.h> directly, which needs the
# PUBLIC SQLite::SQLite3 alias on MSVC -- see make_engine_library's
# comment above for why seabass_core alone isn't enough there.
target_link_libraries(corpus_test PRIVATE seabass_core SQLite::SQLite3)
# The matrix cases stage real edits through the real save loop, which
# lives in seabass_edit and so needs Qt Core. The reader, writer and
# work-count cases do not, and still run on a machine without Qt -- the
# same reason the CLI is built there and the GUI is not.
if(TARGET seabass_edit)
    target_link_libraries(corpus_test PRIVATE seabass_edit Qt6::Core)
    target_compile_definitions(corpus_test PRIVATE SEABASS_CORPUS_HAS_EDIT)
endif()
add_test(NAME corpus_test COMMAND corpus_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
set_tests_properties(corpus_test PROPERTIES LABELS "integration")

# Issue #21: the anonymized library, as a stick, through a full backup and
# an exact restore, the far end compared with the near end.
add_executable(library_backup_roundtrip_test tests/library_backup_roundtrip_test.cpp)
target_include_directories(library_backup_roundtrip_test PRIVATE src)
# stick_fixture.hpp #includes <sqlite3.h> directly, which needs the
# PUBLIC SQLite::SQLite3 alias on Windows -- see make_engine_library's
# comment above for why seabass_core alone isn't enough there.
target_link_libraries(library_backup_roundtrip_test PRIVATE seabass_core SQLite::SQLite3)
add_test(NAME library_backup_roundtrip_test COMMAND library_backup_roundtrip_test WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
set_tests_properties(library_backup_roundtrip_test PROPERTIES LABELS "integration")


# ---------------------------------------------------------------------------
# Keep assertions alive in test binaries, whatever the build type.
#
# 87 of the 88 test files are built out of assert() -- 2108 of them, none
# guarded. Three of CMake's four standard build types (Release,
# RelWithDebInfo, MinSizeRel) put -DNDEBUG in CMAKE_CXX_FLAGS_<CONFIG>,
# which turns every one of those into a no-op. The suite then passes
# without checking anything, and passes *faster*, so nothing looks wrong.
#
# Verified rather than assumed, both halves: a Release configure of this
# project really does put -DNDEBUG on the test targets, and
# `assert(1 == 2)` compiled with it exits 0.
#
# Target options are emitted after CMAKE_CXX_FLAGS_<CONFIG>, so -UNDEBUG
# here wins over the -DNDEBUG the build type added. Applied by name so a
# test added later is covered without anyone remembering this exists; the
# application keeps its NDEBUG, since only the tests depend on assert.
# ---------------------------------------------------------------------------
# MSVC test executables can't find their own DLLs at process launch,
# unlike MinGW/MSYS2 builds where the same shell's PATH already carries
# them -- confirmed directly: every Qt-linked test (seabass_qml_tests,
# open_folder_test, edit_session_save_loop_test, ...) exits immediately
# with 0xc0000135 (STATUS_DLL_NOT_FOUND) and no output under MSVC/ninja,
# because C:/Qt/<ver>/msvc2022_64/bin is never on PATH for a test
# process, only for whatever shell the developer happened to configure
# from. The four onelibrary_* tests fail the same way for a second,
# unrelated DLL: SqlCipherLibrary's constructor (sqlcipher_dyn.hpp)
# LoadLibrary()s libsqlcipher-0.dll at runtime, which this project never
# builds or vendors -- only MSYS2's UCRT64 environment ships it -- so an
# uncaught std::runtime_error from that constructor aborts the process
# before it prints anything.
#
# Derived from the already-found Qt6::Core target rather than
# CMAKE_PREFIX_PATH directly, since IMPORTED_LOCATION is the one property
# guaranteed to point at the actual DLL regardless of which config
# (Release/Debug) got resolved.
set(_seabass_test_path_dirs "")
if(MSVC AND TARGET Qt6::Core)
    foreach(_seabass_qt_loc_prop IMPORTED_LOCATION IMPORTED_LOCATION_RELEASE IMPORTED_LOCATION_DEBUG
            IMPORTED_LOCATION_RELWITHDEBINFO IMPORTED_LOCATION_MINSIZEREL)
        get_target_property(_seabass_qt_core_loc Qt6::Core ${_seabass_qt_loc_prop})
        if(_seabass_qt_core_loc)
            get_filename_component(_seabass_qt_bin_dir "${_seabass_qt_core_loc}" DIRECTORY)
            list(APPEND _seabass_test_path_dirs "${_seabass_qt_bin_dir}")
            break()
        endif()
    endforeach()
    # Not derivable from any CMake target: sqlcipher is never linked,
    # only ever dlopen()'d at runtime (see sqlcipher_dyn.hpp), so no
    # find_package/imported target exists to introspect. Matches
    # tools/deploy-windows.ps1's own $UcrtBin default for the same DLL.
    set(SEABASS_SQLCIPHER_BIN_DIR "C:/msys64/ucrt64/bin" CACHE PATH
        "Directory containing libsqlcipher-0.dll, for MSVC test runs")
    if(EXISTS "${SEABASS_SQLCIPHER_BIN_DIR}/libsqlcipher-0.dll")
        list(APPEND _seabass_test_path_dirs "${SEABASS_SQLCIPHER_BIN_DIR}")
    endif()
endif()
if(_seabass_test_path_dirs)
    list(JOIN _seabass_test_path_dirs ";" _seabass_test_path_prepend)
    # A literal ";" inside one list element must be escaped, or CMake's
    # own list(APPEND ...) below silently splits this single PATH value
    # back into separate (nonsensical) environment-list entries -- PATH
    # entries and CMake list items share the same separator character.
    string(REPLACE ";" "\\;" _seabass_test_path_prepend "${_seabass_test_path_prepend};$ENV{PATH}")
endif()

# The label `timing`: a test whose verdict rests on the wall clock, so a
# runner busy with something else can fail it while the code is right.
# Not a quarantine: these run in every bare ctest, and each still checks
# what it checks. The label lets a lane that cannot promise an idle
# machine (a push pipeline on a shared runner) leave them to one that can,
# with -LE timing. A bound of ten seconds or more that only stops a hung
# test is not a timing check and is not labelled; neither is a sleep that
# only widens a race window, where a slow runner makes the case pass
# without testing anything rather than fail.
#
#   async_request_test             going away waits < 1.5 s for a stuck
#                                  worker and < 500 ms with none
#   backup_advisor_controller_test forget() frees the advisor in < 5 s
#   backup_database_capture_test   a >= 1 GiB database refused in < 2 s
#   beat_grid_test                 a minute of beats worked out in < 200 ms
#   prefetch_at_exit_test          a cancelled pass ends inside the 3 s
#                                  endProcess() gives reads
#   library_edit_lock_store_test   a child process's lock seen within 2 s
#   rekordbox_process_detector_test a spawned "Engine DJ" seen, and gone,
#                                  within 2 s each
#   windows_removable_media_monitor_test  stop() returns in < 500 ms
#
# The QML files that time something are labelled where they are
# registered (_seabass_qml_timing_files).
foreach(_seabass_test IN ITEMS
        async_request_test
        backup_advisor_controller_test
        backup_database_capture_test
        beat_grid_test
        prefetch_at_exit_test
        library_edit_lock_store_test
        rekordbox_process_detector_test
        windows_removable_media_monitor_test)
    if(TEST ${_seabass_test})
        set_property(TEST ${_seabass_test} APPEND PROPERTY LABELS timing)
    endif()
endforeach()

# No test may write into the user's real ~/Seabass.
#
# Since the QML tests build the real controllers, a test run created
# ~/Seabass/backups/full/TESTSTICK.zip and ~/Seabass/metadata/cues.db in
# the developer's own tree -- and, sharing one cues.db between parallel
# tests, made the suite intermittently fail under `ctest -j`.
#
# SEABASS_HOME (see infrastructure/paths/seabass_paths.hpp) redirects the
# local root, and it is applied to every registered test rather than to
# the few that were noticed: any test can reach a default path through a
# controller it merely constructs. Appended rather than assigned, because
# some tests already carry an ENVIRONMENT property.
# And no test's scratch space may sit in RAM. Tests build their scratch
# trees under the temp directory (tests/scratch_path.hpp), and /tmp is a
# tmpfs here: a few suites' worth of leftover fixture sticks and archives
# held 7 GB of memory that nothing would ever evict, and got builds
# OOM-killed. A directory under $HOME is on disk, where the page cache can
# drop it. POSIX only: TMPDIR is what temp_directory_path(), QTemporaryDir
# and mkstemp all read there; Windows' %TEMP% is on disk already.
#
# Created by a setup fixture rather than once at configure time, because
# libstdc++'s temp_directory_path() throws when the directory is missing,
# and deleting it between runs must not turn the whole suite red.
#
# Under $HOME by default, which is on disk on a developer's machine. Not
# on CI: KDE's images run the job with HOME=/root and no right to create
# anything there, so the fixture failed with "Error creating directory
# /root/tmp/seabass-tests" and took every test with it as a failed
# dependency -- linux:build-test red on master and Seabass/0.8 alike, and
# with it every package button, which needs the build stage green. The
# build tree is on disk there, so the scratch goes into it. An explicit
# SEABASS_TEST_TMPDIR in the environment wins everywhere.
if(NOT WIN32)
    if(DEFINED ENV{SEABASS_TEST_TMPDIR})
        set(_seabass_test_tmpdir_default "$ENV{SEABASS_TEST_TMPDIR}")
    elseif(DEFINED ENV{CI})
        set(_seabass_test_tmpdir_default "${CMAKE_BINARY_DIR}/test-tmp")
    elseif(DEFINED ENV{HOME})
        set(_seabass_test_tmpdir_default "$ENV{HOME}/tmp/seabass-tests")
    endif()
endif()
if(_seabass_test_tmpdir_default)
    set(SEABASS_TEST_TMPDIR "${_seabass_test_tmpdir_default}" CACHE PATH
        "Where tests keep their scratch trees (TMPDIR); on disk, not tmpfs")
    add_test(NAME seabass_test_tmpdir COMMAND ${CMAKE_COMMAND} -E make_directory "${SEABASS_TEST_TMPDIR}")
    set_tests_properties(seabass_test_tmpdir PROPERTIES FIXTURES_SETUP seabass_test_tmpdir)
endif()

# On Linux the tests do not wait for the disk: fsync() and its like do
# nothing in them (tests/no_syncs.c says why that is safe, and how). It is
# in the test programs only, never in the app, and only ctest switches it
# on, with SEABASS_TESTS_NO_SYNCS=1 in a test's environment. The tests of
# tests/real_syncs.txt and those labelled timing do not get it, and are
# labelled real-syncs. SEABASS_TESTS_REAL_SYNCS=1 in ctest's own
# environment gives every test its syncs back, with no new configure:
# tools/pre-push-check.sh does that for the whole suite.
set(_seabass_real_syncs "")
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_library(seabass_test_no_syncs OBJECT tests/no_syncs.c)
    foreach(_mode off real)
        add_executable(no_syncs_${_mode}_test tests/no_syncs_test.cpp)
        target_link_libraries(no_syncs_${_mode}_test PRIVATE Threads::Threads)
        add_test(NAME no_syncs_${_mode}_test COMMAND no_syncs_${_mode}_test ${_mode})
    endforeach()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/tests/real_syncs.txt")
    file(STRINGS tests/real_syncs.txt _seabass_real_sync_lines REGEX "^[a-z]")
    foreach(_line IN LISTS _seabass_real_sync_lines)
        string(REGEX MATCH "^[A-Za-z0-9_]+" _line "${_line}")
        list(APPEND _seabass_real_syncs "${_line}")
    endforeach()
    message(STATUS "*** Tests: SYNCS ARE OFF, fsync() and its like do nothing in them, except in those "
        "of tests/real_syncs.txt. Run ctest with SEABASS_TESTS_REAL_SYNCS=1 for real ones.")
endif()

# Each test's SEABASS_HOME (below) starts empty on every run. It lives in
# the build tree, so whatever a run left in it was there for the next:
# tst_MetadataBackupPage seeds its stored tracks only into an empty store
# (tests/qml/qml_test_main.cpp, seedMetadataStoreForTests) and failed on
# the Windows rig against one an older run had filled with rows of its
# own. One setup fixture for all of them, which ctest also runs for a
# filtered -R run.
add_test(NAME seabass_test_home_reset
         COMMAND ${CMAKE_COMMAND} -E remove_directory "${CMAKE_CURRENT_BINARY_DIR}/test-home")
set_tests_properties(seabass_test_home_reset PROPERTIES FIXTURES_SETUP seabass_test_home)

get_property(_seabass_all_tests DIRECTORY PROPERTY TESTS)
list(REMOVE_ITEM _seabass_all_tests seabass_test_home_reset)
foreach(_seabass_test IN LISTS _seabass_all_tests)
    set_property(TEST ${_seabass_test} APPEND PROPERTY FIXTURES_REQUIRED seabass_test_home)
    get_test_property(${_seabass_test} ENVIRONMENT _seabass_test_env)
    if(_seabass_test_env STREQUAL "NOTFOUND")
        set(_seabass_test_env "")
    endif()
    list(APPEND _seabass_test_env "SEABASS_HOME=${CMAKE_CURRENT_BINARY_DIR}/test-home/${_seabass_test}")
    # And the settings store. SEABASS_HOME covers it since #201
    # (gui/seabass_settings.hpp puts them in an INI file under it), and
    # XDG_CONFIG_HOME stays as the second belt for a QSettings made some
    # other way: resolved through the platform's own config location, a
    # test that merely constructs a controller wrote into the developer's
    # real ~/.config/seabass/seabass.conf. That is not hypothetical -- it left
    # 232 dead opened-folder rows in one, every one of them a card on the
    # app's first page. Set here as well as in the tests that know they
    # persist something, because "merely constructs a controller" is most
    # of them.
    #
    # This covers the platforms whose settings store is a file under a
    # location these variables name. It does NOT cover Windows, where the
    # native store is the registry: a test that persists anything has to
    # force QSettings::IniFormat in-process as well (open_folder_test and
    # tests/qml/qml_test_main.cpp both do).
    #
    # Skipped where the test already names its own, rather than appending
    # a second value and leaving which one wins to CTest's ordering --
    # the QML entries set XDG_CONFIG_HOME above.
    if(NOT _seabass_test_env MATCHES "XDG_CONFIG_HOME=")
        list(APPEND _seabass_test_env
            "XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/test-home/${_seabass_test}/config")
    endif()
    if(NOT _seabass_test_env MATCHES "APPDATA=")
        list(APPEND _seabass_test_env
            "APPDATA=${CMAKE_CURRENT_BINARY_DIR}/test-home/${_seabass_test}/config")
    endif()
    if(SEABASS_TEST_TMPDIR AND NOT _seabass_test STREQUAL "seabass_test_tmpdir"
       AND NOT _seabass_test_env MATCHES "TMPDIR=")
        list(APPEND _seabass_test_env "TMPDIR=${SEABASS_TEST_TMPDIR}")
        set_property(TEST ${_seabass_test} APPEND PROPERTY FIXTURES_REQUIRED seabass_test_tmpdir)
    endif()
    if(TARGET seabass_test_no_syncs)
        set(_seabass_syncs_for_real FALSE)
        get_test_property(${_seabass_test} LABELS _seabass_test_labels)
        # A program that runs one ctest per case has more names than one.
        foreach(_real IN LISTS _seabass_real_syncs)
            if(_seabass_test MATCHES "^${_real}(_|$)")
                set(_seabass_syncs_for_real TRUE)
            endif()
        endforeach()
        if(_seabass_syncs_for_real OR "timing" IN_LIST _seabass_test_labels
           OR _seabass_test STREQUAL "no_syncs_real_test")
            set_property(TEST ${_seabass_test} APPEND PROPERTY LABELS real-syncs)
        else()
            list(APPEND _seabass_test_env "SEABASS_TESTS_NO_SYNCS=1")
        endif()
    endif()
    if(_seabass_test_path_prepend AND NOT _seabass_test_env MATCHES "PATH=")
        list(APPEND _seabass_test_env "PATH=${_seabass_test_path_prepend}")
    endif()
    set_tests_properties(${_seabass_test} PROPERTIES ENVIRONMENT "${_seabass_test_env}")
endforeach()

get_property(_seabass_all_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
set(_seabass_flagged_targets "")
foreach(_seabass_target IN LISTS _seabass_all_targets)
    if(_seabass_target MATCHES "_test$|_tests$")
        target_compile_options(${_seabass_target} PRIVATE
            "$<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>"
            # See tests/msvc_assert_no_dialog.hpp: without this, a tripped
            # assert() blocks forever on a modal dialog instead of failing.
            "$<$<CXX_COMPILER_ID:MSVC>:/FI${CMAKE_SOURCE_DIR}/tests/msvc_assert_no_dialog.hpp>")
        if(TARGET seabass_test_no_syncs)
            target_sources(${_seabass_target} PRIVATE $<TARGET_OBJECTS:seabass_test_no_syncs>)
        endif()
        list(APPEND _seabass_flagged_targets ${_seabass_target})
    endif()
endforeach()

# The loop above matches on NAME, so a test registered under a name that
# does not end in _test/_tests silently gets no flag and every assert()
# inside it dies in a Release build -- the exact failure this is here to
# prevent, reintroduced by nothing more than a naming choice.
#
# So check the other direction: every target an add_test() actually
# points at must be one the loop flagged. This is not the loop grading
# its own homework -- the two sets are built from different properties
# (BUILDSYSTEM_TARGETS filtered by name, against the COMMAND of each
# registered test), and it is the mismatch between them that is the bug.
#
# tests/assertions_live_test.cpp covers the other half: that the flag,
# once applied, really does keep NDEBUG out of the translation unit.
get_property(_seabass_registered_tests DIRECTORY PROPERTY TESTS)
foreach(_seabass_test IN LISTS _seabass_registered_tests)
    # Matched by name because that is how this project registers tests --
    # add_test(NAME x COMMAND x) for every one of them. The test's COMMAND
    # property is deliberately not used: it reads back as NOTFOUND here,
    # which silently made an earlier version of this check pass over
    # everything. Watched it fail before trusting it this time.
    if(TARGET ${_seabass_test} AND NOT ${_seabass_test} IN_LIST _seabass_flagged_targets)
        message(FATAL_ERROR
            "Test target '${_seabass_test}' did not receive -UNDEBUG, because its name does "
            "not end in _test or _tests. Every assert() in it would be a no-op in a "
            "Release/RelWithDebInfo/MinSizeRel build, and it would pass while checking "
            "nothing. Rename the target, or widen the match above.")
    endif()
endforeach()

# Last, after every test (#111): tests/fixtures holds nothing git does not
# track, so no test opened a committed fixture in place and left a -wal,
# -shm or anything else beside it (tests/fixtures_left_clean.cmake). Every
# test requires a fixture this one cleans up, which makes ctest run it
# after all of them, and add it to a -R subset too. Only in a git checkout:
# a source tarball has no record of what is tracked.
if(GIT_EXECUTABLE AND EXISTS "${CMAKE_SOURCE_DIR}/.git")
    foreach(_seabass_test IN LISTS _seabass_registered_tests)
        set_property(TEST ${_seabass_test} APPEND PROPERTY FIXTURES_REQUIRED seabass_fixture_tree)
    endforeach()
    add_test(NAME fixtures_left_clean
        COMMAND ${CMAKE_COMMAND} "-DGIT=${GIT_EXECUTABLE}" "-DSOURCE=${CMAKE_SOURCE_DIR}"
                -P ${CMAKE_SOURCE_DIR}/tests/fixtures_left_clean.cmake)
    set_tests_properties(fixtures_left_clean PROPERTIES FIXTURES_CLEANUP seabass_fixture_tree)
endif()

# The waits and holds of tests/hang_limit.hpp end a hang after ten and eleven
# minutes, and say what did not come. CI runs ctest with --timeout 300, which
# counts for every test without a TIMEOUT of its own and would end such a hang
# first, without a word. So the tests that use them get twenty minutes, unless
# they have a TIMEOUT where they are registered. Only that property is set
# here; what they have in ENVIRONMENT and LABELS stays. Many of them need the
# GUI or TagLib, hence the if(TEST).
foreach(_seabass_test IN ITEMS
        adopt_interrupted_save_test analysis_files_controller_test analysis_resources_test
        async_request_exit_test backup_advisor_controller_test backup_restore_test
        cleanup_prune_stale_backups_test cover_cache_test cue_alignment_locked_test
        damaged_analysis_view_test damaged_audio_view_test drive_refresh_hung_test
        edit_session_registry_test engine_update_role_test health_other_accent_form_test health_analysis_folder_test
        health_unchecked_file_test
        health_unreadable_entry_test
        latest_answer_test library_catalog_cache_test library_edit_lock_store_test
        main_thread_shared_test media_controller_hung_stick_test metadata_backup_controller_test
        metadata_restore_controller_test metadata_restore_lost_files_test mix_fit_controller_test
        mix_fit_real_sources_test open_folder_test playlist_diff_controller_test
        playlist_export_controller_test playlist_scope_twins_test prefetch_at_exit_test
        prefetch_registry_test recordings_controller_test rekordbox_process_detector_test
        restore_carry_on_test save_activity_test stick_backup_interrupted_test
        stick_backup_name_test stick_backup_result_warnings_test stick_backup_same_library_test
        stick_backup_swapped_test stick_jobs_test stick_write_errors_test
        sync_unsupported_schema_test)
    if(TEST ${_seabass_test})
        set_tests_properties(${_seabass_test} PROPERTIES TIMEOUT 1200)
    endif()
endforeach()
# waitFor() of tests/progress_wait.hpp gives a job that goes on telling of
# itself fifteen minutes in all, forty on Windows: longer for its users.
# (track_import_controller_test and kept_analysis_rules_test have theirs where
# they are registered.)
if(WIN32)
    set(_seabass_progress_wait_timeout 3600)
else()
    set(_seabass_progress_wait_timeout 1500)
endif()
foreach(_seabass_test IN ITEMS
        changed_groups_test export_sync_seabass_analysis_again_test export_sync_seabass_analysis_test
        original_analysis_restore_test original_analysis_track_restore_test
        playlist_refresh_after_save_test track_edit_controller_test)
    if(TEST ${_seabass_test})
        set_tests_properties(${_seabass_test} PROPERTIES TIMEOUT ${_seabass_progress_wait_timeout})
    endif()
endforeach()
# The same as the first list for the programs that run one ctest per case.
foreach(_seabass_test IN LISTS _seabass_all_tests)
    if(_seabass_test MATCHES "^(analysis_workflows_|cue_alignment_placement_|cue_offset_repair_|cue_origins_|onelibrary_row_writes_|session_reattach_|sync_scan_progress_|testshark_t73_)")
        set_tests_properties(${_seabass_test} PROPERTIES TIMEOUT 1200)
    endif()
endforeach()

# The tests that read the source tree at run time (SEABASS_SOURCE_DIR) to
# check it: a change to any file they scan can fail them, which no build
# dependency shows. Label lint; tools/affected-tests.sh always runs them.
foreach(_lint_test
        analysis_file_writers_test disk_space_test
        kaitai_spec_matches_parser_test no_claude_trailers_test
        no_em_dashes_test no_file_clock_conversions_test
        no_product_name_spelling_test
        no_float_charconv_test no_large_temp_files_test no_loud_tests_test
        no_manual_file_urls_test no_near_far_names_test no_narrow_path_conversions_test no_stick_create_directories_test no_unrooted_stick_writers_test
        no_plain_checkboxes_test no_plain_dialogs_test no_plain_progressbars_test no_unformatted_text_test no_qml_multi_arg_test no_control_hovered_tooltip_test
        no_playlist_path_split_test no_qt_audio_decoder_test no_raw_future_reads_test
        invokable_owners_test
        no_raw_icon_toolbuttons_test no_reserved_qml_names_test no_self_bound_qml_property_test
        no_silent_toggles_test
        real_syncs_listed_test
        nothing_else_running_test onelibrary_writer_readback_handled_test
        sleep_inhibit_wiring_test)
    if(TEST ${_lint_test})
        set_property(TEST ${_lint_test} APPEND PROPERTY LABELS lint)
    endif()
    # std::regex over every source line takes ten times as long unoptimized:
    # minutes in a Debug build. Asserts stay on, as nothing defines NDEBUG.
    if(TARGET ${_lint_test} AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${_lint_test} PRIVATE $<$<CONFIG:Debug>:-O2>)
    endif()
endforeach()

# Every test program with something in it that plays is silent, however it is
# started (tests/silent_sound.cpp). The application has no source in tests/.
get_property(_seabass_targets DIRECTORY ${CMAKE_SOURCE_DIR} PROPERTY BUILDSYSTEM_TARGETS)
foreach(_seabass_target IN LISTS _seabass_targets)
    get_target_property(_seabass_type ${_seabass_target} TYPE)
    if(NOT _seabass_type STREQUAL "EXECUTABLE")
        continue()
    endif()
    get_target_property(_seabass_sources ${_seabass_target} SOURCES)
    if("${_seabass_sources}" MATCHES "(^|[;/])tests/"
            AND "${_seabass_sources}" MATCHES "src/gui/(playback_controller|chiptune|metronome_track)\\.cpp")
        target_sources(${_seabass_target} PRIVATE ${CMAKE_SOURCE_DIR}/tests/silent_sound.cpp)
    endif()
endforeach()
# And nothing else is: not the application, nor a library it could link.
set(_seabass_gui_targets)
if(SEABASS_GUI AND Qt6_FOUND)  # else src/gui was not added
    get_property(_seabass_gui_targets DIRECTORY ${CMAKE_SOURCE_DIR}/src/gui PROPERTY BUILDSYSTEM_TARGETS)
endif()
foreach(_seabass_target IN LISTS _seabass_targets _seabass_gui_targets)
    get_target_property(_seabass_type ${_seabass_target} TYPE)
    get_target_property(_seabass_sources ${_seabass_target} SOURCES)
    if(NOT "${_seabass_sources}" MATCHES "tests/silent_sound\\.cpp")
        continue()
    endif()
    list(FILTER _seabass_sources EXCLUDE REGEX "tests/silent_sound\\.cpp$")
    if(NOT _seabass_type STREQUAL "EXECUTABLE" OR NOT "${_seabass_sources}" MATCHES "(^|[;/])tests/")
        message(FATAL_ERROR "${_seabass_target} has tests/silent_sound.cpp, which mutes what a program plays: "
            "it is for test programs alone")
    endif()
endforeach()

endif()  # SEABASS_TESTS

# The commit string is compiled into one tiny source only
# (src/seabass_commit.cpp, the only includer of generated/seabass_commit.hpp)
# and handed on at run time by main(): when HEAD moves or "-dirty" flips in a
# dev build (#320), that one file recompiles and just the executables that
# link seabass_commit relink; seabass_core and the tests do not. A new
# executable that needs the commit links seabass_commit; nothing else has to
# be kept in step, the refresh dependency is on the library itself.
add_library(seabass_commit STATIC src/seabass_commit.cpp)
target_include_directories(seabass_commit PRIVATE src "${CMAKE_BINARY_DIR}/generated")
if(TARGET seabass_git_describe)
    add_dependencies(seabass_commit seabass_git_describe)
endif()
if(TARGET seabass)
    target_link_libraries(seabass PRIVATE seabass_commit)
endif()
target_link_libraries(seabass-cli PRIVATE seabass_commit)
