FetchContent_Declare(arduinojson
  GIT_REPOSITORY https://github.com/bblanchon/ArduinoJson.git
  GIT_TAG v7.4.2
)
FetchContent_GetProperties(arduinojson)
if(NOT arduinojson_POPULATED)
  FetchContent_MakeAvailable(arduinojson)
endif()
add_executable(FontManifestReaderTest
  FontManifestReaderTest.cpp
  ${REPO_ROOT}/src/activities/settings/FontManifestReader.cpp
  ${REPO_ROOT}/freeink-sdk/libs/network/JsonSax/src/StreamingJsonParser.cpp
)
target_include_directories(FontManifestReaderTest PRIVATE
  ${REPO_ROOT}/src/activities/settings
  ${REPO_ROOT}/test/chapter_html_slim_parser/stubs
  ${REPO_ROOT}/lib/Memory
  ${arduinojson_SOURCE_DIR}/src
  ${REPO_ROOT}/lib/Serialization
  ${REPO_ROOT}/freeink-sdk/libs/network/JsonSax/include
)
target_link_libraries(FontManifestReaderTest PRIVATE crosspoint_test_common GTest::gtest_main)
gtest_discover_tests(FontManifestReaderTest)
