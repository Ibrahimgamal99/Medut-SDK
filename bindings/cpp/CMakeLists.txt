cmake_minimum_required(VERSION 3.16)
project(medut_cpp_examples LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Path to the pre-built SDK distribution (can be overridden on the command line)
if(NOT MEDUT_DIST_DIR)
  if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    set(MEDUT_DIST_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../dist/macos/universal")
  elseif(WIN32)
    # scripts/build-windows.ps1 -Arch x64|arm64 -> dist/windows/<arch>
    if(CMAKE_GENERATOR_PLATFORM MATCHES "^(ARM64|arm64)$" OR
       (NOT CMAKE_GENERATOR_PLATFORM AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(ARM64|arm64|aarch64)$"))
      set(MEDUT_DIST_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../dist/windows/arm64")
    else()
      set(MEDUT_DIST_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../dist/windows/x64")
    endif()
  else()
    # scripts/build-linux.sh names the directory after `uname -m`.
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
      set(MEDUT_DIST_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../dist/linux/aarch64")
    else()
      set(MEDUT_DIST_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../dist/linux/x86_64")
    endif()
  endif()
endif()

if(WIN32)
  set(_sdk_lib "${MEDUT_DIST_DIR}/medut.dll")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
  set(_sdk_lib "${MEDUT_DIST_DIR}/medut.dylib")
else()
  set(_sdk_lib "${MEDUT_DIST_DIR}/medut.so")
endif()

if(NOT EXISTS "${_sdk_lib}")
  message(FATAL_ERROR
    "Medut shared library not found at ${_sdk_lib}.\n"
    "Run the appropriate build script from the repo root first:\n"
    "  Linux:  bash scripts/build-linux.sh\n"
    "  macOS:  bash scripts/build-macos.sh\n"
    "  Windows: scripts\\build-windows.ps1")
endif()

add_library(medut SHARED IMPORTED)
set_target_properties(medut PROPERTIES
  IMPORTED_LOCATION             "${_sdk_lib}"
  INTERFACE_INCLUDE_DIRECTORIES "${MEDUT_DIST_DIR}/include;${CMAKE_CURRENT_SOURCE_DIR}")

if(WIN32)
  set_target_properties(medut PROPERTIES
    IMPORTED_IMPLIB "${MEDUT_DIST_DIR}/medut.lib")
endif()

# ── Examples ──────────────────────────────────────────────────────────────────
file(GLOB EXAMPLE_SRCS "${CMAKE_CURRENT_SOURCE_DIR}/examples/*.cpp")
foreach(src ${EXAMPLE_SRCS})
  get_filename_component(name ${src} NAME_WE)
  add_executable(${name} ${src})
  # medut.so carries libopus inside and links libpulse itself (by soname
  # when the -devel symlink is missing), so the examples need nothing more.
  target_link_libraries(${name} PRIVATE medut)

  # Copy the shared library next to the binary so it runs without LD_LIBRARY_PATH
  add_custom_command(TARGET ${name} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${_sdk_lib}"
      "$<TARGET_FILE_DIR:${name}>/$<TARGET_FILE_NAME:medut>")
endforeach()
