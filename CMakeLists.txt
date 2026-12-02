cmake_minimum_required(VERSION 3.20)
project(libft8multi VERSION 0.3.5 LANGUAGES CXX Fortran)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
find_package(PkgConfig REQUIRED)
pkg_check_modules(FFTW REQUIRED IMPORTED_TARGET fftw3f)
pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)
find_path(FFTW_FORTRAN_INCLUDE fftw3.f03 HINTS ${FFTW_INCLUDE_DIRS} REQUIRED)
find_package(Boost REQUIRED)
find_package(Threads REQUIRED)
find_package(nlohmann_json 3.10 REQUIRED)
if(NOT CMAKE_Fortran_COMPILER_ID STREQUAL "GNU")
  message(FATAL_ERROR "Der WSJT-X-Codec benötigt GNU Fortran.")
endif()

include(vendor/wsjtx/sources.cmake)
include(cmake/Wsjtx.cmake)
add_library(wsjtx_codec STATIC ${WSJTX_SOURCES} ${WSJTX_GENERATED}
  src/codec_budget.f90 src/codec_bridge.f90)
set_target_properties(wsjtx_codec PROPERTIES POSITION_INDEPENDENT_CODE ON
  Fortran_MODULE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/modules")
target_include_directories(wsjtx_codec PRIVATE vendor/wsjtx/lib vendor/wsjtx/lib/ft8 vendor/wsjtx/lib/ft4
  "${CMAKE_CURRENT_BINARY_DIR}/modules" "${FFTW_FORTRAN_INCLUDE}" ${Boost_INCLUDE_DIRS})
target_compile_options(wsjtx_codec PRIVATE
  $<$<COMPILE_LANGUAGE:Fortran>:-fallow-argument-mismatch;-ffree-line-length-none>)
target_link_libraries(wsjtx_codec PUBLIC PkgConfig::FFTW)

add_library(libft8multi SHARED src/codec.cpp src/message.cpp src/engine.cpp src/logbook.cpp src/qrz.cpp)
add_library(libft8multi::libft8multi ALIAS libft8multi)
set_target_properties(libft8multi PROPERTIES OUTPUT_NAME ft8multi VERSION ${PROJECT_VERSION} SOVERSION 1)
target_compile_features(libft8multi PUBLIC cxx_std_20)
target_include_directories(libft8multi PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_compile_options(libft8multi PRIVATE -Wall -Wextra -Wpedantic)
target_compile_definitions(libft8multi PRIVATE LIBFT8MULTI_VERSION="${PROJECT_VERSION}")
target_link_options(libft8multi PRIVATE "LINKER:--exclude-libs,ALL" "LINKER:--no-undefined")
target_link_libraries(libft8multi PRIVATE wsjtx_codec nlohmann_json::nlohmann_json Threads::Threads PkgConfig::CURL)

install(TARGETS libft8multi EXPORT libft8multiTargets LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
set(package_dir "${CMAKE_INSTALL_LIBDIR}/cmake/libft8multi")
install(EXPORT libft8multiTargets NAMESPACE libft8multi:: DESTINATION "${package_dir}")
configure_package_config_file(cmake/libft8multiConfig.cmake.in
  "${CMAKE_CURRENT_BINARY_DIR}/libft8multiConfig.cmake" INSTALL_DESTINATION "${package_dir}")
write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/libft8multiConfigVersion.cmake"
  COMPATIBILITY SameMajorVersion)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/libft8multiConfig.cmake"
  "${CMAKE_CURRENT_BINARY_DIR}/libft8multiConfigVersion.cmake" DESTINATION "${package_dir}")
install(FILES COPYING vendor/wsjtx/AUTHORS DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/doc/libft8multi")

include(CTest)
if(BUILD_TESTING)
  add_executable(engine-test tests/engine.cpp)
  target_link_libraries(engine-test PRIVATE libft8multi::libft8multi)
  add_test(NAME engine COMMAND engine-test)
  add_executable(qso-replay tests/qso_replay.cpp)
  target_link_libraries(qso-replay PRIVATE libft8multi::libft8multi)
  add_test(NAME qso-replay COMMAND qso-replay)
  add_test(NAME qso-parallel COMMAND qso-replay --parallel)
  add_executable(logbook-test tests/logbook.cpp)
  target_include_directories(logbook-test PRIVATE src)
  target_link_libraries(logbook-test PRIVATE libft8multi::libft8multi)
  add_test(NAME logbook COMMAND logbook-test)
  set_tests_properties(engine logbook PROPERTIES TIMEOUT 30)
  set_tests_properties(qso-replay qso-parallel PROPERTIES TIMEOUT 60)
endif()

