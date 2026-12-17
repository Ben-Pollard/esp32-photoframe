#include "axp2101.h"

#include <stdio.h>

#include "XPowersLib.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

const char *TAG = "axp2101";

static XPowersPMU axp2101;
static i2c_master_dev_handle_t axp_dev_handle = NULL;

static int AXP2101_SLAVE_Read(uint8_t devAddr, uint8_t regAddr, uint8_t *data, uint8_t len)
{
    if (!axp_dev_handle)
        return -1;

    esp_err_t ret =
        i2c_master_transmit_receive(axp_dev_handle, &regAddr, 1, data, len, pdMS_TO_TICKS(100));
    return (ret == ESP_OK) ? 0 : -1;
}

static int AXP2101_SLAVE_Write(uint8_t devAddr, uint8_t regAddr, uint8_t *data, uint8_t len)
{
    if (!axp_dev_handle)
        return -1;

    uint8_t *write_buf = (uint8_t *) malloc(len + 1);
    if (!write_buf)
        return -1;

    write_buf[0] = regAddr;
    memcpy(write_buf + 1, data, len);

    esp_err_t ret = i2c_master_transmit(axp_dev_handle, write_buf, len + 1, pdMS_TO_TICKS(100));
    free(write_buf);

    return (ret == ESP_OK) ? 0 : -1;
}


// REG 67H -- charger safety timers. Defaults per the datasheet are enabled with
// a 12h whole-cycle limit and a 60min pre-charge limit; on expiry the PMU drops
// to "battery safe mode" (10mA trickle) and raises an IRQ, which is the only
// thing that stops a pack that never reaches terminal voltage. We read it back
// rather than assume, and enable it if it is off.
static void charge_timer_config(void)
{
    int v = axp2101.readRegister(0x67);
    if (v < 0) {
        ESP_LOGW("axp2101_init_log", "Could not read charger timer register (0x67)");
        return;
    }

    if ((v & 0x40) == 0) {
        // Safety timer disabled: enable it with the 12h default.
        int fixed = (v | 0x40) & ~0x30;
        fixed |= 0x20;  // 5:4 = 10 -> 12 hours
        if (axp2101.writeRegister(0x67, fixed) == 0) {
            ESP_LOGW("axp2101_init_log",
                     "Charger safety timer was disabled; enabled with 12h limit");
            v = fixed;
        }
    }

    static const int done_hours[4] = {5, 8, 12, 20};
    static const int pre_minutes[4] = {40, 50, 60, 70};
    ESP_LOGI("axp2101_init_log",
             "Charger timers (reg67=0x%02x): cycle %s %dh, pre-charge %s %dmin",
             v, (v & 0x40) ? "enabled" : "DISABLED", done_hours[(v >> 4) & 0x03],
             (v & 0x04) ? "enabled" : "disabled", pre_minutes[v & 0x03]);
}

// Watches how long charging actually lasts. The PMIC timer above is the real
// protection; this exists so a pack that never terminates is visible in the log
// rather than silently sitting at 4.2V until the 12h fallback.
static void charge_watchdog_task(void *arg)
{
    (void) arg;
    int64_t start_us = 0;
    int last_hour = -1;
    bool warned_6h = false;
    bool warned_12h = false;
    bool was_charging = false;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(60000));
        bool charging = axp2101.isCharging();

        // Log the transitions, not just the steady state: the interesting
        // moments are termination (what status did it end in, how long did it
        // take) and recharge (did it start again once the cell sagged).
        if (was_charging && !charging) {
            int hours = start_us ? (int) ((esp_timer_get_time() - start_us) / 3600000000LL) : -1;
            ESP_LOGI("axp2101_chg",
                     "Charging stopped after %dh: status %d, %umV, usb %d",
                     hours, (int) axp2101.getChargerStatus(),
                     (unsigned) axp2101.getBattVoltage(), (int) axp2101.isVbusIn());
        } else if (!was_charging && charging) {
            ESP_LOGI("axp2101_chg", "Charging started: status %d, %umV",
                     (int) axp2101.getChargerStatus(), (unsigned) axp2101.getBattVoltage());
        }
        was_charging = charging;

        if (!charging) {
            start_us = 0;
            last_hour = -1;
            warned_6h = warned_12h = false;
            continue;
        }
        if (start_us == 0) {
            start_us = esp_timer_get_time();
            continue;
        }
        int hours = (int) ((esp_timer_get_time() - start_us) / 3600000000LL);
        if (hours != last_hour) {
            ESP_LOGI("axp2101_chg", "Charging %dh: %umV, status %d", hours,
                     (unsigned) axp2101.getBattVoltage(), (int) axp2101.getChargerStatus());
            last_hour = hours;
        }
        if (hours >= 6 && !warned_6h) {
            ESP_LOGW("axp2101_chg", "Still charging after 6h - check the pack if this repeats");
            warned_6h = true;
        }
        if (hours >= 12 && !warned_12h) {
            ESP_LOGW("axp2101_chg",
                     "Still charging after 12h: the PMIC safety timer should have "
                     "dropped to 10mA. The pack may be unable to reach 4.2V.");
            warned_12h = true;
        }
    }
}

void axp2101_init(i2c_master_bus_handle_t i2c_bus, gpio_num_t irq_pin)
{
    // Wake AXP2101 PMIC by toggling its IRQ pin low for >16ms.
    // After deep sleep with PMIC sleep enabled, the AXP2101's I2C interface
    // is powered down. The IRQ pin wakeup source (REG26H[4]) triggers the
    // PMIC to restore power outputs and re-enable I2C.
    if (irq_pin != GPIO_NUM_NC) {
        gpio_config_t irq_conf = {
            .pin_bit_mask = (1ULL << irq_pin),
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&irq_conf);
        gpio_set_level(irq_pin, 0);
        vTaskDelay(pdMS_TO_TICKS(100));
        gpio_set_level(irq_pin, 1);
        vTaskDelay(pdMS_TO_TICKS(200));
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = AXP2101_SLAVE_ADDRESS,
        .scl_speed_hz = 100000,  // Match stock firmware (xiaozhi-esp32)
    };

    ESP_ERROR_CHECK(i2c_master_bus_add_device(i2c_bus, &dev_cfg, &axp_dev_handle));

    if (axp2101.begin(AXP2101_SLAVE_ADDRESS, AXP2101_SLAVE_Read, AXP2101_SLAVE_Write)) {
        ESP_LOGI(TAG, "Init PMU SUCCESS!");
    } else {
        ESP_LOGE(TAG, "Init PMU FAILED!");
    }
}

// Deprecated
void axp2101_i2c_prot_init(void)
{
    ESP_LOGE(TAG, "axp_i2c_prot_init is deprecated");
}

void axp2101_cmd_init(void)
{
    ///* Battery temperature. The board carries a 10K NTC on TS, and measuring it
    /// is the only cell-level protection available here: there is no protection IC
    /// on the board, and whether the pack has its own PCM cannot be verified. With
    /// TS measurement disabled the AXP2101 ignores temperature entirely and will
    /// hold a degraded cell at 4.2V indefinitely. */
    if (!axp2101.enableTSPinMeasure()) {
        ESP_LOGE("axp2101_init_log", "Failed to enable TS pin (NTC) measurement");
    }
    axp2101.enableTemperatureMeasure();
    int data = axp2101.readRegister(0x26);
    ESP_LOGW("axp2101_init_log", "reg_26:0x%02x", data);
    if (data & 0x01) {
        axp2101.enableWakeup();
        ESP_LOGW("axp2101_init_log", "i2c_wakeup");
    }
    if (data & 0x08) {
        axp2101.wakeupControl(XPOWERS_AXP2101_WAKEUP_PWROK_TO_LOW, false);
        ESP_LOGW("axp2101_init_log",
                 "When setting the wake-up operation, pwrok does not need to be pulled down.");
    }
    if (axp2101.getPowerKeyPressOffTime() != XPOWERS_POWEROFF_4S) {
        axp2101.setPowerKeyPressOffTime(XPOWERS_POWEROFF_4S);
        ESP_LOGW("axp2101_init_log",
                 "Press and hold the pwr button for 4 seconds to shut down the device.");
    }
    if (axp2101.getPowerKeyPressOnTime() != XPOWERS_POWERON_128MS) {
        axp2101.setPowerKeyPressOnTime(XPOWERS_POWERON_128MS);
        ESP_LOGW("axp2101_init_log", "Click PWR to turn on the device.");
    }
    if (axp2101.getChargingLedMode() != XPOWERS_CHG_LED_OFF) {
        axp2101.setChargingLedMode(XPOWERS_CHG_LED_OFF);
        ESP_LOGW("axp2101_init_log", "Disable the CHGLED function.");
    }
    if (axp2101.getChargeTargetVoltage() != XPOWERS_AXP2101_CHG_VOL_4V2) {
        axp2101.setChargeTargetVoltage(XPOWERS_AXP2101_CHG_VOL_4V2);
        ESP_LOGW("axp2101_init_log", "Set the full charge voltage of the battery to 4.2V.");
    }
    // Set VBUS input current limit to 500mA to prevent overload when USB connected
    // This limits total current draw from USB port (system + charging)
    if (axp2101.getVbusCurrentLimit() != XPOWERS_AXP2101_VBUS_CUR_LIM_500MA) {
        axp2101.setVbusCurrentLimit(XPOWERS_AXP2101_VBUS_CUR_LIM_500MA);
        ESP_LOGW("axp2101_init_log", "Set VBUS input current limit to 500mA");
    }
    // Set charging current to 500mA for 1500mAh battery (0.33C rate - safe and prevents crashes)
    // Lower charging current reduces stress on power rails during e-paper refresh
    if (axp2101.getChargerConstantCurr() != XPOWERS_AXP2101_CHG_CUR_500MA) {
        axp2101.setChargerConstantCurr(XPOWERS_AXP2101_CHG_CUR_500MA);
        ESP_LOGW("axp2101_init_log", "Set charging current to 500mA (0.33C for 1500mAh battery)");
    }
    if (axp2101.getButtonBatteryVoltage() != 3300) {
        axp2101.setButtonBatteryChargeVoltage(3300);
        ESP_LOGW("axp2101_init_log", "Set Button Battery charge voltage");
    }
    if (axp2101.isEnableButtonBatteryCharge() == 0) {
        axp2101.enableButtonBatteryCharge();
        ESP_LOGW("axp2101_init_log", "Enable Button Battery charge");
    }

    charge_timer_config();
    xTaskCreate(charge_watchdog_task, "chg_watch", 3072, NULL, 3, NULL);

    // One line per boot: enough to tell whether TS is measuring plausibly and
    // whether charging is actually proceeding. Recurring charge state is
    // available from GET /api/battery.
    ESP_LOGI("axp2101_init_log",
             "Power telemetry: ts_raw=%u die=%.1fC chg_status=%d vbat=%umV charging=%d",
             (unsigned) axp2101.getTsTemperature(), axp2101.getTemperature(),
             (int) axp2101.getChargerStatus(), (unsigned) axp2101.getBattVoltage(),
             (int) axp2101.isCharging());
    if (axp2101.getDC1Voltage() != 3300) {
        axp2101.setDC1Voltage(3300);
        ESP_LOGW("axp2101_init_log", "Set DCDC1 to output 3V3");
    }
    if (axp2101.getALDO3Voltage() != 3300) {
        axp2101.setALDO3Voltage(3300);
        ESP_LOGW("axp2101_init_log", "Set ALDO3 to output 3V3");
    }
    if (axp2101.getALDO4Voltage() != 3300) {
        axp2101.setALDO4Voltage(3300);
        ESP_LOGW("axp2101_init_log", "Set ALDO4 to output 3V3");
    }
    // Charger settings (match stock firmware)
    axp2101.setPrechargeCurr(XPOWERS_AXP2101_PRECHARGE_50MA);
    axp2101.setChargerTerminationCurr(XPOWERS_AXP2101_CHG_ITERM_25MA);
    // Enable battery voltage measurement and detection (disabled during sleep)
    uint8_t reg = axp2101.readRegister(0x30);
    if (!(reg & 0x01)) {
        axp2101.enableBattVoltageMeasure();
        ESP_LOGW("axp2101_init_log", "Enable battery voltage measure");
    }
    reg = axp2101.readRegister(0x68);
    if (!(reg & 0x01)) {
        axp2101.enableBattDetection();
        ESP_LOGW("axp2101_init_log", "Enable battery detection");
    }
    // Set system power-down voltage (VOFF) to 2.9V to prevent battery over-discharge
    // Li-ion/LiPo batteries should not be discharged below ~2.8V to prevent damage
    if (axp2101.getSysPowerDownVoltage() != 2900) {
        axp2101.setSysPowerDownVoltage(2900);
        ESP_LOGW("axp2101_init_log", "Set VOFF to 2.9V for battery protection (UVLO)");
    }
}

void axp2101_basic_sleep_start(void)
{
    /*Disable interrupts and clear interrupt flag bits*/
    axp2101.disableIRQ(XPOWERS_AXP2101_ALL_IRQ);
    axp2101.clearIrqStatus();
    /*Log output*/
    int power_value = axp2101.readRegister(0x26);
    ESP_LOGW("axp2101_log", "reg_26:0x%02x", power_value);
    /*The power setting after waking up is the same as that before going to sleep.*/
    if (!(power_value & 0x04)) {
        axp2101.wakeupControl(XPOWERS_AXP2101_WAKEUP_DC_DLO_SELECT, true);
        ESP_LOGW("axp2101_log",
                 "The power setting after waking up is the same as that before going to sleep.");
    }
    /*When setting the wake-up operation, pwrok does not need to be pulled down.*/
    if ((power_value & 0x08)) {
        axp2101.wakeupControl(XPOWERS_AXP2101_WAKEUP_PWROK_TO_LOW, false);
        ESP_LOGW("axp2101_log",
                 "When setting the wake-up operation, pwrok does not need to be pulled down.");
    }
    /*Set the wake-up source, the interrupt pin of axp2101*/
    if (!(power_value & 0x10)) {
        axp2101.wakeupControl(XPOWERS_AXP2101_WAKEUP_IRQ_PIN_TO_LOW, true);
        ESP_LOGW("axp2101_log", "Set the wake-up source, the interrupt pin of axp2101");
    }
    // Disable battery measurement before sleep (match stock firmware)
    uint8_t reg = axp2101.readRegister(0x30);
    if (reg & 0x01) {
        axp2101.disableBattVoltageMeasure();
    }
    reg = axp2101.readRegister(0x68);
    if (reg & 0x01) {
        axp2101.disableBattDetection();
    }

    /*Enable entering sleep mode*/
    axp2101.enableSleep();
    /*Log output*/
    power_value = axp2101.readRegister(0x26);
    ESP_LOGW("axp2101_log", "reg_26:0x%02x", power_value);

    /*Disable the relevant power supply*/
    axp2101.disableDC2();
    axp2101.disableDC3();
    axp2101.disableDC4();
    axp2101.disableDC5();
    axp2101.disableALDO1();
    axp2101.disableALDO2();
    axp2101.disableBLDO1();
    axp2101.disableBLDO2();
    axp2101.disableCPUSLDO();
    axp2101.disableDLDO1();
    axp2101.disableDLDO2();
    axp2101.disableALDO4();
    axp2101.disableALDO3();
}

void state_axp2101_task(void *arg)
{
    for (;;) {
        // ESP_LOGI(TAG, "Power Temperature: %.2f°C", axp2101.getTemperature());

        ESP_LOGI(TAG, "isCharging: %s", axp2101.isCharging() ? "YES" : "NO");

        ESP_LOGI(TAG, "isDischarge: %s", axp2101.isDischarge() ? "YES" : "NO");

        ESP_LOGI(TAG, "isStandby: %s", axp2101.isStandby() ? "YES" : "NO");

        ESP_LOGI(TAG, "isVbusIn: %s", axp2101.isVbusIn() ? "YES" : "NO");

        ESP_LOGI(TAG, "isVbusGood: %s", axp2101.isVbusGood() ? "YES" : "NO");

        uint8_t charge_status = axp2101.getChargerStatus();
        if (charge_status == XPOWERS_AXP2101_CHG_TRI_STATE) {
            ESP_LOGI(TAG, "Charger Status: tri_charge");
        } else if (charge_status == XPOWERS_AXP2101_CHG_PRE_STATE) {
            ESP_LOGI(TAG, "Charger Status: pre_charge");
        } else if (charge_status == XPOWERS_AXP2101_CHG_CC_STATE) {
            ESP_LOGI(TAG, "Charger Status: constant charge");
        } else if (charge_status == XPOWERS_AXP2101_CHG_CV_STATE) {
            ESP_LOGI(TAG, "Charger Status: constant voltage");
        } else if (charge_status == XPOWERS_AXP2101_CHG_DONE_STATE) {
            ESP_LOGI(TAG, "Charger Status: charge done");
        } else if (charge_status == XPOWERS_AXP2101_CHG_STOP_STATE) {
            ESP_LOGI(TAG, "Charger Status: not charge");
        }

        ESP_LOGI(TAG, "getBattVoltage: %d mV", axp2101.getBattVoltage());

        ESP_LOGI(TAG, "getVbusVoltage: %d mV", axp2101.getVbusVoltage());

        ESP_LOGI(TAG, "getSystemVoltage: %d mV", axp2101.getSystemVoltage());

        if (axp2101.isBatteryConnect()) {
            ESP_LOGI(TAG, "getBatteryPercent: %d %%", axp2101.getBatteryPercent());
        }

        vTaskDelay(pdMS_TO_TICKS(2000));
        ESP_LOGI(TAG, "\n\n");
    }
}

void axp2101_isCharging_task(void *arg)
{
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(20000));
        ESP_LOGI(TAG, "isCharging: %s", axp2101.isCharging() ? "YES" : "NO");
        uint8_t charge_status = axp2101.getChargerStatus();
        if (charge_status == XPOWERS_AXP2101_CHG_TRI_STATE) {
            ESP_LOGI(TAG, "Charger Status: tri_charge");
        } else if (charge_status == XPOWERS_AXP2101_CHG_PRE_STATE) {
            ESP_LOGI(TAG, "Charger Status: pre_charge");
        } else if (charge_status == XPOWERS_AXP2101_CHG_CC_STATE) {
            ESP_LOGI(TAG, "Charger Status: constant charge");
        } else if (charge_status == XPOWERS_AXP2101_CHG_CV_STATE) {
            ESP_LOGI(TAG, "Charger Status: constant voltage");
        } else if (charge_status == XPOWERS_AXP2101_CHG_DONE_STATE) {
            ESP_LOGI(TAG, "Charger Status: charge done");
        } else if (charge_status == XPOWERS_AXP2101_CHG_STOP_STATE) {
            ESP_LOGI(TAG, "Charger Status: not charge");
        }
        ESP_LOGI(TAG, "getBattVoltage: %d mV", axp2101.getBattVoltage());
    }
}

int axp2101_get_battery_percent(void)
{
    if (axp2101.isBatteryConnect()) {
        return axp2101.getBatteryPercent();
    }
    return -1;
}

int axp2101_get_battery_voltage(void)
{
    return axp2101.getBattVoltage();
}

bool axp2101_is_charging(void)
{
    return axp2101.isCharging();
}

bool axp2101_is_charge_done(void)
{
    // CHG_DONE means the charger terminated normally with the battery at its
    // target voltage -- distinct from "not charging" (cable absent, fault, or
    // TS suspend).
    return axp2101.getChargerStatus() == XPOWERS_AXP2101_CHG_DONE_STATE;
}

bool axp2101_is_battery_connected(void)
{
    return axp2101.isBatteryConnect();
}

// Cache USB connection status to reduce I2C polling frequency.
// The AXP2101 can intermittently NACK status register reads,
// and polling every second generates excessive warning logs.
static bool cached_usb_connected = false;
static int64_t last_usb_check_time = 0;
#define USB_CHECK_INTERVAL_US (5 * 1000 * 1000)  // 5 seconds

bool axp2101_is_usb_connected(void)
{
    int64_t now = esp_timer_get_time();
    if (now - last_usb_check_time >= USB_CHECK_INTERVAL_US) {
        last_usb_check_time = now;
        cached_usb_connected = axp2101.isVbusIn();
    }
    return cached_usb_connected;
}

void axp2101_shutdown(void)
{
    ESP_LOGI(TAG, "Triggering hard power-off via AXP2101");
    axp2101.shutdown();
}
