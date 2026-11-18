# Stages the runnable output of a build: the two binaries and the sample
# configuration, and nothing else.
#
# Invoked by the `dist` target and by the GenZCertConfigEditor post-build step, so
# a plain `cmake --build` leaves a folder an operator can copy as-is. DIST is
# removed first, so a file that was staged by an older build can never survive.
#
#   -DBIN_DIR=<folder holding the built binaries>
#   -DCONFIG_SOURCE=<the source config/Certification.json>
#   -DDIST=<folder to create>

foreach (required BIN_DIR CONFIG_SOURCE DIST)
  if (NOT DEFINED ${required} OR "${${required}}" STREQUAL "")
    message(FATAL_ERROR "stage_dist.cmake requires -D${required}=<path>")
  endif ()
endforeach ()

file(REMOVE_RECURSE "${DIST}")
file(MAKE_DIRECTORY "${DIST}/Config")

foreach (app GenZCert.exe GenZCertConfigEditor.exe)
  if (NOT EXISTS "${BIN_DIR}/${app}")
    message(FATAL_ERROR "stage_dist.cmake: ${BIN_DIR}/${app} was not built")
  endif ()
  file(COPY "${BIN_DIR}/${app}" DESTINATION "${DIST}")
endforeach ()

# The sample document ships rather than the build tree's copy: the copy beside the
# binaries is the operator's working file and may hold DPAPI blobs (PRD D-24) or a
# `.bak-*` sibling from an editor save, neither of which belongs in a distributable.
file(COPY "${CONFIG_SOURCE}" DESTINATION "${DIST}/Config")

message(STATUS "staged ${DIST}")
