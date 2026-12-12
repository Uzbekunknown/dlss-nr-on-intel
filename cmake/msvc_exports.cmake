# msvc_exports.cmake - a module-definition file for one of the DLLs Python loads by name.
#
#   cmake -DSOURCE=<file.c> -DPREFIX=<xmx_|nr_> -DLIBRARY=<name> -DOUTPUT=<file.def> -P msvc_exports.cmake
#
# MSVC exports nothing from a DLL unless told. This lists every function SOURCE defines whose
# name starts with PREFIX and that is not static, so a function added later cannot go missing
# from the DLL, a failure Python reports only as "function 'xmx_...' not found". The names are
# the plain ones: nr_image.c goes through the C++ front end for /openmp, and the linker matches
# a plain name here to its C++-decorated symbol, where exporting the objects' own symbols would
# export the decorated ones. tools\build_win.bat generated the same list with PowerShell before
# CMakeLists.txt took the build over.
foreach(arg SOURCE PREFIX LIBRARY OUTPUT)
  if(NOT DEFINED ${arg})
    message(FATAL_ERROR "msvc_exports.cmake needs -D${arg}=...")
  endif()
endforeach()
file(READ "${SOURCE}" text)
# A definition: a line that starts with its type, or with the name itself, then the parameters,
# then the body's brace; a prototype ends with a semicolon instead.
string(REGEX MATCHALL
  "\n([A-Za-z_][^\n;{}()]*[ *])?${PREFIX}[A-Za-z0-9_]*[ \t]*\\([^;{}]*\\)[ \t\r\n]*{"
  definitions "\n${text}")
set(names)
foreach(definition IN LISTS definitions)
  if(definition MATCHES "^\n[ \t]*static[ \t]")
    continue()
  endif()
  string(REGEX MATCH "${PREFIX}[A-Za-z0-9_]*[ \t]*\\(" name "${definition}")
  string(REGEX REPLACE "[ \t]*\\($" "" name "${name}")
  list(APPEND names "${name}")
endforeach()
list(REMOVE_DUPLICATES names)
list(SORT names)
set(def "LIBRARY ${LIBRARY}\nEXPORTS\n")
foreach(name IN LISTS names)
  string(APPEND def "    ${name}\n")
endforeach()
file(WRITE "${OUTPUT}" "${def}")
