set(TEST_NAME ${PROGRAM_NAME}Test)

set(TEST_SOURCE_FILES
    ConfigurationsTest.cpp
    HealthCheckerTest.cpp
    ReleaseManifestTest.cpp
    ArtifactStoreTest.cpp
    AgentServiceTest.cpp
    MessagingTest.cpp
    DeployCliTest.cpp
    ReleaseInstallerTest.cpp
    DeploymentEngineTest.cpp
)

if (WIN32)
    list(APPEND TEST_SOURCE_FILES WindowsProcessSupervisorTest.cpp)
    add_executable(ProcessFixture WindowsFixture.cpp)
    if (MINGW)
        target_link_options(ProcessFixture PRIVATE -static)
    elseif (MSVC)
        set_property(TARGET ProcessFixture PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    endif()
else()
    list(APPEND TEST_SOURCE_FILES ProcessSupervisorTest.cpp)
endif()

find_package(GTest CONFIG REQUIRED)

add_executable(${TEST_NAME} ${TEST_SOURCE_FILES})

target_link_libraries(${TEST_NAME} PRIVATE GTest::gtest_main Threads::Threads YirangAgentCore DeployCLICore Deploy Install Process Health Release Artifact Messaging)

if (WIN32)
    add_dependencies(${TEST_NAME} ProcessFixture)
    target_link_libraries(${TEST_NAME} PRIVATE ws2_32)
    configure_file(contract.json contract.json COPYONLY)
    target_compile_definitions(${TEST_NAME} PRIVATE YIRANG_CONTRACT_PATH="contract.json")
else()
    target_compile_definitions(${TEST_NAME} PRIVATE YIRANG_CONTRACT_PATH="${CMAKE_CURRENT_SOURCE_DIR}/contract.json")
endif()

include(GoogleTest)
gtest_discover_tests(${TEST_NAME})
