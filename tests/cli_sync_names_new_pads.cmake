# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# #335: `seabass-cli sync` gives a pad it creates in rekordbox the source's
# cue name (and colour), the way the app's Sync Cue Points and Sync after
# rekordbox Export do. 4f0b5d.mp3 in the anonymized fixture has no hot pad
# at all in rekordbox, while Engine holds pad 4 "Cue 083" and pad 1's loop
# "Cue 084" on it: after `sync --auto` both pads must be on the track WITH
# those names. Before the sync the track's scan shows no hot pad, so the
# pads are really new in rekordbox and not cues the write merely kept.
#
#   cmake -DCLI=<seabass-cli> -DFIXTURE=<tests/fixtures/anonymized_library>
#         -DGIVE_RATES=<give_engine_rows_a_rate> -DSCRATCH=<dir>
#         -P cli_sync_names_new_pads.cmake

foreach(var CLI FIXTURE SCRATCH GIVE_RATES)
    if(NOT DEFINED ${var})
        message(FATAL_ERROR "${var} not given")
    endif()
endforeach()

if(CMAKE_HOST_WIN32)
    set(null_device "NUL")
else()
    set(null_device "/dev/null")
endif()

file(REMOVE_RECURSE "${SCRATCH}")
file(COPY "${FIXTURE}/" DESTINATION "${SCRATCH}")
# No audio in the fixture: the rows need a sample rate to get cues (#433).
execute_process(COMMAND "${GIVE_RATES}" "${SCRATCH}/engine" RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "the Engine rows got no sample rates")
endif()

function(scan_track out)
    execute_process(COMMAND "${CLI}" scan --rekordbox "${SCRATCH}/rekordbox" --track "4f0b5d"
                    RESULT_VARIABLE rc OUTPUT_VARIABLE stdout ERROR_VARIABLE stderr)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "scan exited ${rc}:\n${stdout}\n${stderr}")
    endif()
    set(${out} "${stdout}" PARENT_SCOPE)
endfunction()

# Before the sync: no hot pad on the track, so what sync writes is new.
scan_track(before)
if(before MATCHES "hot [0-9]+ @ ")
    message(FATAL_ERROR "4f0b5d.mp3 already holds a hot cue in this fixture's rekordbox, so the case would not be a pad new in rekordbox:\n${before}")
endif()

execute_process(COMMAND "${CLI}" sync --auto --rekordbox "${SCRATCH}/rekordbox" --engine "${SCRATCH}/engine"
                INPUT_FILE "${null_device}"
                RESULT_VARIABLE rc OUTPUT_VARIABLE stdout ERROR_VARIABLE stderr)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "sync exited ${rc}:\n${stdout}\n${stderr}")
endif()
if(NOT stdout MATCHES "synced 8 track\\(s\\) to rekordbox")
    message(FATAL_ERROR "sync did not do the fixture's expected work:\n${stdout}\n${stderr}")
endif()

# After: the two pads Engine has are there, with Engine's names and colours.
scan_track(after)
foreach(needle "hot 4 @ 366360ms #CE3239 \"Cue 083\"" "hot 1 @ 25307ms-27112ms \\(loop\\) #F4D338 \"Cue 084\"")
    if(NOT after MATCHES "${needle}")
        message(FATAL_ERROR "the scan after sync does not show \"${needle}\", so the new pad did not get Engine's name (#335):\n${after}")
    endif()
endforeach()

file(REMOVE_RECURSE "${SCRATCH}")
message(STATUS "cli_sync_names_new_pads: pads new in rekordbox got Engine's cue names")
