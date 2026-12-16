//! @file
//!
//! Copyright (c) Memfault, Inc.
//! See LICENSE for details
//!
//! @brief
//! Adds a basic set of commands for interacting with Memfault SDK

// clang-format off
#include MEMFAULT_ZEPHYR_INCLUDE(shell/shell.h)
#include <errno.h>
#include <stdlib.h>
#if defined(CONFIG_NEWLIB_LIBC)
  #include <malloc.h>
#endif

#include "memfault/components.h"
#include "memfault/ports/zephyr/http.h"
#include "memfault/ports/zephyr/fota.h"
#include "memfault/ports/zephyr/periodic_upload.h"
#include "memfault/ports/zephyr/version.h"
#include MEMFAULT_ZEPHYR_INCLUDE(sys/__assert.h)
#include MEMFAULT_ZEPHYR_INCLUDE(sys/printk.h)
#if defined(CONFIG_MEMFAULT_USE_NRF_CLOUD_COAP)
  #include "memfault/nrfconnect_port/coap.h"
#endif
#if defined(CONFIG_MEMFAULT_FOTA_COMPONENTS)
  #include "memfault/nrfconnect_port/fota_component.h"
#endif

// malloc_runtime_stats_get() was added in Zephyr 4.4
#if MEMFAULT_ZEPHYR_VERSION_GT_STRICT(4, 3) && defined(CONFIG_COMMON_LIBC_MALLOC) && \
  defined(CONFIG_SYS_HEAP_RUNTIME_STATS) && (CONFIG_COMMON_LIBC_MALLOC_ARENA_SIZE != 0)
  #include <sys_malloc.h>
  #define MEMFAULT_DEMO_CLI_MALLOC_RUNTIME_STATS 1
#endif
// clang-format on

static int prv_clear_core_cmd(const struct shell *shell, size_t argc, char **argv) {
  return memfault_demo_cli_cmd_clear_core(argc, argv);
}

static int prv_get_core_cmd(const struct shell *shell, size_t argc, char **argv) {
  return memfault_demo_cli_cmd_get_core(argc, argv);
}

static int prv_test_log(const struct shell *shell, size_t argc, char **argv) {
  return memfault_demo_cli_cmd_test_log(argc, argv);
}

static int prv_trigger_logs(const struct shell *shell, size_t argc, char **argv) {
  return memfault_demo_cli_cmd_trigger_logs(argc, argv);
}

static int prv_get_device_info(const struct shell *shell, size_t argc, char **argv) {
  return memfault_demo_cli_cmd_get_device_info(argc, argv);
}

static int prv_get_reboot_reason(const struct shell *shell, size_t argc, char **argv) {
  sMfltRebootReason reboot_reason;
  int result = memfault_reboot_tracking_get_reboot_reason(&reboot_reason);
  if (result != 0) {
    shell_print(shell, "Error retrieving reboot reason: %d", result);
    return result;
  }
  shell_print(shell, "Current Reboot Reason Reg: 0x%04x", reboot_reason.reboot_reg_reason);
  shell_print(shell, "Prior Stored Reboot Reason: 0x%04x", reboot_reason.prior_stored_reason);

  return 0;
}

//! Route the 'export' command to output using shell_print when available.
static const struct shell *s_memfault_shell;
void memfault_data_export_base64_encoded_chunk(const char *base64_chunk) {
  if (s_memfault_shell != NULL) {
    shell_print(s_memfault_shell, "%s", base64_chunk);
  } else {
    printk("%s\n", base64_chunk);
  }
}

static int prv_chunk_data_export(const struct shell *shell, size_t argc, char **argv) {
  // Set the shell context so our overridden chunk handler can use it to print
  s_memfault_shell = shell;
  memfault_data_export_dump_chunks();
  s_memfault_shell = NULL;
  return 0;
}

static int prv_example_trace_event_capture(const struct shell *shell, size_t argc, char **argv) {
  // For more information on user-defined error reasons, see
  // the MEMFAULT_TRACE_REASON_DEFINE macro in trace_reason_user.h .
  MEMFAULT_TRACE_EVENT_WITH_LOG(MemfaultCli_Test, "Num args: %d", (int)argc);
  MEMFAULT_LOG_DEBUG("Trace Event Generated!");
  return 0;
}

#if defined(CONFIG_NETWORKING)
static int prv_post_data(const struct shell *shell, size_t argc, char **argv) {
  // For more information on user-defined error reasons, see
  // the MEMFAULT_TRACE_REASON_DEFINE macro in trace_reason_user.h .
  #if defined(CONFIG_MEMFAULT_HTTP_ENABLE) || defined(CONFIG_MEMFAULT_USE_NRF_CLOUD_COAP)
  MEMFAULT_LOG_INFO("Posting Memfault Data");
  ssize_t rv = memfault_zephyr_port_post_data_return_size();

  if (rv < 0) {
    MEMFAULT_LOG_ERROR("Failed to post data, err=%d", rv);
  } else if (rv == 0) {
    MEMFAULT_LOG_INFO("Done: no data to send");
  } else {
    MEMFAULT_LOG_INFO("Data posted successfully, %d bytes sent", rv);
  }
  return (rv < 0) ? rv : 0;
  #else
  shell_print(shell,
              "CONFIG_MEMFAULT_HTTP_ENABLE or CONFIG_MEMFAULT_USE_NRF_CLOUD_COAP not enabled");
  return 0;
  #endif
}
#endif  // CONFIG_NETWORKING

// Select CoAP or HTTP for FOTA URL retrieval based on Kconfig options,
// preferring CoAP if enabled. These wrappers are just used to simplify the
// logic below.
#if defined(CONFIG_MEMFAULT_USE_NRF_CLOUD_COAP)
  #define PRIV_OTA_TRANSPORT_STR "CoAP"
  #define PRIV_OTA_GET_URL(url) memfault_zephyr_port_coap_get_download_url(url)
  #define PRIV_OTA_RELEASE_URL(url) memfault_zephyr_port_coap_release_download_url(url)
#elif defined(CONFIG_MEMFAULT_HTTP_ENABLE)
  #define PRIV_OTA_TRANSPORT_STR "HTTPS"
  #define PRIV_OTA_GET_URL(url) memfault_zephyr_port_get_download_url(url)
  #define PRIV_OTA_RELEASE_URL(url) memfault_zephyr_port_release_download_url(url)
#endif

//! @brief Check for (but do not start) a pending FOTA update, and print its download URL
//!
//! Takes an optional "app" (default) or "modem" argument to select which target to check. With
//! CONFIG_MEMFAULT_FOTA_COMPONENTS=y, any other argument is a component's software type.
static int prv_get_latest_url_cmd(const struct shell *shell, size_t argc, char **argv) {
#if defined(CONFIG_MEMFAULT_HTTP_ENABLE) || defined(CONFIG_MEMFAULT_USE_NRF_CLOUD_COAP)
  const char *target = (argc > 1) ? argv[1] : "app";

  char *url = NULL;
  int rv;
  if (strcmp(target, "app") == 0) {
    shell_print(shell, "Checking for app update over " PRIV_OTA_TRANSPORT_STR);
    rv = PRIV_OTA_GET_URL(&url);
  #if defined(CONFIG_MEMFAULT_FOTA_MODEM_UPDATE)
  } else if (strcmp(target, "modem") == 0) {
    shell_print(shell, "Checking for modem update");
    rv = memfault_zephyr_fota_modem_get_download_url(&url);
  #endif
  #if defined(CONFIG_MEMFAULT_FOTA_COMPONENTS)
  } else {
    shell_print(shell, "Checking for '%s' update", target);
    rv = memfault_zephyr_fota_component_get_download_url(target, &url);
    if (rv == -ENOENT) {
      shell_print(shell, "No FOTA component with software type '%s'", target);
      return rv;
    }
  #else
  } else {
    shell_print(shell, "Usage: mflt get_latest_url "
    #if defined(CONFIG_MEMFAULT_FOTA_MODEM_UPDATE)
                       "[app|modem]"
    #else
                       "[app]"
    #endif
    );
    return -EINVAL;
  #endif
  }

  if (rv < 0) {
    MEMFAULT_LOG_ERROR("Unable to fetch OTA url, rv=%d", rv);
    return rv;
  } else if (rv == 0) {
    MEMFAULT_LOG_INFO("Up to date!");
    return 0;
  }

  shell_print(shell, "Download URL: '%s'", url);
  rv = PRIV_OTA_RELEASE_URL(&url);
  return rv;
#else
  shell_print(shell,
              "CONFIG_MEMFAULT_HTTP_ENABLE or CONFIG_MEMFAULT_USE_NRF_CLOUD_COAP not enabled");
  return 0;
#endif /* CONFIG_MEMFAULT_HTTP_ENABLE */
}

#undef PRIV_OTA_TRANSPORT_STR
#undef PRIV_OTA_GET_URL
#undef PRIV_OTA_RELEASE_URL

static int prv_check_and_fetch_ota_payload_cmd(const struct shell *shell, size_t argc,
                                               char **argv) {
#if defined(CONFIG_MEMFAULT_ZEPHYR_FOTA)
  int rv = memfault_zephyr_fota_start();
  if (rv == -EBUSY) {
    shell_warn(shell, "FOTA check or download already in progress");
  }
  return rv;
#else
  shell_print(shell, "CONFIG_MEMFAULT_ZEPHYR_FOTA not enabled");
#endif
  return 0;
}

#if defined(CONFIG_MEMFAULT_FOTA_MODEM_UPDATE)
static int prv_fota_app_cmd(const struct shell *shell, size_t argc, char **argv) {
  (void)argc, (void)argv;
  int rv = memfault_zephyr_fota_app_start();
  if (rv == -EBUSY) {
    shell_warn(shell, "FOTA check or download already in progress");
  } else if (rv < 0) {
    shell_print(shell, "Failed to check/start app FOTA, err=%d", rv);
  } else if (rv == 0) {
    shell_print(shell, "Application firmware is up to date");
  } else {
    shell_print(shell, "Application FOTA started successfully");
  }
  return rv;
}

static int prv_fota_modem_cmd(const struct shell *shell, size_t argc, char **argv) {
  (void)argc, (void)argv;
  int rv = memfault_zephyr_fota_modem_start();
  if (rv == -EBUSY) {
    shell_warn(shell, "FOTA check or download already in progress");
  } else if (rv < 0) {
    shell_print(shell, "Failed to check/start modem FOTA, err=%d", rv);
  } else if (rv == 0) {
    shell_print(shell, "Modem firmware is up to date");
  } else {
    shell_print(shell, "Modem FOTA started successfully");
  }
  return rv;
}

// Static buffer so the key pointer passed to memfault_zephyr_fota_modem_project_key_set()
// outlives the shell command's argv stack frame.
static char s_memfault_demo_modem_project_key_buf[48];

static int prv_set_modem_project_key_cmd(const struct shell *shell, size_t argc, char **argv) {
  if (argv[1][0] == '\0') {
    shell_print(shell, "Usage: mflt set_modem_project_key <key>");
    return -EINVAL;
  }

  strncpy(s_memfault_demo_modem_project_key_buf, argv[1],
          sizeof(s_memfault_demo_modem_project_key_buf) - 1);
  s_memfault_demo_modem_project_key_buf[sizeof(s_memfault_demo_modem_project_key_buf) - 1] = '\0';
  memfault_zephyr_fota_modem_project_key_set(s_memfault_demo_modem_project_key_buf);
  shell_print(shell, "Modem project key set");
  return 0;
}
#endif /* CONFIG_MEMFAULT_FOTA_MODEM_UPDATE */

#if defined(CONFIG_MEMFAULT_FOTA_COMPONENTS)
//! Check for and apply an update of the FOTA component with the given software type. Without an
//! argument, list the registered components.
static int prv_fota_component_cmd(const struct shell *shell, size_t argc, char **argv) {
  if (argc < 2) {
    shell_print(shell, "Registered FOTA components (software type):");
    STRUCT_SECTION_FOREACH(MemfaultFotaComponent, component) {
      shell_print(shell, "  %s", component->software_type);
    }
    return 0;
  }

  const char *software_type = argv[1];
  int rv = memfault_zephyr_fota_component_start(software_type);
  if (rv == -ENOENT) {
    shell_print(shell, "No FOTA component with software type '%s'", software_type);
  } else if (rv < 0) {
    shell_print(shell, "Failed to check/start '%s' FOTA, err=%d", software_type, rv);
  } else if (rv == 0) {
    shell_print(shell, "'%s' is up to date", software_type);
  } else {
    shell_print(shell, "'%s' FOTA started successfully", software_type);
  }
  return rv;
}
#endif /* CONFIG_MEMFAULT_FOTA_COMPONENTS */

static int prv_coredump_size(const struct shell *shell, size_t argc, char **argv) {
  (void)argc, (void)argv;

  size_t capacity, total_size;
  memfault_coredump_size_and_storage_capacity(&total_size, &capacity);

  shell_print(shell, "coredump storage capacity: %zuB", capacity);
  shell_print(shell, "coredump size required: %zuB", total_size);

  return 0;
}

#if MEMFAULT_ZEPHYR_VERSION_GT(3, 1)
typedef struct sys_memory_stats sMemfaultDemoHeapStats;
#else
// struct sys_memory_stats introduced in v3.2
typedef struct sys_heap_runtime_stats sMemfaultDemoHeapStats;
#endif

#if defined(CONFIG_SYS_HEAP_RUNTIME_STATS) || defined(MEMFAULT_DEMO_CLI_MALLOC_RUNTIME_STATS)
static void prv_print_heap_stats(const struct shell *shell, const char *name,
                                 const sMemfaultDemoHeapStats *stats) {
  shell_print(shell, "%s: total=%zu used=%zu free=%zu", name,
              stats->allocated_bytes + stats->free_bytes, stats->allocated_bytes,
              stats->free_bytes);
  #if MEMFAULT_ZEPHYR_VERSION_GT(3, 0)
  // max_allocated_bytes was added in Zephyr 3.1
  shell_print(shell, "  max_used=%zu", stats->max_allocated_bytes);
  #endif
}
#endif

static int prv_heap_stats(const struct shell *shell, size_t argc, char **argv) {
  (void)argc, (void)argv;

#if defined(CONFIG_SYS_HEAP_RUNTIME_STATS) && (CONFIG_HEAP_MEM_POOL_SIZE > 0)
  extern struct k_heap _system_heap;
  sMemfaultDemoHeapStats k_stats = { 0 };
  sys_heap_runtime_stats_get(&_system_heap.heap, &k_stats);
  prv_print_heap_stats(shell, "kernel heap (k_malloc)", &k_stats);
#else
  shell_print(shell, "kernel heap (k_malloc): stats unavailable");
#endif

#if defined(MEMFAULT_DEMO_CLI_MALLOC_RUNTIME_STATS)
  struct sys_memory_stats m_stats = { 0 };
  if (malloc_runtime_stats_get(&m_stats) == 0) {
    prv_print_heap_stats(shell, "system heap (malloc)", &m_stats);
  } else {
    shell_print(shell, "system heap (malloc): stats unavailable");
  }
#elif defined(CONFIG_NEWLIB_LIBC)
  struct mallinfo mi = mallinfo();
  shell_print(shell, "system heap (malloc): arena=%zu used=%zu free=%zu", (size_t)mi.arena,
              (size_t)mi.uordblks, (size_t)mi.fordblks);
#elif defined(CONFIG_COMMON_LIBC_MALLOC_ARENA_SIZE)
  // No runtime stats API for the common libc malloc heap before Zephyr 4.4
  shell_print(shell, "system heap (malloc): arena=%d, runtime stats unavailable",
              CONFIG_COMMON_LIBC_MALLOC_ARENA_SIZE);
#else
  shell_print(shell, "system heap (malloc): stats unavailable");
#endif

  return 0;
}

static int prv_trigger_heartbeat(const struct shell *shell, size_t argc, char **argv) {
#if defined(CONFIG_MEMFAULT_METRICS)
  shell_print(shell, "Triggering Heartbeat");
  memfault_metrics_heartbeat_debug_trigger();
  return 0;
#else
  shell_print(shell, "CONFIG_MEMFAULT_METRICS not enabled");
  return 0;
#endif
}

static int prv_metrics_dump(const struct shell *shell, size_t argc, char **argv) {
#if defined(CONFIG_MEMFAULT_METRICS)
  if (argc < 2) {
    memfault_metrics_heartbeat_debug_print();
  } else {
    if (!strcmp(argv[1], "sessions")) {
      memfault_metrics_all_sessions_debug_print();
    } else if (!strcmp(argv[1], "heartbeat")) {
      memfault_metrics_heartbeat_debug_print();
    } else {
      shell_print(shell, "Unknown option. Enter 'heartbeat' or 'sessions'");
      return 0;
    }
  }
#else
  shell_print(shell, "CONFIG_MEMFAULT_METRICS not enabled");
#endif
  return 0;
}

static int prv_test_reboot(const struct shell *shell, size_t argc, char **argv) {
  MEMFAULT_REBOOT_MARK_RESET_IMMINENT(kMfltRebootReason_UserReset);
  memfault_platform_reboot();
  return 0;  // should be unreachable
}

static int prv_memfault_assert_example(const struct shell *shell, size_t argc, char **argv) {
  memfault_demo_cli_cmd_assert(argc, argv);
  return -1;
}

static int prv_hang_example(const struct shell *shell, size_t argc, char **argv) {
#if !CONFIG_WATCHDOG
  shell_print(shell, "No watchdog configured, this will hang forever");
#else
  MEMFAULT_LOG_DEBUG("Hanging system and waiting for watchdog!");
#endif
  while (1) { }
  return -1;
}

#if defined(CONFIG_ARM)

static int prv_busfault_example(const struct shell *shell, size_t argc, char **argv) {
  #if defined(CONFIG_MEMFAULT_NRF_CONNECT_SDK) && defined(CONFIG_BUILD_WITH_TFM) && \
    !defined(CONFIG_TFM_ALLOW_NON_SECURE_FAULT_HANDLING)
  // Starting in NCS v2.6.0, enabling CONFIG_TFM_ALLOW_NON_SECURE_FAULT_HANDLING will cause
  // Memfault's fault handlers to be invoked for BusFaults originating from non-secure code.
  shell_print(shell, "CONFIG_TFM_ALLOW_NON_SECURE_FAULT_HANDLING is disabled or undefined, no "
                     "coredump will be collected");

  // Allow the shell output buffer to be flushed before the crash
  k_sleep(K_MSEC(100));
  #endif
  //! Note: The Zephyr fault handler dereferences the pc which triggers a fault
  //! if the pc itself is from a bad pointer:
  //! https://github.com/zephyrproject-rtos/zephyr/blob/f400c94/arch/arm/core/aarch32/cortex_m/fault.c#L664
  //!
  //! We set the BFHFNMIGN bit to prevent a lockup from happening due to de-referencing the bad PC
  //! which generated the fault in the first place
  volatile uint32_t *ccr = (uint32_t *)0xE000ED14;
  *ccr |= 0x1 << 8;

  memfault_demo_cli_cmd_busfault(argc, argv);
  return -1;
}

static int prv_hardfault_example(const struct shell *shell, size_t argc, char **argv) {
  #if defined(CONFIG_MEMFAULT_NRF_CONNECT_SDK) && defined(CONFIG_BUILD_WITH_TFM)
  // Memfault's fault handlers are not invoked during the handling of HardFaults in NCS when using
  // TF-M. CONFIG_TFM_ALLOW_NON_SECURE_FAULT_HANDLING=y will only invoke Memfault's fault handlers
  // for BusFaults and SecureFaults originating from non-secure code, not Hardfaults.
  shell_print(shell, "HardFaults are handled by TF-M, no coredump will be collected");

  // Allow the shell output buffer to be flushed before the crash
  k_sleep(K_MSEC(100));
  #endif
  memfault_demo_cli_cmd_hardfault(argc, argv);
  return -1;
}

static int prv_usagefault_example(const struct shell *shell, size_t argc, char **argv) {
  memfault_demo_cli_cmd_usagefault(argc, argv);
  return -1;
}

static int prv_memmanage_example(const struct shell *shell, size_t argc, char **argv) {
  memfault_demo_cli_cmd_memmanage(argc, argv);
  return -1;
}

#endif  // CONFIG_ARM

static int prv_zephyr_assert_example(const struct shell *shell, size_t argc, char **argv) {
#if defined(CONFIG_ASSERT)
  // Fire off a last-ditch log message to show how logs are flushed prior to
  // crash, in the case of deferred logging mode
  MEMFAULT_LOG_ERROR("About to crash in %s!", __func__);
  __ASSERT(0, "test __ASSERT");
#else
  shell_print(shell, "CONFIG_ASSERT was disabled in the build, this command has no effect");
#endif
  return 0;
}

static int prv_zephyr_stack_overflow_example(const struct shell *shell, size_t argc, char **argv) {
  // get the current running thread, get its max stack address, then write
  // decrementing addresses 1 word at a time, yielding in between, to trigger an
  // MPU crash or canary check fail

#if !defined(CONFIG_STACK_SENTINEL) && !defined(CONFIG_MPU_STACK_GUARD)
  shell_print(shell,
              "CONFIG_STACK_SENTINEL or CONFIG_MPU_STACK_GUARD must be enabled to test stack "
              "overflow detection");
#else

  // get the current thread
  struct k_thread *thread = k_current_get();

  // get the stack start address (this is the lowest address)
  const uint32_t *stack_start = (const uint32_t *)thread->stack_info.start;

  // get the current address- it should be ~ the address of the above variable,
  // offset it by 4 words to hopefully prevent clobbering our current variables.
  // we'll write from this address, so the stack watermark will be updated.
  volatile uint32_t *stack_current = ((volatile uint32_t *)&stack_start) - 4;

  // starting at the stack start address, write decrementing values. this should crash!
  for (; stack_current > (stack_start - 64); stack_current--) {
    *stack_current = 0xDEADBEEF;
    k_yield();
  }

  MEMFAULT_LOG_ERROR("Stack overflow test failed, stack overflow was not triggered!");
#endif

  return -1;
}

static int prv_zephyr_load_32bit_address(const struct shell *shell, size_t argc, char **argv) {
  return memfault_demo_cli_loadaddr(argc, argv);
}

static int prv_cli_cmd_double_free(const struct shell *shell, size_t argc, char **argv) {
  (void)shell;
  (void)argc;
  (void)argv;

#if !CONFIG_MEMFAULT_HEAP_STATS
  shell_print(
    shell,
    "CONFIG_MEMFAULT_HEAP_STATS was disabled in the build, this command will have no effect");
#else
  uint8_t *ptr = k_malloc(100);
  k_free(ptr);
  k_free(ptr);

  shell_print(shell, "Double free should have crashed the app! 🤯 Make sure CONFIG_ASSERT=y");
#endif

  return -1;
}

//! Note: TOOLCHAIN_DISABLE_WARNING() etc were added to Zephyr in v4.1.0
MEMFAULT_DISABLE_WARNING("-Warray-bounds")
static int prv_bad_ptr_deref_example(const struct shell *shell, size_t argc, char **argv) {
  volatile uint32_t *bad_ptr = (void *)0x1;
  *bad_ptr = 0xbadcafe;
  return -1;
}

static void prv_crash_timer_handler(struct k_timer *dummy) {
  volatile uint32_t *bad_ptr = (void *)0x1;
  *bad_ptr = 0xbadcafe;
}
MEMFAULT_ENABLE_WARNING("-Warray-bounds")

K_TIMER_DEFINE(s_isr_crash_timer, prv_crash_timer_handler, NULL);

static int prv_timer_isr_crash_example(const struct shell *shell, size_t argc, char **argv) {
  k_timer_start(&s_isr_crash_timer, K_MSEC(10), K_MSEC(10));
  return 0;
}

static void prv_hang_timer_handler(struct k_timer *dummy) {
  while (1) {
    k_busy_wait(1000);
  }
}

K_TIMER_DEFINE(s_isr_hang_timer, prv_hang_timer_handler, NULL);

static int prv_timer_isr_hang_example(const struct shell *shell, size_t argc, char **argv) {
#if !defined(CONFIG_WATCHDOG)
  shell_print(shell, "Hanging in ISR. Warning, no watchdog configured, this may hang forever!");
#else
  shell_print(shell, "Hanging in ISR, waiting for watchdog to trigger");
#endif
  k_timer_start(&s_isr_hang_timer, K_MSEC(10), K_MSEC(10));
  return 0;
}

#if defined(CONFIG_MEMFAULT_PROJECT_KEY_SETTINGS)
static int prv_set_project_key(const struct shell *shell, size_t argc, char **argv) {
  if (argc == 1) {
    const char *key = g_mflt_http_client_config.api_key;
    shell_print(shell, "Project key: %s", (key && key[0]) ? key : "(not set)");
    return 0;
  }
  int rv = memfault_zephyr_port_set_project_key(argv[1], strlen(argv[1]));
  if (rv != 0) {
    shell_print(shell, "Failed to set project key (err %d)", rv);
  } else {
    shell_print(shell, "Project key set and saved to settings");
  }
  return rv;
}
#endif

#if defined(CONFIG_MEMFAULT_SHELL_SELF_TEST)
static int prv_self_test(MEMFAULT_UNUSED const struct shell *shell, size_t argc, char **argv) {
  return memfault_demo_cli_cmd_self_test(argc, argv);
}
#endif

#if defined(CONFIG_MEMFAULT_PERIODIC_UPLOAD) && !defined(CONFIG_MEMFAULT_PERIODIC_UPLOAD_LOGS)
static int prv_upload_logs(const struct shell *shell, size_t argc, char **argv) {
  if (argc < 2) {
    shell_print(shell, "Enter 'enable' or 'disable'");
    return 0;
  }

  if (!strcmp(argv[1], "enable")) {
    memfault_zephyr_port_http_periodic_upload_logs(true);
    shell_print(shell, "Periodic log upload enabled");
  } else if (!strcmp(argv[1], "disable")) {
    memfault_zephyr_port_http_periodic_upload_logs(false);
    shell_print(shell, "Periodic log upload disabled");
  } else {
    shell_print(shell, "Unknown option. Enter 'enable' or 'disable'");
  }
  return 0;
}
#endif

SHELL_STATIC_SUBCMD_SET_CREATE(
  sub_memfault_crash_cmds,
//! different crash types that should result in a coredump being collected

#if defined(CONFIG_ARM)
  SHELL_CMD(busfault, NULL, "trigger a busfault", prv_busfault_example),
  SHELL_CMD(hardfault, NULL, "trigger a hardfault", prv_hardfault_example),
  SHELL_CMD(memmanage, NULL, "trigger a memory management fault", prv_memmanage_example),
  SHELL_CMD(usagefault, NULL, "trigger a usage fault", prv_usagefault_example),
#endif  // CONFIG_ARM

  SHELL_CMD(hang, NULL, "trigger a hang", prv_hang_example),
  SHELL_CMD(zassert, NULL, "trigger a zephyr assert", prv_zephyr_assert_example),
  SHELL_CMD(stack_overflow, NULL, "trigger a stack overflow", prv_zephyr_stack_overflow_example),
  SHELL_CMD(assert, NULL, "trigger memfault assert", prv_memfault_assert_example),
  SHELL_CMD(loadaddr, NULL, "test a 32 bit load from an address", prv_zephyr_load_32bit_address),
  SHELL_CMD(double_free, NULL, "trigger a double free error", prv_cli_cmd_double_free),
  SHELL_CMD(badptr, NULL, "trigger fault via store to a bad address", prv_bad_ptr_deref_example),
  SHELL_CMD(isr_badptr, NULL, "trigger fault via store to a bad address from an ISR",
            prv_timer_isr_crash_example),
  SHELL_CMD(isr_hang, NULL, "trigger a hang in an ISR", prv_timer_isr_hang_example),

  //! user initiated reboot
  SHELL_CMD(reboot, NULL, "trigger a reboot and record it using memfault", prv_test_reboot),

  //! memfault data source test commands
  SHELL_CMD(heartbeat, NULL, "trigger an immediate capture of all heartbeat metrics",
            prv_trigger_heartbeat),
  SHELL_CMD(log_capture, NULL, "trigger capture of current log buffer contents", prv_trigger_logs),
  SHELL_CMD(logs, NULL, "writes test logs to log buffer", prv_test_log),
#if defined(CONFIG_MEMFAULT_PERIODIC_UPLOAD) && !defined(CONFIG_MEMFAULT_PERIODIC_UPLOAD_LOGS)
  SHELL_CMD(logs_upload, NULL, "enable/disable periodic upload of logs", prv_upload_logs),
#endif
  SHELL_CMD(trace, NULL, "capture an example trace event", prv_example_trace_event_capture),
#if defined(CONFIG_MEMFAULT_SHELL_SELF_TEST)
  SHELL_CMD(self, NULL, "test Memfault components on-device", prv_self_test),
#endif

  SHELL_SUBCMD_SET_END /* Array terminated. */
);

SHELL_STATIC_SUBCMD_SET_CREATE(
  sub_memfault_cmds, SHELL_CMD(clear_core, NULL, "clear coredump collected", prv_clear_core_cmd),
  SHELL_CMD(export, NULL,
            "dump chunks collected by Memfault SDK using https://mflt.io/chunk-data-export",
            prv_chunk_data_export),
  SHELL_CMD(get_core, NULL, "check if coredump is stored and present", prv_get_core_cmd),
  SHELL_CMD(get_device_info, NULL, "display device information", prv_get_device_info),
  SHELL_CMD(get_reboot_reason, NULL, "display last reboot reason", prv_get_reboot_reason),
  SHELL_CMD_ARG(get_latest_url, NULL,
                "gets latest release URL, optionally 'app', 'modem', or another software type",
                prv_get_latest_url_cmd, 1, 1),
  SHELL_CMD(get_latest_release, NULL, "performs an OTA update using Memfault client",
            prv_check_and_fetch_ota_payload_cmd),
#if defined(CONFIG_MEMFAULT_FOTA_MODEM_UPDATE)
  SHELL_CMD(fota_app, NULL, "check for and apply an application firmware update", prv_fota_app_cmd),
  SHELL_CMD(fota_modem, NULL, "check for and apply a modem firmware update", prv_fota_modem_cmd),
  SHELL_CMD_ARG(set_modem_project_key, NULL, "set a dedicated modem FOTA project key (optional)",
                prv_set_modem_project_key_cmd, 2, 0),
#endif /* CONFIG_MEMFAULT_FOTA_MODEM_UPDATE */
#if defined(CONFIG_MEMFAULT_FOTA_COMPONENTS)
  SHELL_CMD_ARG(fota_component, NULL,
                "check for and apply a component update: [software_type] (lists registered "
                "components if omitted)",
                prv_fota_component_cmd, 1, 1),
#endif /* CONFIG_MEMFAULT_FOTA_COMPONENTS */
  SHELL_CMD(heap_stats, NULL, "print kernel and malloc heap stats", prv_heap_stats),
  SHELL_CMD(coredump_size, NULL, "print coredump computed size and storage capacity",
            prv_coredump_size),
  SHELL_CMD_ARG(metrics_dump, NULL, "dump current heartbeat or session metrics", prv_metrics_dump,
                1, 1),
#if defined(CONFIG_NETWORKING)
  SHELL_CMD(post_chunks, NULL, "Post Memfault data to cloud", prv_post_data),
#endif
  SHELL_CMD(test, &sub_memfault_crash_cmds,
            "commands to verify memfault data collection (https://mflt.io/mcu-test-commands)",
            NULL),
#if defined(CONFIG_MEMFAULT_PROJECT_KEY_SETTINGS)
  SHELL_CMD_ARG(set_project_key, NULL, "get or set Memfault project key", prv_set_project_key, 1,
                1),
#endif
  SHELL_SUBCMD_SET_END /* Array terminated. */
);

SHELL_CMD_REGISTER(mflt, &sub_memfault_cmds, "Memfault Test Commands", NULL);
