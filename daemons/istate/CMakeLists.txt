# istate daemon (REQ §7)
set(DAEMON_SRC
  src/change_guard.cpp
  src/config_backup.cpp
  src/config_service.cpp
  src/core.cpp
  src/device_ops.cpp
  src/hq_client.cpp
  src/hq_commands.cpp
  src/hq_config.cpp
  src/hq_link.cpp
  src/hq_outbox.cpp
  src/hq_spool.cpp
  src/http_transfer.cpp
  src/hub_server.cpp
  src/hubs.cpp
  src/log_tail.cpp
  src/northbound.cpp
  src/orchestrator.cpp
  src/package_source.cpp
  src/provisioning.cpp
  src/pst.cpp
  src/table.cpp
  src/update_flow.cpp
  src/update_service.cpp)
add_library(instr_istate_lib STATIC ${DAEMON_SRC})
# A device clock before the build date is known to be wrong. TIMESTAMP honours
# SOURCE_DATE_EPOCH, and a whole day keeps rebuilds of the same day identical.
string(TIMESTAMP INSTR_BUILD_EPOCH "%s" UTC)
math(EXPR INSTR_BUILD_EPOCH "${INSTR_BUILD_EPOCH} / 86400 * 86400")
set_source_files_properties(src/hq_link.cpp PROPERTIES COMPILE_DEFINITIONS "INSTR_BUILD_EPOCH=${INSTR_BUILD_EPOCH}")
target_include_directories(instr_istate_lib PUBLIC include)
# instr_alarm_ids carries the generated alarm-id header (§8): istate declares
# its own alarms by id, from the same catalog every other component uses.
target_link_libraries(instr_istate_lib PUBLIC instr_networkd_settings instr_common instr_platform instr_transport instr_protos instr_ctrl instr_alarm_ids)
add_dependencies(instr_istate_lib alarm_gen_header)
# The HQ link (§7.1): libcurl for artifact and backup transfers, libssl to tell
# apart why a TLS connection was refused.
find_package(CURL REQUIRED)
find_package(OpenSSL REQUIRED)
target_link_libraries(instr_istate_lib PUBLIC CURL::libcurl OpenSSL::SSL OpenSSL::Crypto)

add_executable(istate src/main.cpp)
target_link_libraries(istate PRIVATE instr_istate_lib instr_protos)
