# Ensures the sample configuration sits next to the executable.
#
# Invoked from the GenZCert POST_BUILD step. An existing file is left untouched:
# an operator edits the copy in the output tree, and a rebuild must not replace
# those credentials with the CHANGE_ME sample.
if(NOT EXISTS "${DESTINATION}")
  get_filename_component(destination_directory "${DESTINATION}" DIRECTORY)
  file(MAKE_DIRECTORY "${destination_directory}")
  file(COPY_FILE "${SOURCE}" "${DESTINATION}")
  message(STATUS "Installed default configuration: ${DESTINATION}")
endif()
