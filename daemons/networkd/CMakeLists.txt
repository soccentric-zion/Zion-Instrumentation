# networkd daemon (REQ §7)
# The settings document: also linked by istate, which checks a document before
# it stores it.
add_library(instr_networkd_settings STATIC src/settings.cpp)
target_include_directories(instr_networkd_settings PUBLIC include)
target_link_libraries(instr_networkd_settings PUBLIC instr_common)

set(DAEMON_SRC
  src/applier.cpp
  src/daemon.cpp
  src/domain.cpp)
add_library(instr_networkd_lib STATIC ${DAEMON_SRC})
target_include_directories(instr_networkd_lib PUBLIC include)
target_link_libraries(instr_networkd_lib PUBLIC instr_networkd_settings instr_common instr_platform instr_transport instr_protos instr_ctrl)

add_executable(networkd src/main.cpp)
target_link_libraries(networkd PRIVATE instr_networkd_lib instr_protos)
