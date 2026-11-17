add_executable(GenZCert_tests
  test_main.cpp
  ../src/gui/cluster_layout.cpp
  ../src/gui/cluster_source.cpp
  ../src/editor/editor_db_edit.cpp
  ../src/editor/editor_model.cpp
  unit/test_billing.cpp
  unit/test_blowfish.cpp
  unit/test_certification_manager.cpp
  unit/test_cluster_layout.cpp
  unit/test_cluster_source.cpp
  unit/test_config.cpp
  unit/test_connection_string.cpp
  unit/test_editor_db_edit.cpp
  unit/test_editor_model.cpp
  unit/test_models.cpp
  unit/test_packet.cpp
  unit/test_security_manager.cpp
  unit/test_secret.cpp
  unit/test_server_interface.cpp
  unit/test_smoke.cpp
)
target_link_libraries(GenZCert_tests PRIVATE replace_common replace_warnings)
target_include_directories(GenZCert_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(GenZCert_tests PRIVATE
  REPLACE_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/golden"
)

# The ODBC-backed tests need the Windows-only database target (PRD FR-3).
if(WIN32)
  target_sources(GenZCert_tests PRIVATE unit/test_sql_integration.cpp)
  target_link_libraries(GenZCert_tests PRIVATE replace_db)
endif()

# Loopback transport tests speak real sockets, so they are Windows-only too.
if(WIN32)
  target_sources(GenZCert_tests PRIVATE unit/test_async_server.cpp unit/test_server.cpp
    unit/test_billing_server.cpp)
  target_link_libraries(GenZCert_tests PRIVATE replace_net replace_certification replace_billing)
endif()

add_test(NAME GenZCert_tests COMMAND GenZCert_tests)
set_tests_properties(GenZCert_tests PROPERTIES TIMEOUT 120)
