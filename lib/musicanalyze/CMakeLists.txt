# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: BSD-2-Clause

# musicanalyze: the beat grid, key and waveform of a track from its audio.
# Builds on its own (cmake -S lib/musicanalyze) and as a subdirectory of
# whatever carries it; needs a C++20 compiler and nothing else.
cmake_minimum_required(VERSION 3.16)

# The version is written down once, in version.hpp.
set(_musicanalyze_version "")
foreach(_musicanalyze_part MAJOR MINOR PATCH)
    file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/include/musicanalyze/version.hpp" _musicanalyze_line
         REGEX "^#define MUSICANALYZE_VERSION_${_musicanalyze_part} [0-9]+$")
    if(NOT _musicanalyze_line MATCHES "^#define MUSICANALYZE_VERSION_${_musicanalyze_part} ([0-9]+)$")
        message(FATAL_ERROR "musicanalyze: version.hpp does not say MUSICANALYZE_VERSION_${_musicanalyze_part} in one line")
    endif()
    list(APPEND _musicanalyze_version "${CMAKE_MATCH_1}")
endforeach()
string(REPLACE ";" "." _musicanalyze_version "${_musicanalyze_version}")

project(musicanalyze VERSION ${_musicanalyze_version} LANGUAGES CXX)

get_directory_property(_musicanalyze_has_parent PARENT_DIRECTORY)

# Static or shared. Built on its own it follows BUILD_SHARED_LIBS, as a
# distribution's build asks (-DBUILD_SHARED_LIBS=ON), and is static where
# nothing is said. Carried inside another project it is static unless
# that project asks for MUSICANALYZE_SHARED: a project's BUILD_SHARED_LIBS
# is about its own libraries, and Seabass links this one into its core.
if(_musicanalyze_has_parent)
    option(MUSICANALYZE_SHARED "Build musicanalyze as a shared library" OFF)
else()
    option(MUSICANALYZE_SHARED "Build musicanalyze as a shared library" ${BUILD_SHARED_LIBS})
endif()
if(MUSICANALYZE_SHARED)
    set(_musicanalyze_type SHARED)
else()
    set(_musicanalyze_type STATIC)
endif()
add_library(musicanalyze ${_musicanalyze_type}
    src/analysis.cpp
    src/error.cpp
    src/grid.cpp
    src/key.cpp
    src/mix.cpp
    src/version.cpp
    src/waveform.cpp
)
add_library(musicanalyze::musicanalyze ALIAS musicanalyze)
# For a device short of memory: the grid keeps no transform's tables and
# work arrays on a thread between tracks (cache.hpp), and makes them anew
# for every track instead. The results are the same to the last bit.
option(MUSICANALYZE_SMALL_CACHE "Keep no transform tables between tracks" OFF)
if(MUSICANALYZE_SMALL_CACHE)
    target_compile_definitions(musicanalyze PRIVATE MUSICANALYZE_SMALL_CACHE)
endif()
target_include_directories(musicanalyze PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
# The SOVERSION: MAJOR.MINOR before 1.0 (0.12.x is libmusicanalyze.so.0.12),
# MAJOR from 1.0 on (1.4.x is libmusicanalyze.so.1).
if(PROJECT_VERSION_MAJOR EQUAL 0)
    set(MUSICANALYZE_SOVERSION ${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR})
else()
    set(MUSICANALYZE_SOVERSION ${PROJECT_VERSION_MAJOR})
endif()
# C++20 and no more, whatever the project around it builds with: the
# library is compiled as strict C++20 everywhere, so it stays usable from
# one that is at C++20. Its headers ask a caller for C++20 at the least.
set_target_properties(musicanalyze PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    POSITION_INDEPENDENT_CODE ON
    # A shared build defines MUSICANALYZE_SHARED publicly (export.hpp,
    # below). Every symbol not marked MUSICANALYZE_EXPORT is hidden either
    # way, so the interface is what the headers mark.
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    # MUSICANALYZE_SOVERSION above: every minor version before 1.0, and
    # every major one after, may break the binary interface
    # (docs/binary-compatibility.md). A static build ignores both.
    VERSION ${PROJECT_VERSION}
    SOVERSION ${MUSICANALYZE_SOVERSION}
)
target_compile_definitions(musicanalyze PRIVATE MUSICANALYZE_BUILDING)
# On Windows the mark is __declspec(dllexport) while the DLL is built and
# __declspec(dllimport) where it is used, with MSVC and MinGW alike; a
# static build defines nothing and the mark is empty there.
if(MUSICANALYZE_SHARED)
    target_compile_definitions(musicanalyze PUBLIC MUSICANALYZE_SHARED)
endif()
target_compile_features(musicanalyze PUBLIC cxx_std_20)

# No multiply and add fused into one instruction (which rounds once where
# the two round twice): Clang does that by default where the processor
# has the instruction, as on Apple's ARM, and a grid decided by the last
# digit would come out differently there under the same revision.
# MSVC's /fp:precise (its default) keeps them apart too; said here so
# that no build setting elsewhere turns on /fp:fast for the library.
# This keeps the library's own arithmetic the same everywhere, not the
# maths library's: sin, exp and log may differ in the last bit between
# systems, so a key's margin can differ in the eleventh digit (seen
# between x86 Linux and ARM macOS) while the keys and grids come out
# the same.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(musicanalyze PRIVATE -ffp-contract=off)
elseif(MSVC)
    target_compile_options(musicanalyze PRIVATE /fp:precise)
endif()

# The grid analyzer filters a whole track ten times over, the mix meter
# seven times: built optimized even in a Debug build, and in a build with
# no build type at all (which has no -O either), so a test suite that
# analyzes audio is not several times slower for it. GCC and Clang only;
# optimizing changes no result, as nothing above allows fast-math.
set(_musicanalyze_unoptimized "$<OR:$<CONFIG:Debug>,$<CONFIG:>>")
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(src/grid.cpp src/key.cpp src/mix.cpp PROPERTIES COMPILE_OPTIONS "$<${_musicanalyze_unoptimized}:-O2>")
endif()

# The library compiles without a warning under -Wall -Wextra; keep it so.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(musicanalyze PRIVATE -Wall -Wextra)
endif()

# The examples: how the library is used, one program each, from one track
# fed in pieces to a collection on several threads. Each runs as a test
# where the tests are built, so what they show keeps working. Built where
# this is the project being built; a project that carries the library may
# ask for them.
if(_musicanalyze_has_parent)
    option(MUSICANALYZE_EXAMPLES "Build musicanalyze's example programs" OFF)
else()
    option(MUSICANALYZE_EXAMPLES "Build musicanalyze's example programs" ON)
endif()
if(MUSICANALYZE_EXAMPLES)
    find_package(Threads REQUIRED)
    # analyze_wav.cpp reads a WAV file; the others make their own audio.
    set(_musicanalyze_examples
        analyze_wav
        analyze_one
        analyze_many_threaded
        analyze_streaming
        cancel_from_another_thread
        measure_waveform
        read_key
    )
    foreach(_musicanalyze_example IN LISTS _musicanalyze_examples)
        # analyze_wav keeps the name it had when it was the only one.
        if(_musicanalyze_example STREQUAL "analyze_wav")
            set(_musicanalyze_target musicanalyze_example)
        else()
            set(_musicanalyze_target musicanalyze_example_${_musicanalyze_example})
        endif()
        add_executable(${_musicanalyze_target} examples/${_musicanalyze_example}.cpp)
        target_link_libraries(${_musicanalyze_target} PRIVATE musicanalyze Threads::Threads)
        set_target_properties(${_musicanalyze_target} PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
        if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(${_musicanalyze_target} PRIVATE -Wall -Wextra)
        endif()
        list(APPEND _musicanalyze_example_targets ${_musicanalyze_target})
    endforeach()
endif()

# The library's own test: built where this is the project being built,
# and where a project that carries the library asks for it. Such a project
# has to have called enable_testing() before it adds this directory, or
# the test is built and not registered.
if(_musicanalyze_has_parent)
    option(MUSICANALYZE_TESTS "Build musicanalyze's own test" OFF)
else()
    option(MUSICANALYZE_TESTS "Build musicanalyze's own test" ON)
endif()
if(MUSICANALYZE_TESTS)
    if(NOT _musicanalyze_has_parent)
        enable_testing()
    endif()
    add_executable(musicanalyze_test tests/musicanalyze_test.cpp)
    target_link_libraries(musicanalyze_test PRIVATE musicanalyze)
    set_target_properties(musicanalyze_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    # The test makes its audio with the same arithmetic on every machine,
    # as the library analyzes it (see above): a hit placed a sample apart
    # is another grid than the one in tests/results.txt.
    # Optimized where the library's analyzers are (see above): the test
    # makes and filters many tracks' worth of audio itself.
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(musicanalyze_test PRIVATE -ffp-contract=off "$<${_musicanalyze_unoptimized}:-O2>")
    elseif(MSVC)
        target_compile_options(musicanalyze_test PRIVATE /fp:precise)
    endif()
    add_test(NAME musicanalyze_test COMMAND musicanalyze_test "${CMAKE_CURRENT_SOURCE_DIR}/tests/results.txt")
    add_executable(musicanalyze_mix_test tests/mix_test.cpp)
    target_link_libraries(musicanalyze_mix_test PRIVATE musicanalyze)
    set_target_properties(musicanalyze_mix_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(musicanalyze_mix_test PRIVATE -ffp-contract=off "$<${_musicanalyze_unoptimized}:-O2>")
    elseif(MSVC)
        target_compile_options(musicanalyze_mix_test PRIVATE /fp:precise)
    endif()
    add_test(NAME musicanalyze_mix_test COMMAND musicanalyze_mix_test "${CMAKE_CURRENT_SOURCE_DIR}/tests/mix_results.txt")
    # cancel() from another thread, and the transform cache per thread.
    find_package(Threads REQUIRED)
    add_executable(musicanalyze_cancel_test tests/cancel_test.cpp)
    target_link_libraries(musicanalyze_cancel_test PRIVATE musicanalyze Threads::Threads)
    if(MUSICANALYZE_SMALL_CACHE)
        target_compile_definitions(musicanalyze_cancel_test PRIVATE MUSICANALYZE_SMALL_CACHE)
    endif()
    set_target_properties(musicanalyze_cancel_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(musicanalyze_cancel_test PRIVATE "$<${_musicanalyze_unoptimized}:-O2>")
    endif()
    add_test(NAME musicanalyze_cancel_test COMMAND musicanalyze_cancel_test)
    # An analyzer handed from thread to thread between calls, as a pool does.
    add_executable(musicanalyze_handover_test tests/handover_test.cpp)
    target_link_libraries(musicanalyze_handover_test PRIVATE musicanalyze Threads::Threads)
    set_target_properties(musicanalyze_handover_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(musicanalyze_handover_test PRIVATE -Wall -Wextra -ffp-contract=off "$<${_musicanalyze_unoptimized}:-O2>")
    elseif(MSVC)
        target_compile_options(musicanalyze_handover_test PRIVATE /fp:precise)
    endif()
    add_test(NAME musicanalyze_handover_test COMMAND musicanalyze_handover_test)
    # The documentation's contracts (thread safety, \brief/\param/\return/\since
    # on every public function), read from the headers at run time.
    add_executable(musicanalyze_docs_test tests/docs_contract_test.cpp)
    target_compile_definitions(musicanalyze_docs_test PRIVATE MUSICANALYZE_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    set_target_properties(musicanalyze_docs_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    add_test(NAME musicanalyze_docs_test COMMAND musicanalyze_docs_test)
    # Every public class and function carries MUSICANALYZE_EXPORT, and no
    # class keeps an inline member or public data (docs/binary-compatibility.md).
    add_executable(musicanalyze_export_lint tests/export_lint_test.cpp)
    target_compile_definitions(musicanalyze_export_lint PRIVATE MUSICANALYZE_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    set_target_properties(musicanalyze_export_lint PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    add_test(NAME musicanalyze_export_lint COMMAND musicanalyze_export_lint)

    add_executable(musicanalyze_abi_test tests/abi_test.cpp)
    target_link_libraries(musicanalyze_abi_test PRIVATE musicanalyze)
    set_target_properties(musicanalyze_abi_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(musicanalyze_abi_test PRIVATE -Wall -Wextra)
    endif()
    add_test(NAME musicanalyze_abi_test COMMAND musicanalyze_abi_test)

    # Flags and MUSICANALYZE_DECLARE_FLAG_OPERATORS(): static_asserts and the same at run time.
    add_executable(musicanalyze_flags_test tests/flags_test.cpp)
    target_link_libraries(musicanalyze_flags_test PRIVATE musicanalyze)
    set_target_properties(musicanalyze_flags_test PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(musicanalyze_flags_test PRIVATE -Wall -Wextra)
    endif()
    add_test(NAME musicanalyze_flags_test COMMAND musicanalyze_flags_test)

    # Every example runs: what the documentation points to keeps working.
    if(MUSICANALYZE_EXAMPLES)
        foreach(_musicanalyze_target IN LISTS _musicanalyze_example_targets)
            if(_musicanalyze_target STREQUAL "musicanalyze_example")
                add_test(NAME musicanalyze_example COMMAND musicanalyze_example --demo)
            else()
                add_test(NAME ${_musicanalyze_target} COMMAND ${_musicanalyze_target})
            endif()
        endforeach()
    endif()
    # One and two minutes on an idle laptop: more than five on a busy CI runner.
    # Labelled slow, so a distribution's build can leave them out
    # (ctest -LE slow); the rest take seconds.
    set_tests_properties(musicanalyze_test musicanalyze_mix_test musicanalyze_cancel_test musicanalyze_handover_test PROPERTIES TIMEOUT 1200 LABELS slow)
    # 417 to 794 s as a rule, past 1200 on a slow runner (2026-12-28).
    set_tests_properties(musicanalyze_test PROPERTIES TIMEOUT 2400)
endif()

# The API documentation, from the public headers and the binary
# compatibility page: `cmake --build . --target musicanalyze_docs` writes
# HTML to docs/api in the build directory. Off by default, and needs
# Doxygen. Doxygen warns on every public item that is undocumented or has
# an undocumented parameter or return value, and every warning fails the
# target; with the tests on, musicanalyze_api_docs_test runs it as a test.
option(MUSICANALYZE_DOCS "Build musicanalyze's API documentation with Doxygen" OFF)
if(MUSICANALYZE_DOCS)
    find_package(Doxygen REQUIRED)
    set(DOXYGEN_PROJECT_NAME "musicanalyze")
    set(DOXYGEN_PROJECT_NUMBER "${PROJECT_VERSION}")
    set(DOXYGEN_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/docs/api")
    set(DOXYGEN_GENERATE_HTML YES)
    set(DOXYGEN_GENERATE_LATEX NO)
    set(DOXYGEN_RECURSIVE YES)
    set(DOXYGEN_FILE_PATTERNS "*.hpp" "*.dox" "*.md")
    set(DOXYGEN_STRIP_FROM_PATH "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}")
    set(DOXYGEN_STRIP_FROM_INC_PATH "${CMAKE_CURRENT_SOURCE_DIR}/include")
    set(DOXYGEN_QUIET YES)
    set(DOXYGEN_WARNINGS YES)
    set(DOXYGEN_WARN_IF_UNDOCUMENTED YES)
    set(DOXYGEN_WARN_IF_DOC_ERROR YES)
    set(DOXYGEN_WARN_IF_INCOMPLETE_DOC YES)
    set(DOXYGEN_WARN_NO_PARAMDOC YES)
    set(DOXYGEN_WARN_AS_ERROR FAIL_ON_WARNINGS)
    set(DOXYGEN_EXTRACT_ALL NO)
    set(DOXYGEN_EXTRACT_PRIVATE NO)
    set(DOXYGEN_ENABLE_PREPROCESSING YES)
    set(DOXYGEN_MACRO_EXPANSION YES)
    set(DOXYGEN_EXPAND_ONLY_PREDEF YES)
    # The export mark is no part of a declaration a reader needs, and the
    # flag operators' macro declares nothing to document by name.
    set(DOXYGEN_PREDEFINED "MUSICANALYZE_EXPORT=" "MUSICANALYZE_DECLARE_FLAG_OPERATORS(x)=")
    doxygen_add_docs(musicanalyze_docs
        "${CMAKE_CURRENT_SOURCE_DIR}/include/musicanalyze"
        "${CMAKE_CURRENT_SOURCE_DIR}/docs/binary-compatibility.md"
        COMMENT "musicanalyze: API documentation")
    if(MUSICANALYZE_TESTS)
        add_test(NAME musicanalyze_api_docs_test
                 COMMAND Doxygen::doxygen "${CMAKE_CURRENT_BINARY_DIR}/Doxyfile.musicanalyze_docs"
                 WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
    endif()
endif()

# Installed where it is the project being built, and where a project
# that carries it asks (MUSICANALYZE_INSTALL). What goes in: the library,
# its public headers, a CMake package (find_package(musicanalyze) gives
# musicanalyze::musicanalyze), a pkg-config file, and the licence texts.
if(_musicanalyze_has_parent)
    option(MUSICANALYZE_INSTALL "Install musicanalyze" OFF)
else()
    option(MUSICANALYZE_INSTALL "Install musicanalyze" ON)
endif()
if(MUSICANALYZE_INSTALL)
    include(GNUInstallDirs)
    include(CMakePackageConfigHelpers)
    set(MUSICANALYZE_INSTALL_CMAKEDIR "${CMAKE_INSTALL_LIBDIR}/cmake/musicanalyze"
        CACHE STRING "Where musicanalyze's CMake package goes, under the prefix")
    install(TARGETS musicanalyze EXPORT musicanalyzeTargets
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
            INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    # The headers and nothing else from the directory (not mainpage.dox).
    install(DIRECTORY include/musicanalyze DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
            FILES_MATCHING PATTERN "*.hpp")
    install(EXPORT musicanalyzeTargets NAMESPACE musicanalyze:: DESTINATION ${MUSICANALYZE_INSTALL_CMAKEDIR})
    configure_package_config_file(cmake/musicanalyzeConfig.cmake.in
                                  "${CMAKE_CURRENT_BINARY_DIR}/musicanalyzeConfig.cmake"
                                  INSTALL_DESTINATION ${MUSICANALYZE_INSTALL_CMAKEDIR})
    # Which versions a caller asking for this one can take: the same minor
    # version before 1.0, the same major version from 1.0 on, as SOVERSION.
    if(PROJECT_VERSION_MAJOR EQUAL 0)
        set(_musicanalyze_compatibility SameMinorVersion)
    else()
        set(_musicanalyze_compatibility SameMajorVersion)
    endif()
    write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/musicanalyzeConfigVersion.cmake"
                                     VERSION ${PROJECT_VERSION} COMPATIBILITY ${_musicanalyze_compatibility})
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/musicanalyzeConfig.cmake" "${CMAKE_CURRENT_BINARY_DIR}/musicanalyzeConfigVersion.cmake"
            DESTINATION ${MUSICANALYZE_INSTALL_CMAKEDIR})
    # pkg-config: the include and library directories as installed, and
    # -DMUSICANALYZE_SHARED for a shared build, which export.hpp needs on
    # Windows (dllimport) and which does nothing anywhere else.
    if(MUSICANALYZE_SHARED)
        set(MUSICANALYZE_PC_CFLAGS " -DMUSICANALYZE_SHARED")
    else()
        set(MUSICANALYZE_PC_CFLAGS "")
    endif()
    # The prefix is written in when the file is installed, not when it is
    # configured, so it is the prefix the files go to (cmake --install
    # --prefix), without DESTDIR. The directories under it are known now.
    foreach(_musicanalyze_dir LIBDIR INCLUDEDIR)
        if(IS_ABSOLUTE "${CMAKE_INSTALL_${_musicanalyze_dir}}")
            set(MUSICANALYZE_PC_${_musicanalyze_dir} "${CMAKE_INSTALL_${_musicanalyze_dir}}")
        else()
            set(MUSICANALYZE_PC_${_musicanalyze_dir} "\${prefix}/${CMAKE_INSTALL_${_musicanalyze_dir}}")
        endif()
    endforeach()
    set(MUSICANALYZE_PC_PREFIX "@MUSICANALYZE_PC_PREFIX@")
    configure_file(musicanalyze.pc.in "${CMAKE_CURRENT_BINARY_DIR}/musicanalyze.pc.in" @ONLY)
    install(CODE "set(MUSICANALYZE_PC_PREFIX \"\${CMAKE_INSTALL_PREFIX}\")
configure_file(\"${CMAKE_CURRENT_BINARY_DIR}/musicanalyze.pc.in\" \"${CMAKE_CURRENT_BINARY_DIR}/musicanalyze.pc\" @ONLY)")
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/musicanalyze.pc" DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)
    install(FILES README.md CHANGELOG.md DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/musicanalyze)
    install(DIRECTORY LICENSES/ DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/musicanalyze)

    # What a user of the installed library does: tests/consumer finds it
    # with find_package and with pkg-config, builds against it and runs.
    # Installs this build into a directory of its own under the build
    # tree, so it runs after the library is built, as every test does.
    # Only where it is the project being built: carried, cmake --install
    # would install the whole project around it.
    if(MUSICANALYZE_TESTS AND NOT _musicanalyze_has_parent)
        add_test(NAME musicanalyze_package_test
                 COMMAND ${CMAKE_COMMAND}
                         "-DBUILD_DIR=${CMAKE_BINARY_DIR}"
                         "-DCONSUMER_DIR=${CMAKE_CURRENT_SOURCE_DIR}/tests/consumer"
                         "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/package_test"
                         "-DCONFIG=$<CONFIG>"
                         "-DGENERATOR=${CMAKE_GENERATOR}"
                         "-DCXX=${CMAKE_CXX_COMPILER}"
                         "-DSHARED=${MUSICANALYZE_SHARED}"
                         "-DVERSION=${PROJECT_VERSION}"
                         "-DLIBDIR=${CMAKE_INSTALL_LIBDIR}"
                         -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/package_test.cmake")
        set_tests_properties(musicanalyze_package_test PROPERTIES TIMEOUT 600)
    endif()
endif()
