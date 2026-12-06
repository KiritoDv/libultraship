find_program(GIT_EXECUTABLE git REQUIRED)
execute_process(
    COMMAND "${GIT_EXECUTABLE}" apply --unidiff-zero --reverse --check "${patch_file}"
    WORKING_DIRECTORY "${source_dir}"
    OUTPUT_QUIET ERROR_QUIET RESULT_VARIABLE already_applied
)
if(NOT already_applied EQUAL 0)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" apply --unidiff-zero "${patch_file}"
        WORKING_DIRECTORY "${source_dir}"
        COMMAND_ERROR_IS_FATAL ANY
    )
endif()
