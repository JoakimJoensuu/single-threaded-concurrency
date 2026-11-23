add_executable(yield yield.c)
target_link_libraries(yield PRIVATE stc stc_warnings stc_sanitize)

add_executable(cleanup cleanup.c)
target_link_libraries(cleanup PRIVATE stc stc_warnings stc_sanitize)

add_executable(sleep sleep.c)
target_link_libraries(sleep PRIVATE stc stc_warnings stc_sanitize)

add_executable(watch watch.c)
target_link_libraries(watch PRIVATE stc stc_warnings stc_sanitize)
if(NOT WIN32)
  target_compile_definitions(watch PRIVATE _POSIX_C_SOURCE=200809L)
endif()

add_executable(deadline deadline.c)
target_link_libraries(deadline PRIVATE stc stc_warnings stc_sanitize)
if(NOT WIN32)
  target_compile_definitions(deadline PRIVATE _POSIX_C_SOURCE=200809L)
endif()

add_executable(timer timer.c)
target_link_libraries(timer PRIVATE stc stc_warnings stc_sanitize)

add_executable(stop stop.c)
target_link_libraries(stop PRIVATE stc stc_warnings stc_sanitize)

add_executable(join join.c)
target_link_libraries(join PRIVATE stc stc_warnings stc_sanitize)

add_executable(queue queue.c)
target_link_libraries(queue PRIVATE stc stc_warnings stc_sanitize)

add_executable(pull pull.c)
target_link_libraries(pull PRIVATE stc stc_warnings stc_sanitize)

add_executable(profile profile.c)
target_link_libraries(profile PRIVATE stc stc_warnings stc_sanitize)
if(APPLE)
  # _POSIX_C_SOURCE hides INADDR_LOOPBACK.
  target_compile_definitions(profile PRIVATE _DARWIN_C_SOURCE _POSIX_C_SOURCE=200809L)
elseif(NOT WIN32)
  target_compile_definitions(profile PRIVATE _POSIX_C_SOURCE=200809L)
endif()

add_executable(read read.c)
target_link_libraries(read PRIVATE stc stc_warnings stc_sanitize)
if(NOT WIN32)
  target_compile_definitions(read PRIVATE _POSIX_C_SOURCE=200809L)
endif()

if(STC_TESTS)
  add_test(NAME yield COMMAND yield)
  add_test(NAME cleanup COMMAND cleanup)
  add_test(NAME sleep COMMAND sleep)
  add_test(NAME watch COMMAND watch)
  add_test(NAME read COMMAND read)
  add_test(NAME stop COMMAND stop)
  add_test(NAME join COMMAND join)
  add_test(NAME queue COMMAND queue)
  add_test(NAME pull COMMAND pull)
  add_test(NAME profile COMMAND profile)
  add_test(NAME timer COMMAND timer)
  add_test(NAME deadline COMMAND deadline)
endif()
