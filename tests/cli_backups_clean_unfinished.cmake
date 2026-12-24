# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# seabass-cli backups --clean --keep 1 on a scratch stick whose last save did
# not finish (#429):
#
# 1. The backups its note names stay, the other old one goes, and the output
#    says what was kept and why.
# 2. A damaged note: exits 1, says so and what ends it, not to plug the stick
#    in again, and nothing goes.
#
#   -DCLI=<seabass-cli> -DSCRATCH=<a directory of the test's own>

foreach(required CLI SCRATCH)
    if(NOT DEFINED ${required})
        message(FATAL_ERROR "cli_backups_clean_unfinished.cmake: ${required} is not set")
    endif()
endforeach()

set(stick "${SCRATCH}/stick")
set(backups "${stick}/Seabass/backups")
if(CMAKE_HOST_WIN32)
    set(null_device NUL)
else()
    set(null_device /dev/null)
endif()

# Runs the command on a fresh stick with four backups and `note`, and checks
# the exit code, what it says, and which backups are left.
function(clean_keeps label note exit_code expect)
    file(REMOVE_RECURSE "${SCRATCH}")
    file(MAKE_DIRECTORY "${stick}/PIONEER/rekordbox")
    foreach(n 1 2 3 4)
        file(WRITE "${backups}/2026010${n}T120000-sync/.manifest"
            "MANIFEST-VERSION\t4\nORIGIN\tautomatic\nexport.pdb\tPIONEER/rekordbox/export.pdb\n")
        file(WRITE "${backups}/2026010${n}T120000-sync/backup.zip" "a backup")
    endforeach()
    file(WRITE "${backups}/.save-in-progress" "${note}")
    execute_process(
        COMMAND "${CLI}" backups --rekordbox "${stick}/PIONEER" --clean --keep 1
        INPUT_FILE "${null_device}"
        OUTPUT_VARIABLE out
        ERROR_VARIABLE out
        RESULT_VARIABLE code
        TIMEOUT 120)
    if(NOT "${code}" STREQUAL "${exit_code}")
        message(FATAL_ERROR "${label}: exit code ${code}, expected ${exit_code}\n${out}")
    endif()
    if(NOT out MATCHES "${expect}")
        message(FATAL_ERROR "${label}: output does not match: ${expect}\n${out}")
    endif()
    set(left "")
    foreach(n 1 2 3 4)
        if(EXISTS "${backups}/2026010${n}T120000-sync/.manifest")
            string(APPEND left "${n}")
        endif()
    endforeach()
    if(NOT left STREQUAL "${ARGN}")
        message(FATAL_ERROR "${label}: backups ${left} are left, expected ${ARGN}\n${out}")
    endif()
    message(STATUS "${label}: as expected")
endfunction()

clean_keeps("a save that did not finish" "20260101T120000-sync\n20260103T120000-sync\n" 0
    "also kept 2 older backup.s.: the last save to this stick did not finish" 134)
clean_keeps("a damaged note" "20260101T1200" 1
    "no backup was removed: Seabass's note of a save that did not finish is damaged, .*needs. Saving a change to this stick" 1234)
