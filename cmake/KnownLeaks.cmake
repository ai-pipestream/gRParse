# In an AddressSanitizer build, links tests/support/known_leaks.cpp into
# every test that links grparse_core. Included after the last test is added.
if(BUILD_TESTING AND GRPARSE_SANITIZE MATCHES "address")
  add_library(grparse_known_leaks OBJECT tests/support/known_leaks.cpp)
  target_link_libraries(grparse_known_leaks PUBLIC onnxruntime grparse_curl
    PRIVATE grparse_flags)
  get_property(targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
  foreach(target_name IN LISTS targets)
    if(NOT target_name MATCHES "-test$")
      continue()
    endif()
    get_target_property(linked ${target_name} LINK_LIBRARIES)
    if("grparse_core" IN_LIST linked)
      target_link_libraries(${target_name} PRIVATE grparse_known_leaks)
    endif()
  endforeach()
endif()
