# cmake -DNM=<nm> -DOBJECTS=<objects of one test> -P cmake/CheckTestCases.cmake
#
# Fails when a file of a test exports a function that no other file of the
# test uses: a case that is compiled and never run. It reads the objects, so a
# call that is commented out or compiled out is no call. It does not see inline
# functions and templates: they are weak symbols, a copy in each file that uses
# them. common.cpp holds what several files share and no case: a class there
# has members that no other file uses by name.
cmake_minimum_required(VERSION 3.20)

set(exported "")
set(used "")
foreach(object IN LISTS OBJECTS)
  # One "<name> <type> [<value> <size>]" for each external symbol.
  execute_process(COMMAND "${NM}" -P -g "${object}"
    OUTPUT_VARIABLE symbols COMMAND_ERROR_IS_FATAL ANY)
  string(REPLACE "\n" ";" symbols "${symbols}")
  set(functions "")
  foreach(symbol IN LISTS symbols)
    string(REPLACE " " ";" symbol "${symbol}")
    list(POP_FRONT symbol name type)
    if(type STREQUAL "T")
      list(APPEND functions "${name}")
    elseif(type STREQUAL "U")
      list(APPEND used "${name}")
    endif()
  endforeach()
  cmake_path(GET object STEM source)
  if(source STREQUAL "common")
    continue()
  endif()
  if(NOT functions)
    message(FATAL_ERROR "${NM} finds no function that ${object} exports")
  endif()
  list(APPEND exported ${functions})
endforeach()
if(NOT exported)
  message(FATAL_ERROR "no objects to check")
endif()
list(REMOVE_ITEM exported main ${used})
if(exported)
  list(JOIN exported "\n  " exported)
  message(FATAL_ERROR "no other file of the test uses these functions. A case "
    "has to be run, a helper of one file belongs in an anonymous namespace, "
    "and a class of several files in common.cpp:\n  ${exported}")
endif()
