set(LOCAL_EXE_NAME confide-edge)

add_executable(${LOCAL_EXE_NAME})

target_sources(${LOCAL_EXE_NAME} PRIVATE main.cpp)

target_link_libraries(${LOCAL_EXE_NAME} PRIVATE
  ${PROJECT_NAMESPACE}::edge-static
  ${PROJECT_NAMESPACE}::version
)

if (MSVC)
  target_compile_options(${LOCAL_EXE_NAME} PRIVATE /W4)
else()
  target_compile_options(${LOCAL_EXE_NAME} PRIVATE -Wall -Wextra -pedantic -Werror)
endif()

# Link guard (edge_arch.md §11.1): the edge holds no transactions, no files,
# no users. Code that does must not end up in the binary, even by an
# innocent-looking link added later. Walks every link dependency,
# transitively, and stops at configure time if a forbidden one is reached.
function(confide_forbid_links target)
  set(forbidden ${ARGN})
  set(queue ${target})
  set(seen "")
  while(queue)
    list(POP_FRONT queue current)
    if(current IN_LIST seen)
      continue()
    endif()
    list(APPEND seen ${current})

    get_target_property(links ${current} LINK_LIBRARIES)
    get_target_property(iface ${current} INTERFACE_LINK_LIBRARIES)
    foreach(dep IN LISTS links iface)
      # $<LINK_ONLY:x> is how a static library's PRIVATE deps reach users.
      string(REGEX REPLACE "^\\$<LINK_ONLY:(.*)>$" "\\1" dep "${dep}")
      if(dep MATCHES "^\\$<" OR NOT TARGET ${dep})
        continue()  # other generator expressions, plain library files
      endif()
      get_target_property(aliased ${dep} ALIASED_TARGET)
      if(aliased)
        set(dep ${aliased})
      endif()
      if(dep IN_LIST forbidden)
        message(FATAL_ERROR
          "${target} must not link '${dep}' (reached through '${current}'): the edge "
          "relays the server-to-server API only and keeps no state (edge_arch.md §11.1)")
      endif()
      list(APPEND queue ${dep})
    endforeach()
  endwhile()
endfunction()

confide_forbid_links(${LOCAL_EXE_NAME}
  transaction storage retention api auth ldapclient forwarder)


# Installation

install(TARGETS ${LOCAL_EXE_NAME} RUNTIME DESTINATION bin COMPONENT edge)
