add_executable (migration-error-test migration-error-test.cpp)
target_link_libraries (migration-error-test remi)
# the test sends the server's RPCs directly, hence the private headers
target_include_directories (migration-error-test PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test (NAME migration-error-test COMMAND migration-error-test)
