CPMAddPackage(
        NAME googletest
        GITHUB_REPOSITORY google/googletest
        GIT_TAG v1.15.2
        OPTIONS "INSTALL_GTEST OFF" "BUILD_GMOCK OFF")

include(GoogleTest)

# One test executable per area of the project; more are added part by part.
add_executable(smoke_test smoke_test.cpp)
target_link_libraries(smoke_test PRIVATE lsi GTest::gtest_main)
gtest_discover_tests(smoke_test)
