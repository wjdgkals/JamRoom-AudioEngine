# SPDX-License-Identifier: GPL-3.0-or-later
# BL-017: the commit the test programs were built from, for the first line of
# their logs. Two computers must run the same one (docs/START_HERE_KO.md), and
# a log is worth little when nobody knows which program wrote it.
# "unknown" without git; "+changes" when tracked files differed at configure.
function(jae_write_build_id out)
    set(JAE_BUILD_COMMIT unknown)
    if(GIT_EXECUTABLE)
        execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${PROJECT_SOURCE_DIR}" rev-parse --short=10 HEAD
            OUTPUT_VARIABLE id OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE rc ERROR_QUIET)
        if(rc EQUAL 0 AND id MATCHES "^[0-9a-f]+$")
            set(JAE_BUILD_COMMIT "${id}")
            execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${PROJECT_SOURCE_DIR}" status --porcelain --untracked-files=no
                OUTPUT_VARIABLE changed RESULT_VARIABLE rc ERROR_QUIET)
            if(NOT rc EQUAL 0 OR NOT changed STREQUAL "")
                string(APPEND JAE_BUILD_COMMIT "+changes")
            endif()
            # Another commit checked out: configured again by the next build.
            foreach(f HEAD logs/HEAD)
                execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${PROJECT_SOURCE_DIR}" rev-parse --git-path ${f}
                    OUTPUT_VARIABLE path OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
                get_filename_component(path "${path}" ABSOLUTE BASE_DIR "${PROJECT_SOURCE_DIR}")
                if(EXISTS "${path}")
                    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${path}")
                endif()
            endforeach()
        endif()
    endif()
    configure_file("${PROJECT_SOURCE_DIR}/cmake/BuildId.hpp.in" "${out}/BuildId.hpp" @ONLY)
    message(STATUS "Build id ${JAE_BUILD_COMMIT}")
endfunction()
