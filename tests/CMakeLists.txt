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
if(WIN32)
  set(cgreen_ssize "${CMAKE_CURRENT_BINARY_DIR}/cgreen_ssize.h")
  file(
    WRITE "${cgreen_ssize}"
    "#include <BaseTsd.h>\n#ifndef _SSIZE_T_DEFINED\ntypedef SSIZE_T ssize_t;\n#define _SSIZE_T_DEFINED\n#endif\n"
  )
  foreach(cgreen_target cgreen_shared cgreen_static)
    if(TARGET ${cgreen_target})
      target_include_directories(
        ${cgreen_target} PRIVATE ${cgreen_SOURCE_DIR}/include/cgreen/internal/windows_headers)
      target_compile_options(${cgreen_target} PRIVATE "/FI${cgreen_ssize}")
    endif()
  endforeach()
endif()
