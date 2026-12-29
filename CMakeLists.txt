cmake_minimum_required(VERSION 3.28...3.31)

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/common/bootstrap.cmake" NO_POLICY_SCOPE)

project(${_name} VERSION ${_version})

option(ENABLE_FRONTEND_API "Use obs-frontend-api for UI functionality" OFF)
option(ENABLE_QT "Use Qt functionality" OFF)

include(compilerconfig)
include(defaults)
include(helpers)

add_library(${CMAKE_PROJECT_NAME} MODULE)

if(NOT DEFINED OBS_PLUGIN_SKIP_DEPENDENCY_SETUP)
  set(OBS_PLUGIN_SKIP_DEPENDENCY_SETUP ON CACHE BOOL "Skip official dependency setup")
endif()

if(NOT libobs_DIR AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/vendor/obs-sdk-32.1.2/lib/cmake/libobs")
  set(libobs_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/obs-sdk-32.1.2/lib/cmake/libobs" CACHE PATH "Path to libobs CMake package")
endif()

find_package(libobs REQUIRED)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE OBS::libobs)

# Auto-detect vendored FFmpeg dependencies if not explicitly provided
if((NOT FFMPEG_INCLUDE_DIR OR NOT EXISTS "${FFMPEG_INCLUDE_DIR}/libavcodec/avcodec.h") AND
   EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/vendor/ffmpeg-8.0.1-full_build-shared/include/libavcodec/avcodec.h")
  set(FFMPEG_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/ffmpeg-8.0.1-full_build-shared/include" CACHE PATH "Directory containing FFmpeg headers" FORCE)
else()
  set(FFMPEG_INCLUDE_DIR "" CACHE PATH "Directory containing FFmpeg headers")
endif()

if((NOT AVCODEC_LIB OR NOT EXISTS "${AVCODEC_LIB}") AND
   EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/vendor/ffmpeg-sdk-8.0.1/lib/avcodec-62.lib")
  set(AVCODEC_LIB "${CMAKE_CURRENT_SOURCE_DIR}/vendor/ffmpeg-sdk-8.0.1/lib/avcodec-62.lib" CACHE FILEPATH "Path to avcodec import library" FORCE)
else()
  set(AVCODEC_LIB "" CACHE FILEPATH "Path to avcodec import library")
endif()

if((NOT AVUTIL_LIB OR NOT EXISTS "${AVUTIL_LIB}") AND
   EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/vendor/ffmpeg-sdk-8.0.1/lib/avutil-60.lib")
  set(AVUTIL_LIB "${CMAKE_CURRENT_SOURCE_DIR}/vendor/ffmpeg-sdk-8.0.1/lib/avutil-60.lib" CACHE FILEPATH "Path to avutil import library" FORCE)
else()
  set(AVUTIL_LIB "" CACHE FILEPATH "Path to avutil import library")
endif()

if((NOT SWRESAMPLE_LIB OR NOT EXISTS "${SWRESAMPLE_LIB}") AND
   EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/vendor/ffmpeg-sdk-8.0.1/lib/swresample-6.lib")
  set(SWRESAMPLE_LIB "${CMAKE_CURRENT_SOURCE_DIR}/vendor/ffmpeg-sdk-8.0.1/lib/swresample-6.lib" CACHE FILEPATH "Path to swresample import library" FORCE)
else()
  set(SWRESAMPLE_LIB "" CACHE FILEPATH "Path to swresample import library")
endif()

set(SCRCPY_PACKAGE_DIR "C:/Program Files/scrcpy/4.1" CACHE PATH "scrcpy package directory")

if(NOT EXISTS "${FFMPEG_INCLUDE_DIR}/libavcodec/avcodec.h")
  message(FATAL_ERROR "FFMPEG_INCLUDE_DIR must point to FFmpeg include directory")
endif()

foreach(import_lib IN ITEMS "${AVCODEC_LIB}" "${AVUTIL_LIB}" "${SWRESAMPLE_LIB}")
  if(NOT EXISTS "${import_lib}")
    message(FATAL_ERROR "Missing FFmpeg import library: ${import_lib}")
  endif()
endforeach()

target_sources(
  ${CMAKE_PROJECT_NAME}
  PRIVATE
    src/plugin-main.cpp
    src/airplay-dnssd.cpp
    src/airplay-h264.cpp
    src/airplay-log-filter.cpp
    src/airplay-runtime.cpp
    src/airplay-source.cpp
    src/airplay-video-format.cpp
    src/d3d11-zero-copy.cpp
    src/obs-video-presenter.cpp
    src/scrcpy-command.cpp
    src/scrcpy-disconnected-frame.cpp
    src/scrcpy-low-latency.cpp
    src/scrcpy-runtime.cpp
    src/scrcpy-settings.cpp
    src/scrcpy-source.cpp
    src/stream-telemetry.cpp
    src/airplay-dnssd.h
    src/airplay-h264.h
    src/airplay-log-filter.h
    src/airplay-runtime.h
    src/airplay-source.h
    src/airplay-video-format.h
    src/d3d11-zero-copy.h
    src/obs-video-presenter.h
    src/video-fit.h
    src/scrcpy-command.h
    src/scrcpy-disconnected-frame.h
    src/scrcpy-low-latency.h
    src/scrcpy-runtime.h
    src/scrcpy-settings.h
    src/scrcpy-source.h
    src/stream-telemetry.h
    src/iphone-tether.h
    src/iphone-tether.cpp
    src/iphone-tether-client.h
    src/iphone-tether-client.cpp
)

target_include_directories(
  ${CMAKE_PROJECT_NAME}
  PRIVATE
    "${FFMPEG_INCLUDE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/vendor/libusb-win32/include"
    src
)

target_link_libraries(
  ${CMAKE_PROJECT_NAME}
  PRIVATE
    "${AVCODEC_LIB}"
    "${AVUTIL_LIB}"
    "${SWRESAMPLE_LIB}"
    d3d11
    dxgi
    Ws2_32
    iphlpapi
    cfgmgr32
    advapi32
    ole32
    oleaut32
)

target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)

set_target_properties_plugin(${CMAKE_PROJECT_NAME} PROPERTIES OUTPUT_NAME ${_name})

string(TIMESTAMP CURRENT_YEAR "%Y")
configure_file(
  cmake/windows/resources/helper-resource.rc.in
  "${CMAKE_CURRENT_BINARY_DIR}/obs-airplay-tether-helper.rc"
)

add_executable(
  obs-airplay-tether-helper
  src/iphone-tether-helper.cpp
  src/iphone-tether.cpp
  src/iphone-tether.h
  "${CMAKE_CURRENT_BINARY_DIR}/obs-airplay-tether-helper.rc"
)
target_include_directories(
  obs-airplay-tether-helper
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/vendor/libusb-win32/include"
    src
)
target_link_libraries(
  obs-airplay-tether-helper
  PRIVATE
    iphlpapi
    cfgmgr32
    advapi32
    ole32
    oleaut32
    Ws2_32
)
target_compile_definitions(obs-airplay-tether-helper PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
set_target_properties(obs-airplay-tether-helper PROPERTIES
  WIN32_EXECUTABLE TRUE
  LINK_FLAGS "/SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup"
)

include(CTest)
if(BUILD_TESTING)
  add_executable(
    scrcpy-command-test
    tests/scrcpy-command-test.cpp
    src/scrcpy-command.cpp
  )
  target_include_directories(scrcpy-command-test PRIVATE src)
  add_test(NAME scrcpy-command-test COMMAND scrcpy-command-test)

  add_executable(
    scrcpy-disconnected-frame-test
    tests/scrcpy-disconnected-frame-test.cpp
    src/scrcpy-disconnected-frame.cpp
  )
  target_include_directories(scrcpy-disconnected-frame-test PRIVATE src)
  add_test(
    NAME scrcpy-disconnected-frame-test
    COMMAND scrcpy-disconnected-frame-test
  )

  add_executable(
    scrcpy-low-latency-test
    tests/scrcpy-low-latency-test.cpp
    src/scrcpy-low-latency.cpp
  )
  target_include_directories(scrcpy-low-latency-test PRIVATE src)
  add_test(NAME scrcpy-low-latency-test COMMAND scrcpy-low-latency-test)

  add_executable(
    airplay-video-format-test
    tests/airplay-video-format-test.cpp
    src/airplay-video-format.cpp
  )
  target_include_directories(
    airplay-video-format-test
    PRIVATE
      "${FFMPEG_INCLUDE_DIR}"
      src
  )
  add_test(NAME airplay-video-format-test COMMAND airplay-video-format-test)

  add_executable(
    airplay-log-filter-test
    tests/airplay-log-filter-test.cpp
    src/airplay-log-filter.cpp
  )
  target_include_directories(airplay-log-filter-test PRIVATE src)
  add_test(NAME airplay-log-filter-test COMMAND airplay-log-filter-test)

  add_executable(
    airplay-h264-test
    tests/airplay-h264-test.cpp
    src/airplay-h264.cpp
  )
  target_include_directories(airplay-h264-test PRIVATE src)
  add_test(NAME airplay-h264-test COMMAND airplay-h264-test)

  cmake_path(GET FFMPEG_INCLUDE_DIR PARENT_PATH FFMPEG_ROOT_DIR)
  set(FFMPEG_BIN_DIR "${FFMPEG_ROOT_DIR}/bin")

  add_executable(
    d3d11-zero-copy-test
    tests/d3d11-zero-copy-test.cpp
    src/d3d11-zero-copy.cpp
  )
  target_include_directories(
    d3d11-zero-copy-test
    PRIVATE
      "${FFMPEG_INCLUDE_DIR}"
      src
  )
  target_link_libraries(
    d3d11-zero-copy-test
    PRIVATE
      "${AVUTIL_LIB}"
      d3d11
      dxgi
  )
  target_compile_definitions(d3d11-zero-copy-test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  add_test(NAME d3d11-zero-copy-test COMMAND d3d11-zero-copy-test)
  if(EXISTS "${FFMPEG_BIN_DIR}")
    set_tests_properties(
      d3d11-zero-copy-test
      PROPERTIES ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${FFMPEG_BIN_DIR}"
    )
  endif()

  add_executable(
    scrcpy-loopback-integration-test
    tests/scrcpy-loopback-integration-test.cpp
    src/scrcpy-command.cpp
    src/scrcpy-low-latency.cpp
  )
  target_include_directories(
    scrcpy-loopback-integration-test
    PRIVATE
      "${FFMPEG_INCLUDE_DIR}"
      src
  )
  target_link_libraries(
    scrcpy-loopback-integration-test
    PRIVATE
      "${AVCODEC_LIB}"
      "${AVUTIL_LIB}"
      Ws2_32
  )
  target_compile_definitions(scrcpy-loopback-integration-test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  add_test(NAME scrcpy-loopback-integration-test COMMAND scrcpy-loopback-integration-test)
  if(EXISTS "${FFMPEG_BIN_DIR}")
    set_tests_properties(
      scrcpy-loopback-integration-test
      PROPERTIES ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${FFMPEG_BIN_DIR}"
    )
  endif()

  add_executable(
    airplay-replay-integration-test
    tests/airplay-replay-integration-test.cpp
    src/airplay-dnssd.cpp
    src/airplay-h264.cpp
    src/airplay-video-format.cpp
  )
  target_include_directories(
    airplay-replay-integration-test
    PRIVATE
      "${FFMPEG_INCLUDE_DIR}"
      src
  )
  target_link_libraries(
    airplay-replay-integration-test
    PRIVATE
      "${AVCODEC_LIB}"
      "${AVUTIL_LIB}"
      advapi32
      iphlpapi
      Ws2_32
  )
  target_compile_definitions(airplay-replay-integration-test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  add_test(NAME airplay-replay-integration-test COMMAND airplay-replay-integration-test)
  if(EXISTS "${FFMPEG_BIN_DIR}")
    set_tests_properties(
      airplay-replay-integration-test
      PROPERTIES ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${FFMPEG_BIN_DIR}"
    )
  endif()

  add_executable(
    tether-protocol-and-schema-test
    tests/tether-protocol-and-schema-test.cpp
    src/iphone-tether.cpp
    src/stream-telemetry.cpp
  )
  target_include_directories(
    tether-protocol-and-schema-test
    PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/vendor/libusb-win32/include"
      src
  )
  target_link_libraries(
    tether-protocol-and-schema-test
    PRIVATE
      iphlpapi
      cfgmgr32
      advapi32
      ole32
      oleaut32
      Ws2_32
  )
  target_compile_definitions(tether-protocol-and-schema-test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  add_test(NAME tether-protocol-and-schema-test COMMAND tether-protocol-and-schema-test)

  add_executable(
    locale-completeness-test
    tests/locale-completeness-test.cpp
  )
  add_test(
    NAME locale-completeness-test
    COMMAND
      locale-completeness-test
      "${CMAKE_CURRENT_SOURCE_DIR}/data/locale"
      "${CMAKE_CURRENT_SOURCE_DIR}/src"
  )
endif()
