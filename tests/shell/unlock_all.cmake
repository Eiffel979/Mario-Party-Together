# --test-unlock-all (ADR 0008, "Test-only unlock-all sessions"; the exception in point 1 of the
# ADR 0006 amendment for M4-06): a session under the option records nothing and writes no save.
#
#   cmake -DSHELL=<mpt_shell_fake> -DSHELL_UNLOCK=<mpt_shell_fake_unlock>
#         -DWORK_DIR=<empty scratch folder> -P unlock_all.cmake
#
# SHELL registers a FakeRuntime "mp4" with no unlock-all factory. SHELL_UNLOCK registers the
# scripted party (it saves at frame 300 and is finished by frame 410) with one that prints
# "fake: test_unlock_all_runtime built", and for a windowed run a scripted launcher that
# starts the party through requestStart, stops it once finished and prints SessionStatus.
# Each check under the option has a control run without it, so no check passes vacuously.
# Checks, in order:
#   1. a title without the factory boots normally, says so and records nothing;
#   2. control: without the option, a --title party records and saves, and the factory is unused;
#   3. under the option, a --title party uses the factory, finishes, and leaves every file of
#      that used user dir (replays, summaries, save slot) byte for byte as it was;
#   4. the same on a fresh user dir: no replays folder and no save slot at all;
#   5. control: a launcher-started party without the option records and saves;
#   6. under the option, a launcher-started party uses the factory, finishes, reports an
#      empty replay path, and writes no replay and no save.

foreach(var SHELL SHELL_UNLOCK WORK_DIR)
  if(NOT DEFINED ${var})
    message(FATAL_ERROR "unlock_all.cmake needs -D${var}=...")
  endif()
endforeach()

file(REMOVE_RECURSE "${WORK_DIR}")
set(marker "fake: test_unlock_all_runtime built")

function(run_shell out_var code_var exe)
  execute_process(COMMAND "${exe}" ${ARGN} OUTPUT_VARIABLE out ERROR_VARIABLE err RESULT_VARIABLE code)
  set(${out_var} "${out}\n${err}" PARENT_SCOPE)
  set(${code_var} "${code}" PARENT_SCOPE)
endfunction()

# A windowed run (so the shell creates the launcher) on the SDL dummy drivers, so it needs no
# display or audio device.
function(run_windowed out_var code_var exe)
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -E env SDL_VIDEO_DRIVER=dummy SDL_AUDIO_DRIVER=dummy SDL_RENDER_DRIVER=software
            "${exe}" ${ARGN}
    OUTPUT_VARIABLE out ERROR_VARIABLE err RESULT_VARIABLE code)
  set(${out_var} "${out}\n${err}" PARENT_SCOPE)
  set(${code_var} "${code}" PARENT_SCOPE)
endfunction()

function(expect_ok label out code)
  if(NOT code EQUAL 0)
    message(FATAL_ERROR "${label}: exited with ${code}\n${out}")
  endif()
endfunction()

function(expect_match label out regex)
  if(NOT out MATCHES "${regex}")
    message(FATAL_ERROR "${label}: output does not match ${regex}\n${out}")
  endif()
endfunction()

function(expect_no_match label out regex)
  if(out MATCHES "${regex}")
    message(FATAL_ERROR "${label}: output matches ${regex}\n${out}")
  endif()
endfunction()

function(expect_exists label path)
  if(NOT EXISTS "${path}")
    message(FATAL_ERROR "${label}: ${path} was not written")
  endif()
endfunction()

function(expect_absent label path)
  if(EXISTS "${path}")
    message(FATAL_ERROR "${label}: ${path} exists")
  endif()
endfunction()

# Every file under the user dir with its SHA-256, sorted: what a run must leave unchanged.
function(user_files result user)
  file(GLOB_RECURSE files LIST_DIRECTORIES false RELATIVE "${user}" "${user}/*")
  list(SORT files)
  set(listing "")
  foreach(f IN LISTS files)
    file(SHA256 "${user}/${f}" h)
    list(APPEND listing "${f}=${h}")
  endforeach()
  set(${result} "${listing}" PARENT_SCOPE)
endfunction()

# The record lines the shell prints (ADR 0006 amendment for M4-06): "recording to PATH",
# "recorded PATH" and "summary PATH", each at the start of a line.
set(record_lines "(^|\n)(recording to |recorded |summary )")

# 1. A title without the factory.
set(user "${WORK_DIR}/plain")
run_shell(out code "${SHELL}" --headless --title mp4 --seed 7 --frames 60 --test-unlock-all --user-dir "${user}")
expect_ok("no factory" "${out}" "${code}")
expect_match("no factory" "${out}" "mp4 has no unlock-all mode; it boots normally")
expect_match("no factory" "${out}" "this session is not recorded and its saves are not kept")
expect_no_match("no factory" "${out}" "${record_lines}")
expect_absent("no factory" "${user}/replays")

# 2. Control: a --title party without the option records and saves.
set(user "${WORK_DIR}/used")
set(slot "${user}/saves/mp4/USA/slot0.mptsave")
run_shell(out code "${SHELL_UNLOCK}" --headless --title mp4 --seed 11 --frames 600 --user-dir "${user}")
expect_ok("control --title" "${out}" "${code}")
expect_match("control --title" "${out}" "party: phase finished")
expect_match("control --title" "${out}" "(^|\n)recorded [^\n]*mp4-11-1[.]mptr")
expect_no_match("control --title" "${out}" "${marker}")
expect_exists("control --title" "${user}/replays/mp4-11-1.mptr")
expect_exists("control --title" "${slot}")

# 3. Under the option on that user dir: the factory, a finished party, nothing written.
user_files(before "${user}")
run_shell(out code "${SHELL_UNLOCK}" --headless --title mp4 --seed 11 --frames 600 --test-unlock-all
          --user-dir "${user}")
expect_ok("--title unlocked" "${out}" "${code}")
expect_match("--title unlocked" "${out}" "${marker}")
expect_no_match("--title unlocked" "${out}" "has no unlock-all mode")
expect_match("--title unlocked" "${out}" "party: phase finished")
expect_match("--title unlocked" "${out}" "this session is not recorded and its saves are not kept")
expect_no_match("--title unlocked" "${out}" "${record_lines}")
user_files(after "${user}")
if(NOT "${before}" STREQUAL "${after}")
  message(FATAL_ERROR "--title unlocked changed the user dir:\nbefore: ${before}\nafter: ${after}\n${out}")
endif()

# 4. Under the option on a fresh user dir: no replays folder and no save slot.
set(user "${WORK_DIR}/fresh")
run_shell(out code "${SHELL_UNLOCK}" --headless --title mp4 --seed 11 --frames 600 --test-unlock-all
          --user-dir "${user}")
expect_ok("--title unlocked, fresh" "${out}" "${code}")
expect_match("--title unlocked, fresh" "${out}" "${marker}")
expect_match("--title unlocked, fresh" "${out}" "party: phase finished")
expect_absent("--title unlocked, fresh" "${user}/replays")
expect_absent("--title unlocked, fresh" "${user}/saves/mp4/USA/slot0.mptsave")

# 5. Control: a launcher-started party without the option records and saves. --frames is
# only a backstop; the scripted launcher quits once the party has stopped.
set(user "${WORK_DIR}/launcher_control")
run_windowed(out code "${SHELL_UNLOCK}" --frames 3000 --user-dir "${user}")
expect_ok("control launcher" "${out}" "${code}")
expect_match("control launcher" "${out}" "launcher: stopped, phase finished, turn 3/3, replay <[^>]*mp4-11-1[.]mptr>")
expect_no_match("control launcher" "${out}" "${marker}")
expect_exists("control launcher" "${user}/replays/mp4-11-1.mptr")
expect_exists("control launcher" "${user}/replays/mp4-11-1.summary.txt")
expect_exists("control launcher" "${user}/saves/mp4/USA/slot0.mptsave")

# 6. Under the option, a launcher-started party: the factory, a finished party, an empty
# replay path (ADR 0006 amendment for M4-06, point 6), no replay and no save.
set(user "${WORK_DIR}/launcher")
run_windowed(out code "${SHELL_UNLOCK}" --frames 3000 --test-unlock-all --user-dir "${user}")
expect_ok("launcher unlocked" "${out}" "${code}")
expect_match("launcher unlocked" "${out}" "${marker}")
expect_match("launcher unlocked" "${out}" "launcher: stopped, phase finished, turn 3/3, replay <>")
expect_match("launcher unlocked" "${out}" "this session is not recorded and its saves are not kept")
expect_no_match("launcher unlocked" "${out}" "${record_lines}")
expect_absent("launcher unlocked" "${user}/replays")
expect_absent("launcher unlocked" "${user}/saves/mp4/USA/slot0.mptsave")

message(STATUS "unlock-all: the factory is used; --title and launcher sessions record nothing and keep no saves")
