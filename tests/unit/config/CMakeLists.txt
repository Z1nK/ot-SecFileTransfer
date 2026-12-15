confide_add_unit_tests(config_tests
  SOURCES
    config_test.cpp
    relay_config_test.cpp
    toml_util_test.cpp
  LIBS
    ${PROJECT_NAMESPACE}::config-static
)
