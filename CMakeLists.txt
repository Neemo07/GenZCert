cmake_minimum_required(VERSION 3.25)

project(GenZCert VERSION 1.2.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(WIN32)
  set(SRO_BUILD_SERVER_DEFAULT ON)
else()
  set(SRO_BUILD_SERVER_DEFAULT OFF)
endif()

option(SRO_BUILD_SERVER "Build the certification server executable" ${SRO_BUILD_SERVER_DEFAULT})
option(SRO_BUILD_TESTS "Build the test suite" ON)
option(SRO_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)

# The cluster dashboard is Direct2D/DirectWrite and the server ships with it as one
# binary (PRD D-17), so the server target is MSVC + Windows only. The portable core
# and the MinGW preset build with `SRO_BUILD_SERVER=OFF` and stay GUI-free.
if(SRO_BUILD_SERVER AND NOT MSVC)
  message(FATAL_ERROR
    "GenZCert.exe is a Win32 GUI application and needs MSVC. Configure with "
    "-DSRO_BUILD_SERVER=OFF for a portable-core build.")
endif()

if(SRO_BUILD_SERVER AND NOT WIN32)
  message(FATAL_ERROR
    "SRO_BUILD_SERVER needs Windows (Winsock2, ODBC, Direct2D). Configure with "
    "-DSRO_BUILD_SERVER=OFF for a portable-core build.")
endif()

include(cmake/warnings.cmake)

# Keep the runnable folder clean. Under the Visual Studio generator every static
# library and every symbol file otherwise lands beside the executables, so the
# folder holding GenZCert.exe held four .lib and nine .pdb files as well. They are
# build intermediates: nothing at run time reads them, and the linker finds them
# through the target graph. They go to obj/<config> instead, which leaves the
# executable folder to the two binaries and the runtime Config/ tree (D-38).
if(MSVC)
  set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/obj/$<CONFIG>)
  set(CMAKE_PDB_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/obj/$<CONFIG>)
  set(CMAKE_COMPILE_PDB_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/obj/$<CONFIG>)
endif()

# Portable core: packet/security/model/config/logging code plus the crypt, JSON and
# HTTP helpers. Nothing here may include Winsock or ODBC headers.
add_library(replace_common STATIC
  src/common/billing/http_request.cpp
  src/common/billing/md5.cpp
  src/common/billing/silk_data.cpp
  src/common/certification_manager.cpp
  src/common/config/certification_config.cpp
  src/common/config/certification_config_writer.cpp
  src/common/config/json.cpp
  src/common/crypto/blowfish.cpp
  src/common/db/connection_string.cpp
  src/common/log.cpp
  src/common/redact.cpp
  src/common/secret.cpp
  src/common/models/certification.cpp
  src/common/net/packet.cpp
  src/common/net/security_manager.cpp
  src/common/net/transfer_buffer.cpp
  src/common/rng.cpp
  src/common/util/hex.cpp
  src/certification/server_interface.cpp
)
target_include_directories(replace_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(replace_common PUBLIC cxx_std_20)
target_link_libraries(replace_common PUBLIC replace_warnings)
if(WIN32)
  # BCryptGenRandom for the OS CSPRNG (PRD D-8), crypt32 for DPAPI configuration
  # secrets (PRD D-24).
  target_link_libraries(replace_common PUBLIC bcrypt crypt32)
endif()

# SQL Server access (ODBC). Windows-only: the portable core above never includes
# a sql*.h header (PRD FR-3, "Portability").
if(WIN32)
  add_library(replace_db STATIC
    src/common/db/certification_loader.cpp
    src/common/db/odbc.cpp
  )
  target_include_directories(replace_db PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(replace_db PUBLIC replace_common odbc32)
endif()

# TCP transport. Windows-only for the same reason: Winsock2 stays out of the
# portable core. `async_context.cpp` is here rather than in the core so the
# GUID/send plumbing lives next to the socket layer it feeds.
if(WIN32)
  add_library(replace_net STATIC
    src/common/net/async_context.cpp
    src/common/net/async_server.cpp
  )
  target_include_directories(replace_net PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(replace_net PUBLIC replace_common ws2_32)
endif()

# The certification server itself: transport + protocol handlers + lifecycle.
# Windows-only, because it links the socket and ODBC layers.
if(WIN32)
  add_library(replace_billing STATIC
    src/common/billing/billing_manager.cpp
    src/common/billing/http_server.cpp
  )
  target_include_directories(replace_billing PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(replace_billing PUBLIC replace_db replace_common ws2_32)

  add_library(replace_certification STATIC
    src/certification/server.cpp
  )
  target_link_libraries(replace_certification PUBLIC replace_net replace_db replace_common)

  if(SRO_BUILD_SERVER)
    # One binary: the certification server and its Direct2D cluster dashboard.
    # The windowed subsystem means the process owns one window and no console;
    # the server's own log is mirrored into the dashboard's log panel and the
    # file sink (PRD D-17, FR-10).
    add_executable(GenZCert WIN32
      src/certification/main.cpp
      src/gui/cluster_layout.cpp
      src/gui/cluster_source.cpp
      src/gui/dashboard.cpp
    )
    target_link_libraries(GenZCert PRIVATE
      replace_certification replace_billing replace_db replace_common
      comdlg32 d2d1 dwrite dwmapi
    )
    target_compile_definitions(GenZCert PRIVATE UNICODE _UNICODE)

    # The server reads Config/Certification.json from its working directory, so a
    # fresh build tree gets a usable sample without a manual copy step. An
    # edited copy in the output tree is never overwritten.
    add_custom_command(TARGET GenZCert POST_BUILD
      COMMAND ${CMAKE_COMMAND}
        -DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/config/Certification.json
        -DDESTINATION=$<TARGET_FILE_DIR:GenZCert>/Config/Certification.json
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/copy_default_config.cmake
      COMMENT "Ensuring Config/Certification.json next to GenZCert"
      VERBATIM)

    # A windowed companion for editing Config/Certification.json and browsing the
    # certification database. It shares the portable model and the ODBC layer, so
    # what it writes is exactly what the server reads (PRD D-19), and its
    # Direct2D/DirectWrite chrome matches the dashboard (PRD D-23).
    add_executable(GenZCertConfigEditor WIN32
      src/editor/main.cpp
      src/editor/editor_db_edit.cpp
      src/editor/editor_model.cpp
      src/editor/editor_window.cpp
    )
    target_link_libraries(GenZCertConfigEditor PRIVATE
      replace_db replace_common d2d1 dwrite dwmapi
    )
    target_compile_definitions(GenZCertConfigEditor PRIVATE UNICODE _UNICODE)

    # `dist/` is the folder to copy to a machine: both binaries and the sample
    # Config/Certification.json, nothing else (D-38). It is a separate target
    # rather than part of the default build, so `cmake --build` stays a build, and
    # it can be refreshed on its own:
    #   cmake --build --preset msvc-release --target dist
    add_custom_target(dist
      COMMAND ${CMAKE_COMMAND}
        -DBIN_DIR=$<TARGET_FILE_DIR:GenZCert>
        -DCONFIG_SOURCE=${CMAKE_CURRENT_SOURCE_DIR}/config/Certification.json
        -DDIST=${CMAKE_BINARY_DIR}/dist
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/stage_dist.cmake
      DEPENDS GenZCert GenZCertConfigEditor
      COMMENT "Staging dist/ (apps and Config only)"
      VERBATIM)
  endif()
endif()

if(SRO_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
