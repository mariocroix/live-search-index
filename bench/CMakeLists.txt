# The benchmark program. Build it with the release preset for real numbers.
add_executable(lsi_bench lsi_bench.cpp)
# Reuses the test workloads (tests/support/workloads.hpp) for the correctness suite.
target_include_directories(lsi_bench PRIVATE ${PROJECT_SOURCE_DIR}/tests)
target_link_libraries(lsi_bench PRIVATE lsi)
