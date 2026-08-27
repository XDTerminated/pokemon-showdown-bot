# Generates version.h from src/version.h.in with the current git hash.
# Run by the `bot_version` target on EVERY build (cmake -P), so the header
# tracks HEAD without a reconfigure; configure_file only touches the output
# when the content changes, so nothing rebuilds needlessly.
#
# Inputs (-D): SOURCE_DIR, OUTPUT_FILE, PROJECT_VERSION, CMAKE_BUILD_TYPE.
find_package(Git QUIET)
set(BOT_GIT_HASH "unknown")
if(GIT_FOUND)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" -C "${SOURCE_DIR}" rev-parse --short=12 HEAD
        OUTPUT_VARIABLE hash OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE rc ERROR_QUIET)
    if(rc EQUAL 0)
        set(BOT_GIT_HASH "${hash}")
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" -C "${SOURCE_DIR}" status --porcelain --untracked-files=no
            OUTPUT_VARIABLE dirty OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        if(NOT dirty STREQUAL "")
            set(BOT_GIT_HASH "${BOT_GIT_HASH}-dirty")
        endif()
    endif()
endif()
configure_file("${SOURCE_DIR}/src/version.h.in" "${OUTPUT_FILE}" @ONLY)
