include(FetchContent)
enable_language(CXX)

set(CGREEN_WITH_UNIT_TESTS OFF CACHE BOOL "" FORCE)
set(CGREEN_WITH_STATIC_LIBRARY ON CACHE BOOL "" FORCE)
set(CGREEN_WITH_XML OFF CACHE BOOL "" FORCE)
set(CGREEN_WITH_LIBXML2 OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
  cgreen
  GIT_REPOSITORY https://github.com/JoakimJoensuu/cgreen.git
  GIT_TAG fix-windows-clang-cl
  GIT_SHALLOW TRUE)
set(CMAKE_EXPORT_COMPILE_COMMANDS OFF)
FetchContent_MakeAvailable(cgreen)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_executable(test_yield yield.c)
target_link_libraries(test_yield PRIVATE stc stc_warnings stc_sanitize cgreen_static)
target_include_directories(test_yield SYSTEM PRIVATE ${cgreen_SOURCE_DIR}/include)
add_test(NAME yield_tests COMMAND test_yield)
