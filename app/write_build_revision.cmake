set(revision "unknown")
set(worktree_state "unknown")
if(EXISTS "${GIT_EXECUTABLE}" AND EXISTS "${SOURCE_DIR}/.git")
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" rev-parse --verify HEAD
        WORKING_DIRECTORY "${SOURCE_DIR}"
        RESULT_VARIABLE revision_status
        OUTPUT_VARIABLE revision_value
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    if(revision_status EQUAL 0 AND revision_value MATCHES "^[0-9a-f]+$")
        set(revision "${revision_value}")
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" --no-optional-locks status --porcelain
            WORKING_DIRECTORY "${SOURCE_DIR}"
            RESULT_VARIABLE worktree_status
            OUTPUT_VARIABLE worktree_changes
            ERROR_QUIET
        )
        if(worktree_status EQUAL 0)
            if(worktree_changes STREQUAL "")
                set(worktree_state "clean")
            else()
                set(worktree_state "dirty")
            endif()
        endif()
    endif()
endif()

# CONFIGURE сохраняет время изменения файла, если ревизия и состояние совпадают.
file(CONFIGURE OUTPUT "${OUTPUT_FILE}" CONTENT
    "#pragma once\n#define BRP_BUILD_REVISION \"@revision@\"\n#define BRP_BUILD_WORKTREE \"@worktree_state@\"\n"
    @ONLY
)
