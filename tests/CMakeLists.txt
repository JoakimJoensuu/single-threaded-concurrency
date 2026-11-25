include(FetchContent)
enable_language(CXX)

set(CGREEN_WITH_UNIT_TESTS OFF CACHE BOOL "" FORCE)
set(CGREEN_WITH_STATIC_LIBRARY ON CACHE BOOL "" FORCE)
set(CGREEN_WITH_XML OFF CACHE BOOL "" FORCE)
set(CGREEN_WITH_LIBXML2 OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
  cgreen
  GIT_REPOSITORY https://github.com/cgreen-devs/cgreen.git
  GIT_TAG master
  GIT_SHALLOW TRUE)
set(CMAKE_EXPORT_COMPILE_COMMANDS OFF)
FetchContent_MakeAvailable(cgreen)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_executable(test_coroutine coroutine.c)
target_link_libraries(test_coroutine PRIVATE stc stc_warnings stc_sanitize cgreen_static)
target_include_directories(test_coroutine SYSTEM PRIVATE ${cgreen_SOURCE_DIR}/include)
if(APPLE)
  # _POSIX_C_SOURCE hides INADDR_LOOPBACK.
  target_compile_definitions(test_coroutine PRIVATE _DARWIN_C_SOURCE _POSIX_C_SOURCE=200809L)
elseif(NOT WIN32)
  target_compile_definitions(test_coroutine PRIVATE _POSIX_C_SOURCE=200809L)
endif()
if(WIN32)
  # The language check does not match this executable, so clang-cl does not
  # apply CMAKE_C_STANDARD. The target's only source is that C file.
  target_compile_options(test_coroutine PRIVATE "SHELL:/clang:-std=c11")
endif()
add_test(NAME coroutine_tests COMMAND test_coroutine)

add_executable(bench bench.c)
target_link_libraries(bench PRIVATE stc stc_warnings stc_sanitize)
target_compile_definitions(bench PRIVATE "STC_BENCH_BASELINES=\"${CMAKE_CURRENT_SOURCE_DIR}/baselines\"")
if(APPLE)
  target_compile_definitions(bench PRIVATE _DARWIN_C_SOURCE _POSIX_C_SOURCE=200809L)
elseif(NOT WIN32)
  target_compile_definitions(bench PRIVATE _POSIX_C_SOURCE=200809L)
endif()
if(WIN32)
  target_compile_options(bench PRIVATE "SHELL:/clang:-std=c11")
endif()
add_test(NAME bench COMMAND bench)
