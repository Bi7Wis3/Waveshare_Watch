/*
 * QMI8658 motion sensor (I2C 0x6B): a 3-axis accelerometer and 3-axis gyroscope (no magnetometer).
 * We run its built-in pedometer in hardware and read the step count; the accelerometer and gyroscope are
 * read on demand for the sensor page. Register details: QST QMI8658A datasheet Rev A.
 */
#include "board.h"
#include "board_priv.h"

#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "imu";

static i2c_master_dev_handle_t s_imu;
static bool s_present;

#define REG_WHO_AM_I 0x00
#define REG_CTRL1 0x02
#define REG_CTRL2 0x03 /* accel: scale + rate */
#define REG_CTRL3 0x04 /* gyro: scale + rate */
#define REG_CTRL7 0x08 /* enable accel (bit0) / gyro (bit1) */
#define REG_CTRL8 0x09 /* motion-engine enables, incl. pedometer (bit4) */
#define REG_CTRL9 0x0A /* command register */
#define REG_CAL1_L 0x0B
#define REG_STATUSINT 0x2D
#define REG_AX_L 0x35 /* accel/gyro output, 12 bytes from here */
#define REG_TEMP_L 0x33
#define REG_STEP_L 0x5A
#define REG_RESET 0x60

#define WHO_AM_I_VALUE 0x05
#define CMD_ACK 0x00
#define CMD_CONFIGURE_PEDOMETER 0x0D

/* Full scales we select below. */
#define ACCEL_FS_G 8     /* CTRL2 = 0x27: +-8 g */
#define GYRO_FS_DPS 512  /* CTRL3 = 0x57: +-512 dps */
#define ACCEL_LSB_PER_G (32768 / ACCEL_FS_G)
#define GYRO_LSB_PER_DPS (32768 / GYRO_FS_DPS)

static esp_err_t rd(uint8_t reg, uint8_t *data, size_t len)
{
    return i2c_master_transmit_receive(s_imu, &reg, 1, data, len, 100);
}

static esp_err_t wr(uint8_t reg, uint8_t value)
{
    const uint8_t buf[2] = {reg, value};
    return i2c_master_transmit(s_imu, buf, sizeof(buf), 100);
}

/* The CTRL9 command handshake: load any parameters first, send the command, wait for the done flag, ack it. */
static esp_err_t ctrl9(uint8_t cmd)
{
    ESP_RETURN_ON_ERROR(wr(REG_CTRL9, cmd), TAG, "ctrl9 cmd");
    uint8_t st = 0;
    for (int i = 0; i < 50; i++) {
        if (rd(REG_STATUSINT, &st, 1) == ESP_OK && (st & 0x80)) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    ESP_RETURN_ON_ERROR(wr(REG_CTRL9, CMD_ACK), TAG, "ctrl9 ack");
    return ESP_OK;
}

static esp_err_t pedometer_configure(void)
{
    /* Datasheet watch-placement values at ~50 Hz. Split across two writes, tagged in CAL4_H. */
    const uint8_t call1[8] = {0x32, 0x00, 0xCC, 0x00, 0x66, 0x00, 0x00, 0x01};
    const uint8_t call2[8] = {0xC8, 0x00, 0x14, 0x0A, 0x00, 0x04, 0x00, 0x02};
    for (int i = 0; i < 8; i++) {
        ESP_RETURN_ON_ERROR(wr(REG_CAL1_L + i, call1[i]), TAG, "ped cal1");
    }
    ESP_RETURN_ON_ERROR(ctrl9(CMD_CONFIGURE_PEDOMETER), TAG, "ped cfg1");
    for (int i = 0; i < 8; i++) {
        ESP_RETURN_ON_ERROR(wr(REG_CAL1_L + i, call2[i]), TAG, "ped cal2");
    }
    ESP_RETURN_ON_ERROR(ctrl9(CMD_CONFIGURE_PEDOMETER), TAG, "ped cfg2");
    return ESP_OK;
}

esp_err_t board_imu_init(void)
{
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = BOARD_ADDR_IMU,
        .scl_speed_hz = BOARD_I2C_HZ,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(board_i2c_bus(), &cfg, &s_imu), TAG, "imu device");

    uint8_t who = 0;
    if (rd(REG_WHO_AM_I, &who, 1) != ESP_OK || who != WHO_AM_I_VALUE) {
        ESP_LOGW(TAG, "QMI8658 not found (WHO_AM_I=0x%02x)", who);
        return ESP_ERR_NOT_FOUND;
    }

    wr(REG_RESET, 0xB0);
    vTaskDelay(pdMS_TO_TICKS(15));

    wr(REG_CTRL1, 0x40); /* auto-increment address on reads, little-endian output */
    /* Sensors must be off while the pedometer is configured. */
    wr(REG_CTRL7, 0x00);
    wr(REG_CTRL2, 0x27); /* accel +-8 g, ~56 Hz */
    wr(REG_CTRL3, 0x57); /* gyro +-512 dps, ~56 Hz */

    if (pedometer_configure() == ESP_OK) {
        uint8_t ctrl8 = 0;
        rd(REG_CTRL8, &ctrl8, 1);
        wr(REG_CTRL8, ctrl8 | 0x10); /* pedometer engine on */
    }
    wr(REG_CTRL7, 0x03); /* accelerometer and gyroscope on */

    s_present = true;
    ESP_LOGI(TAG, "QMI8658 ready");
    return ESP_OK;
}

bool board_imu_present(void)
{
    return s_present;
}

static int16_t le16(const uint8_t *p)
{
    return (int16_t)(p[0] | (p[1] << 8));
}

esp_err_t board_imu_read(board_imu_data_t *out)
{
    if (!s_present) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t raw[12];
    ESP_RETURN_ON_ERROR(rd(REG_AX_L, raw, sizeof(raw)), TAG, "imu read");
    out->accel_g[0] = le16(raw + 0) / (float)ACCEL_LSB_PER_G;
    out->accel_g[1] = le16(raw + 2) / (float)ACCEL_LSB_PER_G;
    out->accel_g[2] = le16(raw + 4) / (float)ACCEL_LSB_PER_G;
    out->gyro_dps[0] = le16(raw + 6) / (float)GYRO_LSB_PER_DPS;
    out->gyro_dps[1] = le16(raw + 8) / (float)GYRO_LSB_PER_DPS;
    out->gyro_dps[2] = le16(raw + 10) / (float)GYRO_LSB_PER_DPS;

    uint8_t temp[2];
    if (rd(REG_TEMP_L, temp, 2) == ESP_OK) {
        out->temp_c = (int8_t)temp[1] + temp[0] / 256.0f;
    }
    return ESP_OK;
}

uint32_t board_imu_steps(void)
{
    if (!s_present) {
        return 0;
    }
    uint8_t s[3];
    if (rd(REG_STEP_L, s, 3) != ESP_OK) {
        return 0;
    }
    return (uint32_t)s[0] | ((uint32_t)s[1] << 8) | ((uint32_t)s[2] << 16);
}
