//! @file
//!
//! Copyright (c) Memfault, Inc.
//! See LICENSE for details

// clang-format off
#include "memfault/ports/zephyr/include_compatibility.h"

#include MEMFAULT_ZEPHYR_INCLUDE(kernel.h)
#include MEMFAULT_ZEPHYR_INCLUDE(bluetooth/bluetooth.h)
#include MEMFAULT_ZEPHYR_INCLUDE(bluetooth/conn.h)
#include MEMFAULT_ZEPHYR_INCLUDE(bluetooth/gatt.h)
#include MEMFAULT_ZEPHYR_INCLUDE(bluetooth/hci.h)
#include MEMFAULT_ZEPHYR_INCLUDE(sys/byteorder.h)

// clang-format on

#include <stdbool.h>
#include <stdio.h>

#include "memfault/core/debug_log.h"
#include "memfault/core/platform/core.h"
#include "memfault/metrics/ble_session.h"
#include "memfault/metrics/metrics.h"
#include "memfault/metrics/platform/timer.h"
#include "memfault/ports/zephyr/version.h"
#if defined(CONFIG_MEMFAULT_NRF_CONNECT_SDK)
  #include "memfault/ports/ncs/version.h"
#endif

// BLE connection interval unit (1.25 ms), per the Bluetooth Core spec
#define MEMFAULT_BT_CONN_INTERVAL_UNIT_US 1250U

static struct bt_conn *s_mflt_bt_current_conn = NULL;
static uint32_t s_mflt_bt_connection_interval_us = 0;
struct k_work_delayable s_mflt_bt_delayed_metrics_work;

#if defined(CONFIG_BT_MAX_CONN) && (CONFIG_BT_MAX_CONN > 1)
// Count of currently active connections, used to track total time any
// connection was up, regardless of which connection is being tracked for the
// rest of the Bluetooth metrics.
static uint8_t s_mflt_bt_active_connection_count = 0;
#endif  // defined(CONFIG_BT_MAX_CONN) && (CONFIG_BT_MAX_CONN > 1)

static void prv_record_gatt_mtu(struct bt_conn *conn) {
  uint16_t mtu = bt_gatt_get_mtu(conn);
  MEMFAULT_METRIC_SET_UNSIGNED(bt_gatt_mtu_size, mtu);
}

static void prv_count_connection_events(uint32_t interval_us, bool reset_time) {
  // to accumulate data correctly on:
  // - connection interval change
  // - connection up/down
  //
  // keep track of the last time the measurement was taken
  static uint64_t s_last_measurement_time_ms = 0;

  // if resetting tracked time, reset and return
  if (reset_time) {
    s_last_measurement_time_ms = memfault_platform_get_time_since_boot_ms();
    return;
  }

  if (interval_us) {
    // compute connection events accumulated
    const uint64_t current_time_ms = memfault_platform_get_time_since_boot_ms();
    // Note: this computation has some quantization error, but should be close
    // enough to draw conclusions safely
    const int32_t connection_events =
      (int32_t)((current_time_ms - s_last_measurement_time_ms) * 1000ull / (uint64_t)interval_us);
    MEMFAULT_METRIC_ADD(bt_connection_event_count, connection_events);
    s_last_measurement_time_ms = current_time_ms;
  }
}

#if defined(CONFIG_BT_CTLR_CONN_RSSI)
static void prv_record_connection_rssi(struct bt_conn *conn) {
  // Try to get RSSI using vendor-specific command
  // Note: This API may not be available on all platforms
  uint16_t hci_conn_handle;
  int err = bt_hci_get_conn_handle(s_mflt_bt_current_conn, &hci_conn_handle);
  if (err) {
    MEMFAULT_LOG_ERROR("Failed to get RSSI connection handle: %d", err);
    return;
  }

  struct bt_hci_cp_read_rssi *cp;

  #if MEMFAULT_ZEPHYR_VERSION_GT(4, 1)
  struct net_buf *buf = bt_hci_cmd_alloc(K_FOREVER);
  #else
  struct net_buf *buf = bt_hci_cmd_create(BT_HCI_OP_READ_RSSI, sizeof(*cp));
  #endif

  if (!buf) {
    return;
  }

  cp = net_buf_add(buf, sizeof(*cp));
  cp->handle = sys_cpu_to_le16(hci_conn_handle);

  struct net_buf *rsp = NULL;
  err = bt_hci_cmd_send_sync(BT_HCI_OP_READ_RSSI, buf, &rsp);
  if (err) {
    MEMFAULT_LOG_ERROR("Read RSSI err: %d\n", err);
  } else {
    struct bt_hci_rp_read_rssi *rp = (void *)rsp->data;
    int8_t rssi = rp->rssi;

    MEMFAULT_METRIC_SET_SIGNED(bt_connection_rssi, rssi);
  }

  net_buf_unref(rsp);
}
#else
static void prv_record_connection_rssi(struct bt_conn *conn) {
  // RSSI reading not available on this platform configuration
  (void)conn;
}
#endif  // defined(CONFIG_BT_CTLR_CONN_RSSI)

static void prv_delayed_metrics_work_handler(struct k_work *work) {
  (void)work;

  // if connection has gone down before this runs, just return
  if (!s_mflt_bt_current_conn) {
    return;
  }

  // Read RSSI now
  prv_record_connection_rssi(s_mflt_bt_current_conn);

#if defined(CONFIG_BT_REMOTE_INFO)
  char remote_info_str[32] = { 0 };
  struct bt_conn_remote_info remote_info;

  int err = bt_conn_get_remote_info(s_mflt_bt_current_conn, &remote_info);

  if (err) {
    MEMFAULT_LOG_ERROR("Failed to get remote info: %d", err);
  } else {
    snprintf(remote_info_str, sizeof(remote_info_str), "%02x:%04x.%04x", remote_info.version,
             remote_info.manufacturer, remote_info.subversion);
    MEMFAULT_METRIC_SET_STRING(bt_connection_remote_info, remote_info_str);
  }
#endif  // defined(CONFIG_BT_REMOTE_INFO)
}

//! Helper function to contain some ugly compile-time logic to handle a change
//! in the BT LE info structure in Zephyr > 4.3.0 (backported to NCS >= 3.2)
static void prv_set_connection_interval_us(const struct bt_conn_info *info) {
#if MEMFAULT_ZEPHYR_VERSION_GT(4, 3)
  s_mflt_bt_connection_interval_us = info->le.interval_us;
#elif defined(CONFIG_MEMFAULT_NRF_CONNECT_SDK)
  // nRF Connect SDK needs special handling, due to backporting of Zephyr changes
  #if MEMFAULT_ZEPHYR_VERSION_GT(4, 2) && MEMFAULT_NCS_VERSION_GT(3, 1)
  s_mflt_bt_connection_interval_us = info->le.interval_us;
  #else
  s_mflt_bt_connection_interval_us = info->le.interval * MEMFAULT_BT_CONN_INTERVAL_UNIT_US;
  #endif
#else
  s_mflt_bt_connection_interval_us = info->le.interval * MEMFAULT_BT_CONN_INTERVAL_UNIT_US;
#endif
}

//! Read connection params, and update connection interval for later usage
static void prv_record_connection_params(struct bt_conn *conn) {
  struct bt_conn_info info;
  if (bt_conn_get_info(conn, &info) == 0) {
    MEMFAULT_METRIC_SET_UNSIGNED(bt_connection_latency, info.le.latency);
    MEMFAULT_METRIC_SET_UNSIGNED(bt_connection_timeout, info.le.timeout);
    prv_set_connection_interval_us(&info);
    MEMFAULT_METRIC_SET_UNSIGNED(bt_connection_interval_us, s_mflt_bt_connection_interval_us);
  } else {
    MEMFAULT_LOG_ERROR("Failed to get connection info");
    s_mflt_bt_connection_interval_us = 0;
  }
}

//! Per-connection metrics are LE-only; LE APIs (e.g. bt_gatt_get_mtu()) fail
//! on BR/EDR (Classic) connections
static bool prv_is_le_conn(struct bt_conn *conn) {
  struct bt_conn_info info;
  return (bt_conn_get_info(conn, &info) == 0) && (info.type == BT_CONN_TYPE_LE);
}

static void prv_bt_connected_cb(struct bt_conn *conn, uint8_t err) {
  if (err) {
    return;
  }

#if defined(CONFIG_BT_MAX_CONN) && (CONFIG_BT_MAX_CONN > 1)
  // Track total time any connection was active, across all connections
  if (s_mflt_bt_active_connection_count == 0) {
    MEMFAULT_METRIC_TIMER_START(bt_total_connected_time_ms);
  }
  s_mflt_bt_active_connection_count++;
#endif  // defined(CONFIG_BT_MAX_CONN) && (CONFIG_BT_MAX_CONN > 1)

  // Only LE connections are tracked for the per-connection metrics below
  if (!prv_is_le_conn(conn)) {
    return;
  }

  // Only a single connection is tracked at a time. If a connection is already
  // being tracked, ignore additional connections until it disconnects, to
  // avoid leaking a reference to the connection that gets overwritten (see
  // https://github.com/memfault/memfault-firmware-sdk/issues/123). This means
  // metrics will not be tracked for additional connections in a
  // multi-connection application, which is an accepted trade-off for
  // simplicity.
  if (s_mflt_bt_current_conn != NULL) {
    return;
  }

  s_mflt_bt_current_conn = bt_conn_ref(conn);

  // Start connected time timer
  MEMFAULT_METRIC_TIMER_START(bt_connected_time_ms);

  // Open a per-connection ble_conn session report
  memfault_metrics_ble_session_connected();

  // Record connection metrics
  prv_record_gatt_mtu(conn);
  prv_record_connection_params(conn);

  // Start a one-shot timer to read additional metrics after a delay
  k_work_schedule(&s_mflt_bt_delayed_metrics_work,
                  K_MSEC(CONFIG_MEMFAULT_METRICS_BLUETOOTH_DELAYED_MS));

  // Reset connection event count timer
  prv_count_connection_events(0, true);
}

static void prv_bt_disconnected_cb(struct bt_conn *conn, uint8_t reason) {
#if defined(CONFIG_BT_MAX_CONN) && (CONFIG_BT_MAX_CONN > 1)
  // Track total time any connection was active, across all connections
  s_mflt_bt_active_connection_count--;
  if (s_mflt_bt_active_connection_count == 0) {
    MEMFAULT_METRIC_TIMER_STOP(bt_total_connected_time_ms);
  }
#endif  // defined(CONFIG_BT_MAX_CONN) && (CONFIG_BT_MAX_CONN > 1)

  // Increment disconnect counter
  MEMFAULT_METRIC_ADD(bt_disconnect_count, 1);

  if (s_mflt_bt_current_conn == conn) {
    // tally connection events
    prv_count_connection_events(s_mflt_bt_connection_interval_us, false);
    s_mflt_bt_connection_interval_us = 0;

    bt_conn_unref(s_mflt_bt_current_conn);
    s_mflt_bt_current_conn = NULL;
    // Stop connected time timer. Only track time connected to the first
    // connected peer, i.e. if a second peer connects then disconnects, don't
    // stop the timer for the tracked connection.
    MEMFAULT_METRIC_TIMER_STOP(bt_connected_time_ms);

    // Close out the ble_conn session report for this connection
    memfault_metrics_ble_session_disconnected(reason);
  }
}

#if defined(CONFIG_BT_REMOTE_INFO)
// Note: this does not seem to fire when the remote initiates the connection,
// only when this device does.
static void prv_record_remote_info_cb(struct bt_conn *conn,
                                      struct bt_conn_remote_info *remote_info) {
  // Only record remote info for the tracked connection
  if (conn != s_mflt_bt_current_conn) {
    return;
  }

  // Record remote device information
  char remote_info_str[32] = { 0 };

  snprintf(remote_info_str, sizeof(remote_info_str), "%02x:%04x.%04x", remote_info->version,
           remote_info->manufacturer, remote_info->subversion);
  MEMFAULT_METRIC_SET_STRING(bt_connection_remote_info, remote_info_str);
}
#endif  // defined(CONFIG_BT_REMOTE_INFO)

static void prv_bt_le_param_updated_cb(struct bt_conn *conn, uint16_t interval, uint16_t latency,
                                       uint16_t timeout) {
  // Only record connection parameters for the tracked connection
  if (conn != s_mflt_bt_current_conn) {
    return;
  }

  uint32_t interval_us = interval * MEMFAULT_BT_CONN_INTERVAL_UNIT_US;

  // Record LE connection parameters
  MEMFAULT_METRIC_SET_UNSIGNED(bt_connection_interval_us, interval_us);
  MEMFAULT_METRIC_SET_UNSIGNED(bt_connection_latency, latency);
  MEMFAULT_METRIC_SET_UNSIGNED(bt_connection_timeout, timeout);

  // Tally connection event counts received with the previous interval setting
  prv_count_connection_events(s_mflt_bt_connection_interval_us, false);

  // Update connection interval for computing connection event count
  s_mflt_bt_connection_interval_us = interval_us;
}

BT_CONN_CB_DEFINE(bt_metrics_conn_callbacks) = {
  .connected = prv_bt_connected_cb,
  .disconnected = prv_bt_disconnected_cb,
  .le_param_updated = prv_bt_le_param_updated_cb,
#if defined(CONFIG_BT_REMOTE_INFO)
  .remote_info_available = prv_record_remote_info_cb,
#endif
};

static void prv_bt_att_mtu_updated(struct bt_conn *conn, uint16_t tx, uint16_t rx) {
  // Only record MTU for the tracked connection; bt_gatt_cb_register() is
  // connection-agnostic and fires for any connection's MTU update.
  if (conn != s_mflt_bt_current_conn) {
    return;
  }

  // note: the BT spec requires a symmetric tx/rx MTU size
  // see reference:
  // https://github.com/zephyrproject-rtos/zephyr/blob/v4.3.0/subsys/bluetooth/host/att.c#L136-L144
  MEMFAULT_METRIC_SET_UNSIGNED(bt_gatt_mtu_size, MIN(tx, rx));
}

static struct bt_gatt_cb prv_gatt_callbacks = {
  .att_mtu_updated = prv_bt_att_mtu_updated,
};

void memfault_bluetooth_metrics_heartbeat_update(void) {
  if (s_mflt_bt_current_conn != NULL) {
    // Update connection event count estimate
    prv_count_connection_events(s_mflt_bt_connection_interval_us, false);

    // Record current RSSI (if available)
    prv_record_connection_rssi(s_mflt_bt_current_conn);

    // And connection parameters + MTU. Callbacks should refresh these on
    // change, but we want to report them if there was no change too.
    prv_record_connection_params(s_mflt_bt_current_conn);
    prv_record_gatt_mtu(s_mflt_bt_current_conn);
  }
}

static int prv_init_bluetooth_metrics(void) {
  k_work_init_delayable(&s_mflt_bt_delayed_metrics_work, prv_delayed_metrics_work_handler);

  bt_gatt_cb_register(&prv_gatt_callbacks);
  return 0;
}
SYS_INIT(prv_init_bluetooth_metrics, APPLICATION, CONFIG_MEMFAULT_INIT_PRIORITY);
