set(SOURCES TestStreamAbort.cpp)

core_add_test_library(abort_test)

if(TARGET abort_test)
  target_link_libraries(abort_test PRIVATE spdlog::spdlog)
endif()
