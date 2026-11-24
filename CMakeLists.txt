cmake_minimum_required(VERSION 3.21)
project(single-threaded-concurrency LANGUAGES C)

if(NOT WIN32 AND NOT APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "stc supports Linux, macOS, and Windows")
endif()
if(WIN32 AND NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
  message(FATAL_ERROR "Windows builds need Clang")
endif()
if(NOT WIN32)
  enable_language(ASM)
endif()

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(WIN32)
  # The Visual Studio generator turns the C standard into LanguageStandard_C, and
  # the ClangCL toolset does not pass that value to the compiler.
  set(CMAKE_C17_STANDARD_COMPILE_OPTION "/clang:-std=c17")
  set(CMAKE_C17_EXTENSION_COMPILE_OPTION "/clang:-std=c17")
endif()

if(PROJECT_IS_TOP_LEVEL AND NOT CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
  file(REMOVE "${CMAKE_SOURCE_DIR}/compile_commands.json")
  file(CREATE_LINK "${CMAKE_BINARY_DIR}/compile_commands.json"
       "${CMAKE_SOURCE_DIR}/compile_commands.json" SYMBOLIC COPY_ON_ERROR)
endif()

add_library(stc_warnings INTERFACE)
if(WIN32)
  # clang-cl treats -Wall as /Wall, which enables every warning.
  target_compile_options(
    stc_warnings
    INTERFACE
      "$<$<COMPILE_LANGUAGE:C>:/W4;-Wpedantic;-Werror;-Wconversion;-Wformat=2;-Wmissing-prototypes;-Wshadow;-Wstrict-prototypes>"
  )
else()
  target_compile_options(
    stc_warnings
    INTERFACE
      "$<$<COMPILE_LANGUAGE:C>:-Wall;-Wextra;-Wpedantic;-Werror;-Wconversion;-Wformat=2;-Wmissing-prototypes;-Wshadow;-Wstrict-prototypes>"
  )
endif()
add_library(stc_sanitize INTERFACE)
option(STC_SANITIZE "Build with sanitizers" ON)
if(STC_SANITIZE AND NOT WIN32 AND PROJECT_IS_TOP_LEVEL AND (CMAKE_C_COMPILER_ID MATCHES "Clang" OR CMAKE_C_COMPILER_ID STREQUAL "GNU"))
  target_compile_options(
    stc_sanitize
    INTERFACE
      "$<$<COMPILE_LANGUAGE:C>:-g;-fsanitize=address,undefined;-fno-omit-frame-pointer;-fno-sanitize-recover=all>"
  )
  target_link_options(stc_sanitize INTERFACE -fsanitize=address,undefined)
endif()

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
  set(stc_arch x64)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
  set(stc_arch arm64)
else()
  message(FATAL_ERROR "stc supports x64 and arm64")
endif()

if(WIN32)
  add_library(stc src/stc.c src/windows.c)
else()
  if(APPLE)
    set(stc_platform_source src/apple.c)
  else()
    set(stc_platform_source src/linux.c)
  endif()
  if(stc_arch STREQUAL "x64")
    set(stc_switch_source src/switch_x86_64.S)
  else()
    set(stc_switch_source src/switch_aarch64.S)
  endif()
  add_library(stc src/stc.c ${stc_platform_source} ${stc_switch_source})
endif()
target_include_directories(stc PUBLIC include)
target_compile_features(stc PUBLIC c_std_17)
if(APPLE)
  # _POSIX_C_SOURCE hides MAP_ANON and the pthread stack calls.
  target_compile_definitions(stc PRIVATE _DARWIN_C_SOURCE _POSIX_C_SOURCE=200809L)
elseif(NOT WIN32)
  target_compile_definitions(stc PRIVATE _POSIX_C_SOURCE=200809L)
endif()
target_link_libraries(stc PRIVATE stc_warnings stc_sanitize)
if(APPLE)
  find_package(Threads REQUIRED)
  target_link_libraries(stc PUBLIC Threads::Threads)
endif()
if(WIN32)
  target_link_libraries(stc PUBLIC ws2_32)
endif()

option(STC_EXAMPLES "Build examples" ${PROJECT_IS_TOP_LEVEL})
option(STC_TESTS "Build tests" ${PROJECT_IS_TOP_LEVEL})

if(STC_TESTS)
  enable_testing()
endif()

if(STC_EXAMPLES)
  add_subdirectory(examples)
endif()

if(STC_TESTS)
  add_subdirectory(tests)
endif()
