# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: BSD-2-Clause

# musicanalyze_package_test: install a standalone build of musicanalyze
# into a prefix of its own, check what landed there, then build
# tests/consumer against it (find_package and pkg-config) and run it.
# Run by ctest with -P; every variable below comes from CMakeLists.txt.
foreach(_var BUILD_DIR CONSUMER_DIR WORK_DIR GENERATOR CXX SHARED VERSION LIBDIR)
    if(NOT DEFINED ${_var})
        message(FATAL_ERROR "package_test.cmake needs -D${_var}=...")
    endif()
endforeach()

function(run)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE _result)
    if(NOT _result EQUAL 0)
        string(REPLACE ";" " " _command "${ARGN}")
        message(FATAL_ERROR "failed (${_result}): ${_command}")
    endif()
endfunction()

set(_prefix "${WORK_DIR}/prefix")
file(REMOVE_RECURSE "${WORK_DIR}")
set(_config_args "")
if(CONFIG)
    set(_config_args --config "${CONFIG}")
endif()
run("${CMAKE_COMMAND}" --install "${BUILD_DIR}" --prefix "${_prefix}" ${_config_args})

# What a package carries, and nothing that is not part of it.
foreach(_file
        "include/musicanalyze/analysis.hpp"
        "include/musicanalyze/export.hpp"
        "include/musicanalyze/experimental/mix.hpp"
        "${LIBDIR}/cmake/musicanalyze/musicanalyzeConfig.cmake"
        "${LIBDIR}/cmake/musicanalyze/musicanalyzeConfigVersion.cmake"
        "${LIBDIR}/cmake/musicanalyze/musicanalyzeTargets.cmake"
        "${LIBDIR}/pkgconfig/musicanalyze.pc"
        "share/doc/musicanalyze/README.md"
        "share/doc/musicanalyze/CHANGELOG.md"
        "share/licenses/musicanalyze/LGPL-2.1-only.txt"
        "share/licenses/musicanalyze/LGPL-3.0-only.txt"
        "share/licenses/musicanalyze/LicenseRef-KDE-Accepted-LGPL.txt")
    if(NOT EXISTS "${_prefix}/${_file}")
        message(FATAL_ERROR "not installed: ${_file}")
    endif()
endforeach()
file(GLOB_RECURSE _stray RELATIVE "${_prefix}/include" "${_prefix}/include/*")
list(FILTER _stray EXCLUDE REGEX "\\.hpp$")
if(_stray)
    message(FATAL_ERROR "installed among the headers and not a header: ${_stray}")
endif()
if(EXISTS "${_prefix}/include/musicanalyze/transform.hpp")
    message(FATAL_ERROR "a private header was installed: transform.hpp")
endif()

# A shared library on ELF exports what the headers mark and nothing from
# musicanalyze::internal or an anonymous namespace.
if(SHARED AND NOT WIN32 AND NOT APPLE)
    file(GLOB _sos "${_prefix}/${LIBDIR}/libmusicanalyze.so.*.*")
    find_program(_nm nm)
    if(NOT _sos)
        message(FATAL_ERROR "no versioned libmusicanalyze.so in ${_prefix}/${LIBDIR}")
    endif()
    if(_nm)
        list(GET _sos 0 _so)
        execute_process(COMMAND "${_nm}" -DC --defined-only "${_so}" OUTPUT_VARIABLE _symbols RESULT_VARIABLE _result)
        if(NOT _result EQUAL 0)
            message(FATAL_ERROR "nm could not read ${_so}")
        endif()
        string(REGEX MATCHALL "[^\n]*(musicanalyze::internal|anonymous namespace)[^\n]*" _leaked "${_symbols}")
        if(_leaked)
            string(REPLACE ";" "\n" _leaked "${_leaked}")
            message(FATAL_ERROR "exported and not marked:\n${_leaked}")
        endif()
        string(REGEX MATCHALL "musicanalyze::" _ours "${_symbols}")
        list(LENGTH _ours _count)
        message(STATUS "${_so}: ${_count} exported symbols of musicanalyze")
        if(_count EQUAL 0)
            message(FATAL_ERROR "${_so} exports nothing of musicanalyze")
        endif()
    endif()
endif()

set(ENV{PKG_CONFIG_PATH} "${_prefix}/${LIBDIR}/pkgconfig")
# The DLL is beside nothing the consumer builds; on Windows it is found on PATH.
if(WIN32)
    set(ENV{PATH} "${_prefix}/bin;$ENV{PATH}")
endif()
set(_build_type "")
if(CONFIG)
    set(_build_type "-DCMAKE_BUILD_TYPE=${CONFIG}")
endif()
run("${CMAKE_COMMAND}" -S "${CONSUMER_DIR}" -B "${WORK_DIR}/build" -G "${GENERATOR}"
    "-DCMAKE_CXX_COMPILER=${CXX}" "-DCMAKE_PREFIX_PATH=${_prefix}" ${_build_type}
    "-DMUSICANALYZE_EXPECTED_VERSION=${VERSION}" "-DMUSICANALYZE_EXPECT_SHARED=${SHARED}")
run("${CMAKE_COMMAND}" --build "${WORK_DIR}/build" ${_config_args})

set(_ran 0)
foreach(_program consumer_cmake consumer_pkgconfig)
    file(GLOB_RECURSE _exe "${WORK_DIR}/build/${_program}" "${WORK_DIR}/build/${_program}.exe")
    if(_exe)
        list(GET _exe 0 _exe)
        run("${_exe}")
        math(EXPR _ran "${_ran} + 1")
    elseif(_program STREQUAL "consumer_cmake" OR NOT WIN32)
        message(FATAL_ERROR "not built: ${_program}")
    endif()
endforeach()
message(STATUS "musicanalyze ${VERSION} installed and used by ${_ran} programs")
