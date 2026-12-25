# test — the complete suite (REQ §12): unit, contract, integration,
# fault-injection, secret-leak. Coverage gate enforced in CI (Jenkinsfile).
find_package(GTest REQUIRED)
include(GoogleTest)

if(TARGET GTest::gtest AND TARGET GTest::gtest_main)
  link_libraries(GTest::gtest GTest::gtest_main)
else()
  link_libraries(gtest gtest_main pthread)
endif()

# ---- lib/common ----
add_executable(unit_common unit/test_common.cpp)
target_link_libraries(unit_common PRIVATE instr_common)
gtest_discover_tests(unit_common)

add_executable(unit_json_schema unit/test_json_schema.cpp)
target_link_libraries(unit_json_schema PRIVATE instr_common)
gtest_discover_tests(unit_json_schema)

add_executable(unit_command_table unit/test_command_table.cpp)
target_link_libraries(unit_command_table PRIVATE instr_common)
gtest_discover_tests(unit_command_table)

add_executable(unit_filesystem unit/test_filesystem.cpp)
target_link_libraries(unit_filesystem PRIVATE instr_common instr_ctrl)
gtest_discover_tests(unit_filesystem)

add_executable(unit_default_configs unit/test_default_configs.cpp)
target_link_libraries(unit_default_configs PRIVATE instr_common)
target_compile_definitions(unit_default_configs PRIVATE REPO_ROOT="${CMAKE_SOURCE_DIR}")
gtest_discover_tests(unit_default_configs)

add_executable(unit_system_files unit/test_system_files.cpp)
target_link_libraries(unit_system_files PRIVATE instr_istate_lib)
target_compile_definitions(unit_system_files PRIVATE REPO_ROOT="${CMAKE_SOURCE_DIR}")
gtest_discover_tests(unit_system_files)

add_executable(unit_platform unit/test_platform.cpp)
target_link_libraries(unit_platform PRIVATE instr_platform)
target_compile_definitions(unit_platform PRIVATE REPO_ROOT="${CMAKE_SOURCE_DIR}")
gtest_discover_tests(unit_platform)

add_executable(unit_catalog unit/test_catalog_codegen.cpp)
target_link_libraries(unit_catalog PRIVATE instr_alarm_codegen)
gtest_discover_tests(unit_catalog)

# ---- per-daemon domain tests ----
foreach(d monitord networkd hardware faults alarms logmanager telemetry ota backup)
  add_executable(unit_${d} ../daemons/${d}/test/test_domain.cpp)
  target_link_libraries(unit_${d} PRIVATE instr_${d}_lib)
  # Fixtures (test/fixtures) are real artefacts — a genuine kernel log, a
  # manufacturing identity — so parsers are tested against what devices
  # actually produce.
  target_compile_definitions(unit_${d} PRIVATE REPO_ROOT="${CMAKE_SOURCE_DIR}")
  gtest_discover_tests(unit_${d})
endforeach()

# ---- the settings document of networkd: validation and golden files ----
add_executable(unit_network_settings ../daemons/networkd/test/test_settings.cpp)
target_link_libraries(unit_network_settings PRIVATE instr_networkd_settings)
target_compile_definitions(unit_network_settings PRIVATE REPO_ROOT="${CMAKE_SOURCE_DIR}")
gtest_discover_tests(unit_network_settings)

add_executable(unit_network_applier ../daemons/networkd/test/test_applier.cpp)
target_link_libraries(unit_network_applier PRIVATE instr_networkd_lib)
target_compile_definitions(unit_network_applier PRIVATE REPO_ROOT="${CMAKE_SOURCE_DIR}")
gtest_discover_tests(unit_network_applier)

# ---- istate domain tests ----
# istate follows the same src/ include/ test/ shape as every other daemon
# (§2), so its tests live with it rather than in a directory of their own.
foreach(t pst config_backup defaults_merge log_tail provisioning orchestrator northbound change_guard config http_transfer hq_commands hq_config hq_link hq_outbox hq_spool)
  add_executable(unit_istate_${t} ../daemons/istate/test/test_${t}.cpp)
  target_link_libraries(unit_istate_${t} PRIVATE instr_istate_lib)
  target_compile_definitions(unit_istate_${t} PRIVATE REPO_ROOT="${CMAKE_SOURCE_DIR}")
  target_include_directories(unit_istate_${t} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  gtest_discover_tests(unit_istate_${t})
endforeach()

# ---- contract tests (§12): breaking .proto change fails CI ----
add_executable(contract_protos contract/contract_tests.cpp)
add_dependencies(contract_protos protos_golden)
target_link_libraries(contract_protos PRIVATE instr_common instr_istate_lib instr_protos)
gtest_discover_tests(contract_protos)
add_test(NAME contract_agent_proto COMMAND "${CMAKE_SOURCE_DIR}/tools/ci/check_agent_proto.sh")
add_test(NAME contract_ota_agent_proto COMMAND "${CMAKE_SOURCE_DIR}/tools/ci/check_ota_agent_proto.sh")

# ---- integration harness: hub + nine spokes + simulated platform on a
# build host with no hardware (§12) ----
add_executable(integration_harness integration/harness.cpp)
target_link_libraries(integration_harness PRIVATE
  instr_istate_lib instr_monitord_lib instr_networkd_lib instr_hardware_lib
  instr_faults_lib instr_alarms_lib instr_logmanager_lib instr_telemetry_lib
  instr_ota_lib instr_backup_lib)
gtest_discover_tests(integration_harness)

# ---- the real topology: hub + spokes over gRPC/UDS on the simulated
# platform (§12: "the full topology must be testable on a laptop") ----
add_executable(integration_topology integration/topology.cpp)
target_link_libraries(integration_topology PRIVATE
  instr_istate_lib instr_monitord_lib instr_networkd_lib instr_hardware_lib
  instr_faults_lib instr_alarms_lib instr_logmanager_lib instr_telemetry_lib
  instr_ota_lib instr_backup_lib)
gtest_discover_tests(integration_topology)

# ---- OS updates end to end; $ZION_OTA_AGENT adds the real agent binary ----
add_executable(integration_update integration/update.cpp)
target_link_libraries(integration_update PRIVATE instr_istate_lib instr_ota_lib)
target_compile_definitions(integration_update PRIVATE REPO_ROOT="${CMAKE_SOURCE_DIR}")
gtest_discover_tests(integration_update)

add_executable(integration_slow_disk integration/slow_disk.cpp)
target_link_libraries(integration_slow_disk PRIVATE instr_istate_lib instr_ota_lib)
target_compile_definitions(integration_slow_disk PRIVATE REPO_ROOT="${CMAKE_SOURCE_DIR}")
gtest_discover_tests(integration_slow_disk)

add_executable(integration_power_logs integration/power_logs.cpp)
target_link_libraries(integration_power_logs PRIVATE instr_istate_lib instr_ota_lib)
target_compile_definitions(integration_power_logs PRIVATE REPO_ROOT="${CMAKE_SOURCE_DIR}")
gtest_discover_tests(integration_power_logs)

add_executable(integration_threads integration/threads.cpp)
target_link_libraries(integration_threads PRIVATE instr_istate_lib)
gtest_discover_tests(integration_threads)

add_executable(integration_spoke_threads integration/spoke_threads.cpp)
target_link_libraries(integration_spoke_threads PRIVATE
  instr_monitord_lib instr_networkd_lib instr_hardware_lib instr_faults_lib
  instr_alarms_lib instr_logmanager_lib instr_telemetry_lib instr_ota_lib)
target_compile_definitions(integration_spoke_threads PRIVATE REPO_ROOT="${CMAKE_SOURCE_DIR}")
gtest_discover_tests(integration_spoke_threads)

add_executable(integration_backup integration/backup.cpp)
target_link_libraries(integration_backup PRIVATE instr_istate_lib instr_backup_lib)
target_compile_definitions(integration_backup PRIVATE REPO_ROOT="${CMAKE_SOURCE_DIR}")
gtest_discover_tests(integration_backup)

# ---- colocated applications (R5, §7.6, §7.8, §6.2): the app-facing surface
# driven over a real socket against a live hub with alarms + telemetry ----
add_executable(integration_application integration/application.cpp)
target_link_libraries(integration_application PRIVATE
  instr_istate_lib instr_alarms_lib instr_telemetry_lib)
target_compile_definitions(integration_application PRIVATE REPO_ROOT="${CMAKE_SOURCE_DIR}")
gtest_discover_tests(integration_application)

# ---- istate ↔ HQ session (§3.4, §11): reconnect pacing against an absent,
# a flapping and a healthy HQ ----
add_executable(integration_hq_session integration/hq_session.cpp)
target_link_libraries(integration_hq_session PRIVATE instr_istate_lib instr_backup_lib instr_faults_lib instr_telemetry_lib)
target_include_directories(integration_hq_session PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(integration_hq_session PRIVATE REPO_ROOT="${CMAKE_SOURCE_DIR}")
gtest_discover_tests(integration_hq_session)

# ---- fault injection (§12): storage errors, link loss, hangs, corrupt
# /pst, full disk, clock jumps, proto mismatch ----
add_executable(fault_injection fault-injection/fault_tests.cpp)
target_link_libraries(fault_injection PRIVATE
  instr_istate_lib instr_monitord_lib instr_telemetry_lib instr_networkd_lib)
gtest_discover_tests(fault_injection)

# ---- secret-leak test (§12): credentials never in logs, backups, telemetry ----
add_executable(secret_leak_test secret-leak/secret_leak_test.cpp)
target_link_libraries(secret_leak_test PRIVATE instr_common instr_istate_lib instr_backup_lib instr_logmanager_lib instr_telemetry_lib)
gtest_discover_tests(secret_leak_test)

# ---- ctrl surface: every daemon's operations reachable from its tool ----
add_executable(unit_ctrl_surface unit/test_ctrl_surface.cpp)
target_link_libraries(unit_ctrl_surface PRIVATE
  instr_istate_lib instr_monitord_lib instr_networkd_lib instr_hardware_lib
  instr_faults_lib instr_alarms_lib instr_logmanager_lib instr_telemetry_lib
  instr_ota_lib instr_backup_lib instr_ctrl)
gtest_discover_tests(unit_ctrl_surface)

# ---- the ten daemon binaries as processes ----
add_executable(integration_daemons integration/daemons.cpp)
target_link_libraries(integration_daemons PRIVATE instr_ctrl instr_common)
target_compile_definitions(integration_daemons PRIVATE REPO_ROOT="${CMAKE_SOURCE_DIR}" DAEMON_DIR="${CMAKE_BINARY_DIR}/daemons")
add_dependencies(integration_daemons istate networkd monitord hardware faults alarms logmanager telemetry ota backup)
gtest_discover_tests(integration_daemons PROPERTIES TIMEOUT 300)

# ---- load generator for test/device/run.sh ----
add_executable(telemetry_load device/telemetry_load.cpp)
target_link_libraries(telemetry_load PRIVATE instr_ctrl instr_common)

# ---- polkit rules, run in duktape (the engine polkit uses) ----
find_library(DUKTAPE_LIB duktape REQUIRED)
add_executable(polkit_rules polkit/polkit_rules_test.cpp)
target_link_libraries(polkit_rules PRIVATE ${DUKTAPE_LIB})
target_compile_definitions(polkit_rules PRIVATE REPO_ROOT="${CMAKE_SOURCE_DIR}")
gtest_discover_tests(polkit_rules)

# ---- coverage gate inputs (Jenkins parses ctest; coverage via gcovr) ----
# The gate is a hard requirement (§12), so a missing gcovr must fail the
# build rather than quietly removing the target and letting CI "pass" a
# stage that never ran.
find_program(GCOVR_BIN gcovr)
if(NOT GCOVR_BIN AND COVERAGE)
  message(FATAL_ERROR
    "COVERAGE=ON but gcovr was not found. The coverage gate cannot run, and "
    "silently skipping it would let CI report success for a stage that did "
    "not execute. Install gcovr or configure without COVERAGE.")
endif()
if(GCOVR_BIN)
  add_custom_target(coverage
    COMMAND ${GCOVR_BIN} --root ${CMAKE_SOURCE_DIR}
            --filter '.*\\.cpp$$' --xml -o ${CMAKE_BINARY_DIR}/coverage.xml
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    COMMENT "Coverage report (gate enforced in Jenkins)")
endif()

# ---- golden descriptor for the contract tests ----
set(PROTO_DESC "${CMAKE_BINARY_DIR}/contract/protos.pb")
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/contract")
add_custom_command(
  OUTPUT "${PROTO_DESC}"
  COMMAND protobuf::protoc ARGS "-I${CMAKE_SOURCE_DIR}/proto"
          "--descriptor_set_out=${PROTO_DESC}" ${PROTO_FILES_ALL}
  DEPENDS ${PROTO_FILES_ALL}
  COMMENT "Contract: building proto descriptor set")
add_custom_target(protos_golden DEPENDS "${PROTO_DESC}")
target_compile_definitions(contract_protos PRIVATE PROTO_DESC_FILE="${PROTO_DESC}"
                          GOLDEN_FILE="${CMAKE_SOURCE_DIR}/test/contract/protos.golden.sha256")

# ---- used by test/hq/run.sh (make test-hq) ----
add_executable(fake_ota_agent hq/fake_ota_agent.cpp)
target_link_libraries(fake_ota_agent PRIVATE instr_ota_lib)
target_include_directories(fake_ota_agent PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
