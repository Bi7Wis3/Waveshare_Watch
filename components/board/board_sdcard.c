/*
 * microSD card over SDMMC. Only CMD, CLK, D0 and D3 are wired on this board, so the bus runs in 1-bit mode.
 * Mounted as a FAT filesystem at /sdcard. Pins: CMD 1, CLK 2, D0 3, D3 17 (see docs/hardware.md).
 */
#include "board.h"
#include "board_priv.h"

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
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_DEFAULT;

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1; /* only D0 is usable; D1/D2 are not wired */
    slot.clk = BOARD_PIN_SD_CLK;
    slot.cmd = BOARD_PIN_SD_CMD;
    slot.d0 = BOARD_PIN_SD_D0;
    slot.d3 = BOARD_PIN_SD_D3; /* kept high so the card does not fall into SPI mode */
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
