set(LIBRARY_NAME AwsRuntime)

add_library(${LIBRARY_NAME} STATIC AwsConfiguration.cpp AwsConfiguration.h)
target_include_directories(${LIBRARY_NAME} PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(${LIBRARY_NAME} PUBLIC AWSService)
