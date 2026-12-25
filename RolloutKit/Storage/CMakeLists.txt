set(LIBRARY_NAME Storage)

find_package(Boost REQUIRED COMPONENTS json)
find_package(utf8proc CONFIG REQUIRED)

add_library(${LIBRARY_NAME} STATIC ConfigurationReader.cpp ConfigurationReader.h DirectorySwap.cpp DirectorySwap.h FileSync.cpp FileSync.h JsonFile.cpp JsonFile.h ReleasePath.cpp ReleasePath.h)

target_include_directories(${LIBRARY_NAME} PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(${LIBRARY_NAME} PUBLIC Boost::json PRIVATE utf8proc::utf8proc)
