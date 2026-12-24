/*
 * microSD card over native SDMMC in 1-bit mode, as Waveshare wire it: CLK 2, CMD 1, D0 3 (D1/D2/D3 are not
 * data lines here). Mounted as FAT at /sdcard. Sector reads need DMA-capable buffers, so FATFS must keep its
 * buffers in internal RAM (CONFIG_FATFS_ALLOC_PREFER_EXTRAM=n), or 512-byte reads fail while init still works.
 */
#include "board.h"
#include "board_priv.h"

#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"

static const char *TAG = "sd";
static sdmmc_card_t *s_card;

bool board_sd_mounted(void)
{
    return s_card != NULL;
}

esp_err_t board_sd_mount(void)
{
    if (s_card) {
        return ESP_OK;
    }
    /* GPIO17 (Waveshare's "SDMMC_CS") is not a data line but is held high so the card stays in SD mode. */
    const gpio_config_t cs_cfg = {
        .pin_bit_mask = 1ULL << BOARD_PIN_SD_D3,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&cs_cfg);
    gpio_set_level(BOARD_PIN_SD_D3, 1);

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1;
    slot.clk = BOARD_PIN_SD_CLK;
    slot.cmd = BOARD_PIN_SD_CMD;
    slot.d0 = BOARD_PIN_SD_D0;
    slot.d1 = GPIO_NUM_NC;
    slot.d2 = GPIO_NUM_NC;
    slot.d3 = GPIO_NUM_NC;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    const esp_vfs_fat_sdmmc_mount_config_t mount = {
        .format_if_mount_failed = false,
        .max_files = 4,
        .allocation_unit_size = 16 * 1024,
    };
    esp_err_t err = esp_vfs_fat_sdmmc_mount(BOARD_SD_MOUNT, &host, &slot, &mount, &s_card);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mount failed (%s): is a card inserted?", esp_err_to_name(err));
        s_card = NULL;
    } else {
        ESP_LOGI(TAG, "card mounted: %lluMB", ((uint64_t)s_card->csd.capacity * s_card->csd.sector_size) >> 20);
    }
    return err;
}

void board_sd_unmount(void)
{
    if (s_card) {
        esp_vfs_fat_sdcard_unmount(BOARD_SD_MOUNT, s_card);
        s_card = NULL;
    }
}

esp_err_t board_sd_info(uint64_t *total_bytes, uint64_t *free_bytes)
{
    if (!s_card) {
        return ESP_ERR_INVALID_STATE;
    }
    FATFS *fs;
    DWORD free_clusters;
    if (f_getfree("0:", &free_clusters, &fs) != FR_OK) {
        return ESP_FAIL;
    }
    uint64_t sector = s_card->csd.sector_size;
    uint64_t total_sectors = (uint64_t)(fs->n_fatent - 2) * fs->csize;
    *total_bytes = total_sectors * sector;
    *free_bytes = (uint64_t)free_clusters * fs->csize * sector;
    return ESP_OK;
}
