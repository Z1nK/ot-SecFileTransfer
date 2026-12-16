# The relay tests run a real siteB on the server's HttpServer: tests may link
# api, only the confide-edge binary must not.
confide_add_unit_tests(edge_tests
  SOURCES
    audit_test.cpp
    config_test.cpp
    pool_test.cpp
    relay_test.cpp
    router_test.cpp
  LIBS
    ${PROJECT_NAMESPACE}::edge-static
    ${PROJECT_NAMESPACE}::api-static
    test_support
)

# The shipped example config must load as it is.
target_compile_definitions(edge_tests PRIVATE
  CONFIDE_EDGE_EXAMPLE_CONFIG="${PROJECT_SOURCE_DIR}/config/edge.example.toml")
