set(EXECUTABLE_NAME YirangAgent)

project(${EXECUTABLE_NAME} VERSION ${YIRANG_VERSION} LANGUAGES CXX)

set(CORE_LIBRARY_NAME YirangAgentCore)

set(CORE_HEADER_FILES
    Configurations.h
    CommandJournal.h
    AgentMessage.h
    AgentService.h
    AgentStorage.h
)

set(CORE_SOURCE_FILES
    Configurations.cpp
    CommandJournal.cpp
    AgentMessage.cpp
    AgentService.cpp
    AgentStorage.cpp
)

add_library(${CORE_LIBRARY_NAME} STATIC ${CORE_SOURCE_FILES} ${CORE_HEADER_FILES})

target_include_directories(${CORE_LIBRARY_NAME} PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

find_package(Boost REQUIRED COMPONENTS json)

target_link_libraries(${CORE_LIBRARY_NAME} PUBLIC Contract Storage Utilities Boost::json Artifact Release Messaging Deploy)

set(SOURCE_FILES
    main.cpp
)

if (WIN32)
    list(APPEND SOURCE_FILES WindowsService.cpp WindowsService.h)
endif()

add_executable(${EXECUTABLE_NAME} ${SOURCE_FILES})

set_target_properties(${EXECUTABLE_NAME} PROPERTIES OUTPUT_NAME yirang-agent)

target_link_libraries(${EXECUTABLE_NAME} PRIVATE Threads::Threads ${CORE_LIBRARY_NAME})
target_compile_definitions(${EXECUTABLE_NAME} PRIVATE YIRANG_AGENT_VERSION="${PROJECT_VERSION}")

set(JSON_FILES
    yirang_agent_configurations.json
)

foreach(JSON_FILE IN LISTS JSON_FILES)
    add_custom_command(TARGET ${EXECUTABLE_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/${JSON_FILE}"
            "$<TARGET_FILE_DIR:${EXECUTABLE_NAME}>/${JSON_FILE}"
    )
endforeach()
