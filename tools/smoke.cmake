# Runs a tiny benchmark. Multi-config generators put programs in a subdirectory.
find_program(BENCH strata_bench PATHS "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/${CONFIG}"
             NO_DEFAULT_PATH REQUIRED)
execute_process(COMMAND "${BENCH}" 20000 100 COMMAND_ERROR_IS_FATAL ANY)
