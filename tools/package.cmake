set(archive "${CPACK_TOPLEVEL_DIRECTORY}/${CPACK_PACKAGE_FILE_NAME}.zip")
execute_process(
    COMMAND pwsh.exe -NoLogo -NoProfile -NonInteractive -File "${CMAKE_CURRENT_LIST_DIR}/package.ps1"
            -Source "${CPACK_TEMPORARY_DIRECTORY}" -Destination "${archive}"
    COMMAND_ERROR_IS_FATAL ANY)
set(CPACK_EXTERNAL_BUILT_PACKAGES "${archive}")
