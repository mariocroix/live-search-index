CPMAddPackage(
        NAME googletest
        GITHUB_REPOSITORY google/googletest
        GIT_TAG v1.18.0
        OPTIONS "INSTALL_GTEST OFF" "BUILD_GMOCK OFF")

include(GoogleTest)

# One test executable per area of the project; more are added part by part.
# Every test gets a time limit, so a deadlock fails the run instead of
# hanging it.
foreach(test_name
        smoke_test
        tokenizer_test
        segment_test
        scoring_test
        snapshot_test
        cow_index_test
        checker_test
        implementations_test
        merger_test)
    add_executable(${test_name} ${test_name}.cpp)
    target_link_libraries(${test_name} PRIVATE lsi lsi_test_support GTest::gtest_main)
    gtest_discover_tests(${test_name} PROPERTIES TIMEOUT 60)
endforeach()
