# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: BSD-2-Clause

# Runs at build time for a dev build (cmake -P write_seabass_commit.cmake,
# from the seabass_git_describe target): works out the source tree's git
# describe and rewrites the generated commit header only when the text
# changed, so an unchanged tree rebuilds nothing (the header's mtime
# moves only when the commit does). No git, or no .git (a source export):
# the empty string, exactly as at configure time.
#
# Arguments:
#   SEABASS_SOURCE_DIR   the source tree to describe
#   GIT_EXECUTABLE       git to run, empty or NOTFOUND when there is none
#   SEABASS_TEMPLATE     the seabass_commit.hpp.in to fill in
#   SEABASS_OUTPUT_FILE  the generated header to refresh

set(_describe "")
if(GIT_EXECUTABLE AND EXISTS "${SEABASS_SOURCE_DIR}/.git")
    # GIT_OPTIONAL_LOCKS=0: describe --dirty refreshes the index, and must not
    # take index.lock, which a commit made in the same tree at that moment
    # would then fail on.
    set(ENV{GIT_OPTIONAL_LOCKS} 0)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" describe --always --dirty --abbrev=8
        WORKING_DIRECTORY "${SEABASS_SOURCE_DIR}"
        OUTPUT_VARIABLE _describe
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
endif()

file(READ "${SEABASS_TEMPLATE}" _text)
string(REPLACE "@SEABASS_GIT_DESCRIBE@" "${_describe}" _text "${_text}")

# Write to a partial name and copy only when different, so the output's
# mtime changes only when the describe does and nothing rebuilds for
# an unchanged tree.
set(_partial "${SEABASS_OUTPUT_FILE}.partial")
file(WRITE "${_partial}" "${_text}")
execute_process(
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_partial}" "${SEABASS_OUTPUT_FILE}")
file(REMOVE "${_partial}")
