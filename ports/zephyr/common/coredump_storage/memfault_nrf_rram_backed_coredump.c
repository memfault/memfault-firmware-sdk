//! @file
//!
//! Copyright (c) Memfault, Inc.
//! See LICENSE for details
//!
//! RRAM backed coredump storage implementation. To make use of this, be sure to
//! add a fixed partition named "memfault_coredump_partition" to your device
//! tree or use partition manager to define one.
//!
//! For example, if using partition manager, you might add an entry like this to
//! the application's pm_static.yml file:
//!
//!  memfault_coredump_partition:
//!    address: 0x1fc000
//!    end_address: 0x1fd000
//!    placement:
//!      after:
//!      - mcuboot_secondary
//!    region: flash_primary
//!    size: 0x1000
//!
//! If using device tree specified partitions, you might add something like this
//! to your board's dts file/overlay:
//!
//!  &cpuapp_rram {
//!    partitions {
//!      memfault_coredump_partition: partition@1d5000 {
//!        label = "memfault_coredump_partition";
//!        reg = <0x1d5000 0x5000>;
//!      };
//!    };
//!  };

#if !defined(CONFIG_TRUSTED_EXECUTION_NONSECURE)
  #include <hal/nrf_rramc.h>
#endif
#include <memfault/components.h>
#include <memfault/ports/zephyr/version.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/barrier.h>

//! nRF54 series RRAM uses a 128-bit wordline- writing smaller amounts still
//! causes a full wordline write, so to make the best use of write cycles, we
//! buffer writes to this size.
#define MEMFAULT_COREDUMP_STORAGE_WRITE_SIZE (128 / 8)
#include <memfault/ports/buffered_coredump_storage.h>

// Partition size and address macros were changed in Zephyr v4.4.
#if MEMFAULT_ZEPHYR_VERSION_GTE_STRICT(4, 4)
  #define MEMFAULT_PARTITION_EXISTS(label) PARTITION_EXISTS(label)
  #define MEMFAULT_PARTITION_ADDRESS(label) PARTITION_ADDRESS(label)
  #define MEMFAULT_PARTITION_SIZE(label) PARTITION_SIZE(label)
#else
  #define MEMFAULT_PARTITION_EXISTS(label) FIXED_PARTITION_EXISTS(label)
  #define MEMFAULT_PARTITION_ADDRESS(label) FIXED_PARTITION_ADDRESS(label)
  #define MEMFAULT_PARTITION_SIZE(label) FIXED_PARTITION_SIZE(label)
#endif

// Ensure the memfault_coredump_partition entry exists
#if !MEMFAULT_PARTITION_EXISTS(memfault_coredump_partition)
  #error "Be sure to add a fixed partition named 'memfault_coredump_partition'!"
#endif

// Set the partition address/size based on the fixed partition definitions.
// Note that absolute address is used, because RRAM is written as memory-mapped
// locations (not relative to flash device).

// Devicetree partitions in use. Match by node label: the label-property check
// (DT_HAS_FIXED_PARTITION_LABEL) misses zephyr,mapped-partition nodes.
#if DT_NODE_EXISTS(DT_NODELABEL(memfault_coredump_partition))
  #define MEMFAULT_COREDUMP_PARTITION_ADDRESS \
    MEMFAULT_PARTITION_ADDRESS(memfault_coredump_partition)
  #define MEMFAULT_COREDUMP_PARTITION_SIZE MEMFAULT_PARTITION_SIZE(memfault_coredump_partition)

// Partition-manager defined partitions
#elif defined(CONFIG_PARTITION_MANAGER_ENABLED)
  #if MEMFAULT_ZEPHYR_VERSION_GTE_STRICT(4, 4)
    #define MEMFAULT_COREDUMP_PARTITION_ADDRESS \
      MEMFAULT_PARTITION_ADDRESS(memfault_coredump_partition)
  #else
    #define MEMFAULT_COREDUMP_PARTITION_ADDRESS \
      FIXED_PARTITION_DATA_FIELD(memfault_coredump_partition, _ADDRESS)
  #endif
  #define MEMFAULT_COREDUMP_PARTITION_SIZE MEMFAULT_PARTITION_SIZE(memfault_coredump_partition)
#endif

MEMFAULT_STATIC_ASSERT(MEMFAULT_COREDUMP_PARTITION_SIZE % MEMFAULT_COREDUMP_STORAGE_WRITE_SIZE == 0,
                       "Storage size must be a multiple of 128-bit (16 bytes)");

void memfault_platform_coredump_storage_get_info(sMfltCoredumpStorageInfo *info) {
  *info = (sMfltCoredumpStorageInfo){
    .size = MEMFAULT_COREDUMP_PARTITION_SIZE,
  };
}

static bool prv_op_within_flash_bounds(uint32_t offset, size_t data_len) {
  sMfltCoredumpStorageInfo info = { 0 };

  memfault_platform_coredump_storage_get_info(&info);
  return (offset + data_len) <= info.size;
}

bool memfault_platform_coredump_storage_read(uint32_t offset, void *data, size_t read_len) {
  if (!prv_op_within_flash_bounds(offset, read_len)) {
    return false;
  }

  // special case: if the first word is 0, the coredump is cleared, and reads
  // should return all zeros
  const uint32_t first_wordline = *(const uint32_t *)(MEMFAULT_COREDUMP_PARTITION_ADDRESS);
  if (first_wordline == 0) {
    memset(data, 0, read_len);
    return true;
  }

  // RRAM is memory mapped, so we can just read it directly
  const uint32_t address = MEMFAULT_COREDUMP_PARTITION_ADDRESS + offset;

  memcpy(data, (void *)address, read_len);
  return true;
}

bool memfault_platform_coredump_storage_erase(uint32_t offset, size_t erase_size) {
  // Erase is only ever called just prior to writing a new coredump or in debug
  // testing, so we only need to wipe the first 32 bits. We'll overwrite the
  // first wordline for simplicity.
  uint8_t erase_buf[MEMFAULT_COREDUMP_STORAGE_WRITE_SIZE] = { 0 };

  return memfault_platform_coredump_storage_write(offset, erase_buf, sizeof(erase_buf));
}

bool memfault_platform_coredump_storage_buffered_write(sCoredumpWorkingBuffer *blk) {
  const uint32_t start_addr = MEMFAULT_COREDUMP_PARTITION_ADDRESS;
  const uint32_t addr = start_addr + blk->write_offset;

  if (!prv_op_within_flash_bounds(blk->write_offset, MEMFAULT_COREDUMP_STORAGE_WRITE_SIZE)) {
    return false;
  }

#if !defined(CONFIG_TRUSTED_EXECUTION_NONSECURE)
  // RRAMC is secure-only. In NS builds TF-M leaves write mode enabled; here
  // nothing else does, so enable it for this write.
  nrf_rramc_config_t prior_config;
  nrf_rramc_config_get(NRF_RRAMC, &prior_config);
  nrf_rramc_config_set(NRF_RRAMC, &(nrf_rramc_config_t){
                                    .mode_write = true,
                                    // in 128-bit wordlines, not bytes
                                    .write_buff_size = 1,
                                  });
#endif

  memcpy((void *)addr, blk->data, MEMFAULT_COREDUMP_STORAGE_WRITE_SIZE);
  barrier_dmem_fence_full();

  // Reading back a written wordline commits the write buffer. Used instead of
  // the COMMIT_WRITEBUF task, which NS can't access.
  (void)*(volatile const uint32_t *)addr;
  barrier_dmem_fence_full();

#if !defined(CONFIG_TRUSTED_EXECUTION_NONSECURE)
  nrf_rramc_config_set(NRF_RRAMC, &prior_config);
#endif

  return true;
}

//! Primarily used for debug. Call erase to wipe out the coredump magic.
void memfault_platform_coredump_storage_clear(void) {
  memfault_platform_coredump_storage_erase(0, 0);
}
