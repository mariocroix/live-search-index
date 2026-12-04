# The benchmark program. Build it with the release preset for real numbers.
add_executable(lsi_bench lsi_bench.cpp)
# The correctness suite reuses the test workloads (lsi_test_support).
target_link_libraries(lsi_bench PRIVATE lsi lsi_test_support)
