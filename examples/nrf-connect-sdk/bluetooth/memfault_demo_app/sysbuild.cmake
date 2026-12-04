# MCUboot builds for the secure target, so it can't pick up the NS board's
# overlay by name; apply the shared NS layout explicitly.
if(BOARD STREQUAL "nrf54l15dk" AND BOARD_QUALIFIERS STREQUAL "nrf54l15/cpuapp/ns")
  list(APPEND mcuboot_EXTRA_DTC_OVERLAY_FILE
    "${CMAKE_CURRENT_LIST_DIR}/sysbuild/mcuboot_nrf54l15dk_nrf54l15_cpuapp_ns.overlay")
  set(mcuboot_EXTRA_DTC_OVERLAY_FILE "${mcuboot_EXTRA_DTC_OVERLAY_FILE}" CACHE INTERNAL "")
endif()
