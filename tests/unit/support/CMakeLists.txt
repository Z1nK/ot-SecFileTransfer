# Helpers shared by several unit test executables.
add_library(test_support STATIC test_pki.cpp)
target_include_directories(test_support PUBLIC ${CMAKE_CURRENT_LIST_DIR})
target_link_libraries(test_support PUBLIC OpenSSL::Crypto)
if (NOT MSVC)
  target_compile_options(test_support PRIVATE -Wall -Wextra -pedantic -Werror)
endif()
