#include "fg.h"
#include <expansion/expansion.h>
#include <toolbox/version.h>

/* snprintf into the next free line (vsnprintf is not exported to external apps) */
#define fg_diag_line(diag, is_warning, ...)                                                \
    do {                                                                                   \
        if((diag)->count < FG_DIAG_LINES) {                                                \
            snprintf((diag)->text[(diag)->count], sizeof((diag)->text[0]), __VA_ARGS__);   \
            (diag)->warn[(diag)->count] = (is_warning);                                    \
            (diag)->count++;                                                               \
        }                                                                                  \
    } while(0)

void fg_diag_run(FgDiag* diag, Storage* storage, FgRadio* radio) {
    diag->count = 0;

    uint8_t charge = furi_hal_power_get_pct();
    fg_diag_line(
        diag,
        charge < 20,
        "Battery %u%%%s",
        charge,
        furi_hal_power_is_charging() ? " charging" : "");
    uint8_t health = furi_hal_power_get_bat_health_pct();
    fg_diag_line(diag, health < 70, "Batt health %u%%", health);
    int millivolts = (int)(furi_hal_power_get_battery_voltage(FuriHalPowerICFuelGauge) * 1000);
    fg_diag_line(diag, false, "Voltage %d.%02dV", millivolts / 1000, (millivolts % 1000) / 10);
    int temp = (int)furi_hal_power_get_battery_temperature(FuriHalPowerICFuelGauge);
    fg_diag_line(diag, temp > 45, "Batt temp %dC", temp);
    fg_diag_line(diag, false, "USB %s", furi_hal_power_get_usb_voltage() > 4.0f ? "in" : "none");

    uint64_t total = 0, free_space = 0;
    if(storage_sd_status(storage) == FSE_OK &&
       storage_common_fs_info(storage, STORAGE_EXT_PATH_PREFIX, &total, &free_space) == FSE_OK) {
        fg_diag_line(diag, false, "SD free %lu MB", (uint32_t)(free_space / (1024 * 1024)));
    } else {
        fg_diag_line(diag, true, "SD card missing");
    }
    fg_diag_line(diag, false, "Free RAM %u KB", (unsigned)(memmgr_get_free_heap() / 1024));

    const Version* version = furi_hal_version_get_firmware_version();
    fg_diag_line(diag, false, "FW %s", version_get_version(version));
    fg_diag_line(diag, false, "Region %s", furi_hal_region_get_name());

    bool internal = fg_radio_valid(radio, 433920000);
    fg_diag_line(diag, !internal, "CC1101 int %s", internal ? "OK" : "FAIL");
    fg_diag_line(
        diag, false, "CC1101 ext %s", fg_radio_external_connected(radio) ? "found" : "none");

    Expansion* expansion = furi_record_open(RECORD_EXPANSION);
    fg_diag_line(
        diag, false, "Expansion %s", expansion_is_connected(expansion) ? "connected" : "none");
    furi_record_close(RECORD_EXPANSION);

    /* Address probe only: nothing is written to the devices */
    uint8_t found = 0;
    uint8_t first = 0;
    furi_hal_i2c_acquire(&furi_hal_i2c_handle_external);
    for(uint8_t address = 0x08; address < 0x78; address++) {
        if(furi_hal_i2c_is_device_ready(&furi_hal_i2c_handle_external, address << 1, 2)) {
            if(!found) first = address;
            found++;
        }
    }
    furi_hal_i2c_release(&furi_hal_i2c_handle_external);
    if(found) {
        fg_diag_line(diag, false, "I2C %u dev, 1st 0x%02X", found, first);
    } else {
        fg_diag_line(diag, false, "I2C (pins 15/16) none");
    }
}
