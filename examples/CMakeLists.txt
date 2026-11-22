add_executable(yield yield.c)
target_link_libraries(yield PRIVATE stc stc_warnings stc_sanitize)

add_executable(cleanup cleanup.c)
target_link_libraries(cleanup PRIVATE stc stc_warnings stc_sanitize)

add_executable(sleep sleep.c)
target_link_libraries(sleep PRIVATE stc stc_warnings stc_sanitize)

if(STC_TESTS)
  add_test(NAME yield COMMAND yield)
  add_test(NAME cleanup COMMAND cleanup)
  add_test(NAME sleep COMMAND sleep)
endif()
