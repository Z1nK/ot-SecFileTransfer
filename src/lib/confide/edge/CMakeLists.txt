set(LOCAL_LIB_NAME edge)

# confide-edge (edge_arch.md): relay of the /internal API between network
# zones. Must not depend on transaction, storage, retention, api, auth or
# ldapclient (§11.1): the confide-edge target checks this.
add_library(${LOCAL_LIB_NAME} STATIC
  audit.cpp
  config.cpp
  management.cpp
  pool.cpp
  relay.cpp
  router.cpp
  stats.cpp
)

add_library(${PROJECT_NAMESPACE}::edge-static ALIAS ${LOCAL_LIB_NAME})

set_property(TARGET ${LOCAL_LIB_NAME} PROPERTY POSITION_INDEPENDENT_CODE ON)

target_include_directories(${LOCAL_LIB_NAME} PUBLIC
  $<INSTALL_INTERFACE:include>
  $<BUILD_INTERFACE:${CMAKE_CURRENT_LIST_DIR}/..>
  )

target_link_libraries(${LOCAL_LIB_NAME}
  PUBLIC
    ${PROJECT_NAMESPACE}::common-static
    ${PROJECT_NAMESPACE}::logging-static
    ${PROJECT_NAMESPACE}::net-static
    Boost::headers
    OpenSSL::SSL
    Threads::Threads
  PRIVATE
    # toml_util only: config's server parser comes along but is never called.
    ${PROJECT_NAMESPACE}::config-static
    Boost::json
)

if (MSVC)
  target_compile_options(${LOCAL_LIB_NAME} PRIVATE /W4)
else()
  target_compile_options(${LOCAL_LIB_NAME} PRIVATE -Wall -Wextra -pedantic -Werror)
endif()
