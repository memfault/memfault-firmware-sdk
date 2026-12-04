//! @file
//!
//! Copyright (c) Memfault, Inc.
//! See LICENSE for details
//!
//! Collects the LTE operator PLMN (MCC+MNC) as a string metric, queried via
//! AT%XMONITOR using nrf_modem_at_scanf.

#include "memfault/ports/ncs/version.h"

#if !MEMFAULT_NCS_VERSION_GT(1, 9)
  #include <stddef.h>
  #include <stdint.h>
#endif

#include <modem/lte_lc.h>
#include <nrf_modem_at.h>

// clang-format off
#include MEMFAULT_ZEPHYR_INCLUDE(init.h)
#include MEMFAULT_ZEPHYR_INCLUDE(kernel.h)
// clang-format on

#include "memfault/core/debug_log.h"
#include "memfault/metrics/metrics.h"

// The modem may not service AT commands immediately when the registration event
// fires, so defer the query to the system workqueue.
#define PLMN_READ_DELAY_MS 500

static void prv_plmn_work_handler(struct k_work *work) {
  ARG_UNUSED(work);

  // AT%XMONITOR: <reg_stat>,"<full_name>","<short_name>","<plmn>",...
  // Used instead of AT+COPS? (modem_info), which only returns the numeric
  // PLMN if the COPS format was set to numeric.
  //
  // MCC (3) + MNC (2-3) + null terminator
  char plmn[7];
  int ret = nrf_modem_at_scanf("AT%XMONITOR", "%%XMONITOR: %*u,%*[^,],%*[^,],\"%6[^\"]\"", plmn);
  if (ret != 1) {
    MEMFAULT_LOG_DEBUG("PLMN not available, ret=%d", ret);
    return;
  }

  MEMFAULT_METRIC_SET_STRING(cell_operator_plmn, plmn);
}

static K_WORK_DELAYABLE_DEFINE(s_plmn_work, prv_plmn_work_handler);

static void prv_lte_handler(const struct lte_lc_evt *const evt) {
  if (evt->type != LTE_LC_EVT_NW_REG_STATUS) {
    return;
  }

  switch (evt->nw_reg_status) {
    case LTE_LC_NW_REG_REGISTERED_HOME:
    case LTE_LC_NW_REG_REGISTERED_ROAMING:
      k_work_reschedule(&s_plmn_work, K_MSEC(PLMN_READ_DELAY_MS));
      break;
    default:
      break;
  }
}

// Zephyr < 3.4 passes a single arg, which is unused. Use K&R declaration
// form for forwards/backwards compatibility.
static int prv_lte_operator_plmn_boot() {
  lte_lc_register_handler(prv_lte_handler);
  return 0;
}

SYS_INIT(prv_lte_operator_plmn_boot, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
