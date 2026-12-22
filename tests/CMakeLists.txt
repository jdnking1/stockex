include(Testing)

add_executable(test "book_test.cpp" "book_parts_test.cpp" "book_differential_test.cpp")

target_link_libraries(test PRIVATE libexchange)

AddTests(test)
