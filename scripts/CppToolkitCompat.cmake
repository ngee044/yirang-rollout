find_package(Git REQUIRED)

set(logger_source "${CMAKE_CURRENT_SOURCE_DIR}/.cpptoolkit/Utilities")
set(logger_patch "${CMAKE_CURRENT_SOURCE_DIR}/scripts/cpptoolkit-logger.patch")
set(logger_build "${CMAKE_CURRENT_BINARY_DIR}/toolkit-compat")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${logger_patch}")
foreach(file IN ITEMS Log.cpp Logger.cpp)
    configure_file("${logger_source}/${file}" "${logger_build}/source/${file}" COPYONLY)
endforeach()
execute_process(
    COMMAND "${GIT_EXECUTABLE}" apply --no-index --ignore-space-change "${logger_patch}"
    WORKING_DIRECTORY "${logger_build}/source"
    COMMAND_ERROR_IS_FATAL ANY
)
foreach(file IN ITEMS Log.cpp Logger.cpp)
    configure_file("${logger_build}/source/${file}" "${logger_build}/${file}" COPYONLY)
    set_source_files_properties("${logger_source}/${file}" TARGET_DIRECTORY Utilities PROPERTIES HEADER_FILE_ONLY TRUE)
    target_sources(Utilities PRIVATE "${logger_build}/${file}")
endforeach()

if (CMAKE_SYSTEM_NAME STREQUAL "Linux" OR MINGW)
    set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/.cpptoolkit/Utilities/Compressor.cpp"
        TARGET_DIRECTORY Utilities APPEND PROPERTY COMPILE_OPTIONS -include cstring)
endif()
