# One interface target for every compiler warning decision in the project.
add_library(replace_warnings INTERFACE)

target_compile_options(replace_warnings INTERFACE
  "$<$<CXX_COMPILER_ID:MSVC>:/W4>"
  "$<$<CXX_COMPILER_ID:MSVC>:/permissive->"
  "$<$<CXX_COMPILER_ID:MSVC>:/Zc:__cplusplus>"
  "$<$<CXX_COMPILER_ID:MSVC>:/utf-8>"
  "$<$<CXX_COMPILER_ID:MSVC>:/EHsc>"
  "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall>"
  "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wextra>"
  "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wpedantic>"
  "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wconversion>"
  "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wsign-conversion>"
  "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wshadow>"
  "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wold-style-cast>"
  "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wnon-virtual-dtor>"
  "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Woverloaded-virtual>"
  "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wnull-dereference>"
  "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wdouble-promotion>"
  "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wformat=2>"
  "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wimplicit-fallthrough>"
)

if(SRO_WARNINGS_AS_ERRORS)
  target_compile_options(replace_warnings INTERFACE
    "$<$<CXX_COMPILER_ID:MSVC>:/WX>"
    "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Werror>"
  )
endif()
