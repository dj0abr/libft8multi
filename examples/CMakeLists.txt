cmake_minimum_required(VERSION 3.20)
project(libft8multi_examples LANGUAGES CXX)

find_package(libft8multi CONFIG REQUIRED)
find_package(Qt5Widgets 5.15 CONFIG REQUIRED)
find_package(Qt5Multimedia 5.15 CONFIG REQUIRED)
find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(SAMPLERATE REQUIRED IMPORTED_TARGET samplerate)

add_executable(ft8-example loopback.cpp)
target_link_libraries(ft8-example PRIVATE libft8multi::libft8multi)
target_compile_options(ft8-example PRIVATE -Wall -Wextra -Wpedantic)

add_executable(ft8-test-gui gui.cpp soundcard.cpp)
target_link_libraries(ft8-test-gui PRIVATE libft8multi::libft8multi Qt5::Widgets Qt5::Multimedia
  PkgConfig::SAMPLERATE Threads::Threads)
target_compile_options(ft8-test-gui PRIVATE -Wall -Wextra -Wpedantic)

include(CTest)
if(BUILD_TESTING)
  add_test(NAME codec COMMAND ft8-example --self-test "${CMAKE_CURRENT_SOURCE_DIR}/../tests/data")
  add_test(NAME qt-startup COMMAND ft8-test-gui --smoke-test "${CMAKE_CURRENT_SOURCE_DIR}/../config.example.json")
  add_executable(audio-test audio_test.cpp soundcard.cpp)
  target_link_libraries(audio-test PRIVATE libft8multi::libft8multi Qt5::Multimedia PkgConfig::SAMPLERATE Threads::Threads)
  add_test(NAME soundcard-resampling COMMAND audio-test)
  set_tests_properties(qt-startup PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
  set_tests_properties(codec qt-startup soundcard-resampling PROPERTIES TIMEOUT 45)
endif()

