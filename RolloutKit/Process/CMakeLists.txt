set(LIBRARY_NAME Process)

set(HEADER_FILES
    ProcessTypes.h
    IProcessSupervisor.h
    ProcessIdentity.h
    ISystemControl.h
    NativeProcess.h
)

set(SOURCE_FILES "")

if (WIN32)
    list(APPEND HEADER_FILES WindowsHandle.h WindowsProcessSupervisor.h WindowsSystemControl.h)
    list(APPEND SOURCE_FILES WindowsProcessSupervisor.cpp WindowsProcessIdentity.cpp WindowsSystemControl.cpp)
else()
    list(APPEND HEADER_FILES PosixExec.h PosixProcessSupervisor.h PosixSystemControl.h)
    list(APPEND SOURCE_FILES PosixProcessSupervisor.cpp PosixProcessIdentity.cpp PosixSystemControl.cpp)
endif()

add_library(${LIBRARY_NAME} STATIC ${SOURCE_FILES} ${HEADER_FILES})

target_include_directories(${LIBRARY_NAME} PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(${LIBRARY_NAME} PUBLIC Threads::Threads)

if (WIN32)
    target_link_libraries(Process PRIVATE advapi32 user32)
endif()
