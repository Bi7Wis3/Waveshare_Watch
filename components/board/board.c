/* I2C bus, AXP2101 power chip, PCF85063A clock chip and the two side buttons. */
#include "board.h"
#include "board_priv.h"

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_sleep.h"

static const char *TAG = "board";

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_pmu;
static i2c_master_dev_handle_t s_rtc;

i2c_master_bus_handle_t board_i2c_bus(void)
{
    return s_bus;
}

static esp_err_t reg_read(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t *data, size_t len)
{
    return i2c_master_transmit_receive(dev, &reg, 1, data, len, 100);
}

static esp_err_t reg_write(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t value)
{
    const uint8_t buf[2] = {reg, value};
    return i2c_master_transmit(dev, buf, sizeof(buf), 100);
}

static esp_err_t add_device(uint8_t address, i2c_master_dev_handle_t *dev)
{
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = address,
        .scl_speed_hz = BOARD_I2C_HZ,
    };
    return i2c_master_bus_add_device(s_bus, &cfg, dev);
}

/* ---- AXP2101 power chip ------------------------------------------------ */

#define PMU_REG_STATUS1 0x00    /* bit 5: USB power good, bit 3: battery present */
#define PMU_REG_STATUS2 0x01    /* bits 6:5: 1 = charging, 2 = discharging */
#define PMU_REG_COMMON_CFG 0x10 /* bit 0: power off */
#define PMU_REG_ADC_ENABLE 0x30 /* bit 0: battery voltage */
#define PMU_REG_VBAT_H 0x34
#define PMU_REG_LDO_ONOFF 0x90 /* bit 0: ALDO1, bit 1: ALDO2 */
#define PMU_REG_ALDO1_VOLT 0x92
#define PMU_REG_ALDO2_VOLT 0x93
#define PMU_REG_ALDO3_VOLT 0x94
#define PMU_REG_BAT_PERCENT 0xA4
#define PMU_LDO_3V3 0x1C /* 0.5 V + 28 x 0.1 V */
#define PMU_LDO_3V0 0x19
#define PMU_LDO_ALDO3 0x04

static esp_err_t pmu_init(void)
{
    ESP_RETURN_ON_ERROR(add_device(BOARD_ADDR_PMU, &s_pmu), TAG, "pmu device");

    /* ALDO1 feeds the audio chips (unpowered, they hang the I2C bus) and ALDO2 enables the panel supply.
       Boards normally start with both on; switch them on only if they are not. */
    uint8_t ldo = 0;
    ESP_RETURN_ON_ERROR(reg_read(s_pmu, PMU_REG_LDO_ONOFF, &ldo, 1), TAG, "pmu read");
    if ((ldo & 0x03) != 0x03) {
        ESP_LOGW(TAG, "ALDO1/ALDO2 were off (0x%02x), switching them on", ldo);
        reg_write(s_pmu, PMU_REG_ALDO1_VOLT, PMU_LDO_3V3);
        reg_write(s_pmu, PMU_REG_ALDO2_VOLT, PMU_LDO_3V3);
        ESP_RETURN_ON_ERROR(reg_write(s_pmu, PMU_REG_LDO_ONOFF, ldo | 0x03), TAG, "pmu write");
    }

    uint8_t adc = 0;
    if (reg_read(s_pmu, PMU_REG_ADC_ENABLE, &adc, 1) == ESP_OK && !(adc & 0x01)) {
        reg_write(s_pmu, PMU_REG_ADC_ENABLE, adc | 0x01);
    }
    ESP_LOGI(TAG, "AXP2101 ready, LDO register 0x%02x", ldo);
    return ESP_OK;
}

esp_err_t board_power_get_status(board_power_status_t *status)
{
    *status = (board_power_status_t){.percent = -1, .millivolts = -1};
    uint8_t st[2];
    ESP_RETURN_ON_ERROR(reg_read(s_pmu, PMU_REG_STATUS1, st, 2), TAG, "pmu status");
    status->usb_power = st[0] & 0x20;
    status->battery_present = st[0] & 0x08;
    status->charging = ((st[1] >> 5) & 0x03) == 1;
    if (status->battery_present) {
        uint8_t pct, v[2];
        if (reg_read(s_pmu, PMU_REG_BAT_PERCENT, &pct, 1) == ESP_OK && pct <= 100) {
            status->percent = pct;
        }
        if (reg_read(s_pmu, PMU_REG_VBAT_H, v, 2) == ESP_OK) {
            status->millivolts = ((v[0] & 0x3F) << 8) | v[1];
        }
    }
    return ESP_OK;
}

void board_power_off(void)
{
    uint8_t cfg = 0;
    if (reg_read(s_pmu, PMU_REG_COMMON_CFG, &cfg, 1) == ESP_OK) {
        reg_write(s_pmu, PMU_REG_COMMON_CFG, cfg | 0x01);
    }
}

/* The motor's supply rail is only switched on while it runs. */
void board_vibrate(bool on)
{
    uint8_t ldo = 0;
    if (reg_read(s_pmu, PMU_REG_LDO_ONOFF, &ldo, 1) != ESP_OK) {
        return;
    }
    if (on) {
        reg_write(s_pmu, PMU_REG_ALDO3_VOLT, PMU_LDO_3V0);
        reg_write(s_pmu, PMU_REG_LDO_ONOFF, ldo | PMU_LDO_ALDO3);
        gpio_set_level(BOARD_PIN_MOTOR, 1);
    } else {
        gpio_set_level(BOARD_PIN_MOTOR, 0);
        reg_write(s_pmu, PMU_REG_LDO_ONOFF, ldo & ~PMU_LDO_ALDO3);
    }
}

/* ---- PCF85063A clock chip ---------------------------------------------- */

#define RTC_REG_SECONDS 0x04 /* bit 7: oscillator stopped, the time is not reliable */

static uint8_t bcd2dec(uint8_t v)
{
    return (v >> 4) * 10 + (v & 0x0F);
}

static uint8_t dec2bcd(int v)
{
    return ((v / 10) << 4) | (v % 10);
}

esp_err_t board_rtc_get(struct tm *utc, bool *valid)
{
    uint8_t r[7];
    ESP_RETURN_ON_ERROR(reg_read(s_rtc, RTC_REG_SECONDS, r, sizeof(r)), TAG, "rtc read");
    *utc = (struct tm){
        .tm_sec = bcd2dec(r[0] & 0x7F),
        .tm_min = bcd2dec(r[1] & 0x7F),
        .tm_hour = bcd2dec(r[2] & 0x3F),
        .tm_mday = bcd2dec(r[3] & 0x3F),
        .tm_wday = r[4] & 0x07,
        .tm_mon = bcd2dec(r[5] & 0x1F) - 1,
        /* The chip counts years 00-99 and treats those divisible by 4 as leap years, so the base must be 2000. */
        .tm_year = bcd2dec(r[6]) + 100,
    };
    if (valid) {
        *valid = !(r[0] & 0x80);
    }
    return ESP_OK;
}

esp_err_t board_rtc_set(const struct tm *utc)
{
    const uint8_t buf[8] = {
        RTC_REG_SECONDS,
        dec2bcd(utc->tm_sec), /* also clears the oscillator-stopped flag */
        dec2bcd(utc->tm_min),
        dec2bcd(utc->tm_hour),
        dec2bcd(utc->tm_mday),
        utc->tm_wday & 0x07,
        dec2bcd(utc->tm_mon + 1),
        dec2bcd(utc->tm_year % 100),
    };
    return i2c_master_transmit(s_rtc, buf, sizeof(buf), 100);
}

/* ---- Buttons ----------------------------------------------------------- */

bool board_button_pressed(board_button_t button)
{
    switch (button) {
    case BOARD_BUTTON_BOOT:
        return gpio_get_level(BOARD_PIN_BTN_BOOT) == 0;
    case BOARD_BUTTON_PWR:
        return gpio_get_level(BOARD_PIN_BTN_PWR) == 1;
    default:
        return false;
    }
}

/* ---- Sleep ------------------------------------------------------------- */

board_wake_t board_light_sleep(uint32_t max_ms)
{
    /* Waking by pin works on levels, and arming it replaces the pin's interrupt type. The touch line normally
       interrupts on its falling edge, so that is switched off here and restored afterwards. */
    gpio_intr_disable(BOARD_PIN_TOUCH_INT);
    gpio_wakeup_enable(BOARD_PIN_TOUCH_INT, GPIO_INTR_LOW_LEVEL);
    gpio_wakeup_enable(BOARD_PIN_BTN_BOOT, GPIO_INTR_LOW_LEVEL);
    gpio_wakeup_enable(BOARD_PIN_BTN_PWR, GPIO_INTR_HIGH_LEVEL);
    esp_sleep_enable_gpio_wakeup();
    esp_sleep_enable_timer_wakeup((uint64_t)max_ms * 1000);

    esp_light_sleep_start();

    esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
    bool button = board_button_pressed(BOARD_BUTTON_BOOT) || board_button_pressed(BOARD_BUTTON_PWR);
    gpio_wakeup_disable(BOARD_PIN_TOUCH_INT);
    gpio_wakeup_disable(BOARD_PIN_BTN_BOOT);
    gpio_wakeup_disable(BOARD_PIN_BTN_PWR);
    gpio_set_intr_type(BOARD_PIN_TOUCH_INT, GPIO_INTR_NEGEDGE);
    gpio_intr_enable(BOARD_PIN_TOUCH_INT);

    if (cause == ESP_SLEEP_WAKEUP_TIMER) {
        return BOARD_WAKE_TIMER;
    }
    return button ? BOARD_WAKE_BUTTON : BOARD_WAKE_TOUCH;
}

/* ---- Bring-up ---------------------------------------------------------- */

int board_i2c_scan(uint8_t *addresses, int max)
{
    int n = 0;
    for (uint8_t a = 0x08; a < 0x78 && n < max; a++) {
        if (i2c_master_probe(s_bus, a, 50) == ESP_OK) {
            addresses[n++] = a;
        }
    }
    return n;
}

esp_err_t board_init(void)
{
    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = BOARD_PIN_I2C_SDA,
        .scl_io_num = BOARD_PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &s_bus), TAG, "i2c bus");
    ESP_RETURN_ON_ERROR(pmu_init(), TAG, "pmu");
    ESP_RETURN_ON_ERROR(add_device(BOARD_ADDR_RTC, &s_rtc), TAG, "rtc device");

    if (board_imu_init() != ESP_OK) {
        ESP_LOGW(TAG, "motion sensor unavailable");
    }

    /* Some boards lack the external pull-up on the PWR button line, so both buttons use the internal one. */
    const gpio_config_t btn_cfg = {
        .pin_bit_mask = (1ULL << BOARD_PIN_BTN_BOOT) | (1ULL << BOARD_PIN_BTN_PWR),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&btn_cfg), TAG, "buttons");

    const gpio_config_t motor_cfg = {
        .pin_bit_mask = 1ULL << BOARD_PIN_MOTOR,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_set_level(BOARD_PIN_MOTOR, 0);
    return gpio_config(&motor_cfg);
}
