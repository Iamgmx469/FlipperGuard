/* Receive-only wrapper around the internal CC1101. Nothing here transmits. */
#include "fg.h"
#include <lib/subghz/devices/devices.h>
#include <lib/subghz/devices/cc1101_int/cc1101_int_interconnect.h>

#define FG_SETTLE_MS 3
#define FG_EXT_NAME  "cc1101_ext"

const uint32_t fg_frequencies[FG_FREQ_COUNT] = {
    300000000,
    303875000,
    310000000,
    315000000,
    318000000,
    390000000,
    418000000,
    433075000,
    433420000,
    433920000,
    434420000,
    434775000,
    438900000,
    868350000,
    868950000,
    915000000,
};

struct FgRadio {
    const SubGhzDevice* device;
    bool active;
};

FgRadio* fg_radio_alloc(void) {
    FgRadio* radio = malloc(sizeof(FgRadio));
    subghz_devices_init();
    radio->device = subghz_devices_get_by_name(SUBGHZ_DEVICE_CC1101_INT_NAME);
    radio->active = false;
    return radio;
}

void fg_radio_free(FgRadio* radio) {
    fg_radio_stop(radio);
    subghz_devices_deinit();
    free(radio);
}

bool fg_radio_start(FgRadio* radio) {
    if(radio->active) return true;
    if(!radio->device || !subghz_devices_begin(radio->device)) return false;
    subghz_devices_reset(radio->device);
    subghz_devices_idle(radio->device);
    subghz_devices_load_preset(radio->device, FuriHalSubGhzPresetOok650Async, NULL);
    radio->active = true;
    return true;
}

void fg_radio_stop(FgRadio* radio) {
    if(!radio->active) return;
    subghz_devices_idle(radio->device);
    subghz_devices_sleep(radio->device);
    subghz_devices_end(radio->device);
    radio->active = false;
}

bool fg_radio_valid(FgRadio* radio, uint32_t frequency) {
    return radio->device && subghz_devices_is_frequency_valid(radio->device, frequency);
}

int fg_radio_measure(FgRadio* radio, uint32_t frequency) {
    furi_check(radio->active);
    subghz_devices_idle(radio->device);
    subghz_devices_set_frequency(radio->device, frequency);
    subghz_devices_set_rx(radio->device);
    furi_delay_ms(FG_SETTLE_MS);
    return (int)subghz_devices_get_rssi(radio->device);
}

/* Briefly powers the 5V pin to see whether an external CC1101 module answers. */
bool fg_radio_external_connected(FgRadio* radio) {
    UNUSED(radio);
    bool was_on = furi_hal_power_is_otg_enabled();
    if(!was_on) {
        furi_hal_power_enable_otg();
        furi_delay_ms(20);
    }
    const SubGhzDevice* device = subghz_devices_get_by_name(FG_EXT_NAME);
    bool connected = device && subghz_devices_is_connect(device);
    if(!was_on) furi_hal_power_disable_otg();
    return connected;
}
