/* Sub-GHz RSSI sweep and protocol-aware static-signal capture. */
#include "fg.h"
#include <string.h>
#include <lib/subghz/devices/devices.h>
#include <lib/subghz/devices/cc1101_int/cc1101_int_interconnect.h>
#include <lib/subghz/receiver.h>
#include <lib/subghz/environment.h>
#include <lib/subghz/subghz_protocol_registry.h>
#include <lib/subghz/protocols/base.h>
#include <lib/subghz/protocols/raw.h>
#include <limits.h>
#include <lib/subghz/transmitter.h>
#include <lib/flipper_format/flipper_format.h>
#include <lib/toolbox/level_duration.h>
#include <lib/toolbox/stream/stream.h>

#define FG_SETTLE_MS 3
#define FG_CAPTURE_MS 120
#define FG_RAW_MAX_SAMPLES 2048
#define FG_RAW_MIN_SAMPLES 24
#define FG_RAW_MIN_RSSI (-95)
#define FG_EXT_NAME  "cc1101_ext"
#define FG_SUBGHZ_DIR EXT_PATH("subghz")

typedef struct {
    volatile bool overrun;
    FuriStreamBuffer* stream;
    int32_t raw_data[FG_RAW_MAX_SAMPLES];
    uint16_t raw_count;
    bool raw_overflow;
    bool dynamic_detected;
} FgRadioRxContext;

typedef struct {
    const int32_t* samples;
    uint16_t count;
    uint16_t index;
} FgRawTxContext;

/* Called by the CC1101 DMA refill path: keep this ISR callback allocation-,
 * storage-, logging- and blocking-free. */
static LevelDuration fg_radio_raw_tx_yield(void* context) {
    FgRawTxContext* raw = context;
    if(raw->index >= raw->count) return level_duration_reset();
    int32_t sample = raw->samples[raw->index++];
    uint32_t duration = sample < 0 ? (uint32_t)(-(int64_t)sample) : (uint32_t)sample;
    if(!duration) return level_duration_reset();
    return level_duration_make(sample > 0, duration);
}

/* RAW_Data may be split over multiple lines in older FlipperGuard captures. */
static bool fg_radio_raw_load(
    FlipperFormat* format, int32_t* samples, uint16_t capacity, uint16_t* loaded) {
    *loaded = 0;
    if(!flipper_format_rewind(format)) return false;
    while(*loaded < capacity) {
        uint32_t line_count = 0;
        /* get_value_count preserves the stream position; read_int32 advances it
         * past this RAW_Data line, so the next pass finds the next occurrence. */
        if(!flipper_format_get_value_count(format, "RAW_Data", &line_count)) break;
        if(!line_count || line_count > (uint32_t)(capacity - *loaded)) return false;
        if(!flipper_format_read_int32(
               format, "RAW_Data", samples + *loaded, (uint16_t)line_count)) return false;
        *loaded += (uint16_t)line_count;
    }
    if(*loaded < FG_RAW_MIN_SAMPLES) return false;

    /* The HAL encodes durations in a 30-bit field and expects alternating
     * edges. Reject malformed files before they reach the DMA callback. */
    const uint32_t max_duration = (1U << 30) - 1U;
    for(uint16_t i = 0; i < *loaded; i++) {
        int32_t sample = samples[i];
        if(sample == 0) return false;
        uint32_t duration = sample < 0 ?
            (uint32_t)(-(int64_t)sample) : (uint32_t)sample;
        if(duration > max_duration) return false;
        if(i > 0 && ((samples[i - 1] > 0) == (sample > 0))) return false;
    }
    return samples[0] > 0;
}

struct FgRadio {
    const SubGhzDevice* device;
    bool active;
    bool rx_active;
    Storage* storage;
    FgModel* model;
    FuriMutex* mutex;
    SubGhzEnvironment* environment;
    SubGhzReceiver* receiver;
    FgRadioRxContext rx;
    uint32_t current_frequency;
    uint32_t last_saved_frequency;
    uint32_t last_saved_hash;
    uint32_t last_saved_tick;
    uint32_t save_index;
    char last_saved_path[96];
    char last_saved_protocol[32];
};

const uint32_t fg_frequencies[FG_FREQ_COUNT] = {
    300000000, 303875000, 310000000, 315000000,
    318000000, 390000000, 418000000, 433075000,
    433420000, 433920000, 434420000, 434775000,
    438900000, 868350000, 868950000, 915000000,
};

static void fg_radio_rx_callback(bool level, uint32_t duration, void* context) {
    FgRadioRxContext* rx = context;
    LevelDuration item = level_duration_make(level, duration);
    if(rx->overrun) {
        rx->overrun = false;
        item = level_duration_reset();
    }
    if(furi_stream_buffer_send(rx->stream, &item, sizeof(item), 0) != sizeof(item)) {
        rx->overrun = true;
    }
}


static void fg_radio_raw_append(FgRadio* radio, LevelDuration item) {
    if(level_duration_is_reset(item) || radio->rx.raw_overflow) return;
    bool level = level_duration_get_level(item);
    uint32_t duration = level_duration_get_duration(item);
    if(!duration) return;
    if(!radio->rx.raw_count && !level) return;
    int32_t magnitude = duration > (uint32_t)INT32_MAX ? INT32_MAX : (int32_t)duration;
    int32_t signed_duration = level ? magnitude : -magnitude;
    if(radio->rx.raw_count &&
       ((radio->rx.raw_data[radio->rx.raw_count - 1] > 0) == level)) {
        int64_t merged = (int64_t)radio->rx.raw_data[radio->rx.raw_count - 1] +
                         signed_duration;
        if(merged > INT32_MAX || merged < INT32_MIN) {
            radio->rx.raw_overflow = true;
        } else {
            radio->rx.raw_data[radio->rx.raw_count - 1] = (int32_t)merged;
        }
        return;
    }
    if(radio->rx.raw_count >= FG_RAW_MAX_SAMPLES) {
        radio->rx.raw_overflow = true;
        return;
    }
    radio->rx.raw_data[radio->rx.raw_count++] = signed_duration;
}

static bool fg_radio_save_raw(FgRadio* radio, int rssi) {
    if(rssi < FG_RAW_MIN_RSSI || radio->rx.raw_overflow ||
       radio->rx.raw_count < FG_RAW_MIN_SAMPLES) return false;
    uint32_t hash = 2166136261U;
    for(uint16_t i = 0; i < radio->rx.raw_count; i++) {
        uint32_t value = (uint32_t)radio->rx.raw_data[i];
        hash = (hash ^ value) * 16777619U;
    }
    uint32_t now = furi_get_tick();
    if(radio->last_saved_frequency == radio->current_frequency &&
       radio->last_saved_hash == hash &&
       now - radio->last_saved_tick < furi_ms_to_ticks(2000)) return false;

    DateTime date_time;
    furi_hal_rtc_get_datetime(&date_time);
    char path[96];
    bool opened = false;
    FlipperFormat* format = flipper_format_file_alloc(radio->storage);
    uint32_t version = 1;
    uint32_t frequency = radio->current_frequency;
    uint16_t offset = 0;
    for(uint8_t attempt = 0; attempt < 8 && !opened; attempt++) {
        snprintf(path, sizeof(path),
            FG_SUBGHZ_DIR "/FlipperGuard_RAW_%04u%02u%02u_%02u%02u%02u_%lu.sub",
            date_time.year, date_time.month, date_time.day,
            date_time.hour, date_time.minute, date_time.second,
            (unsigned long)(radio->save_index + attempt));
        opened = flipper_format_file_open_new(format, path);
    }
    bool saved = opened &&
        flipper_format_write_header_cstr(format, "Flipper SubGhz RAW File", version) &&
        flipper_format_write_uint32(format, "Frequency", &frequency, 1) &&
        flipper_format_write_string_cstr(
            format, "Preset", "FuriHalSubGhzPresetOok650Async") &&
        flipper_format_write_string_cstr(format, "Protocol", "RAW");
    while(saved && offset < radio->rx.raw_count) {
        uint16_t count = MIN((uint16_t)512, radio->rx.raw_count - offset);
        saved = flipper_format_write_int32(
            format, "RAW_Data", &radio->rx.raw_data[offset], count);
        offset += count;
    }
    if(opened) flipper_format_file_close(format);
    flipper_format_free(format);
    if(saved) {
        char value[FG_VALUE_LEN];
        char frequency_text[12];
        fg_format_freq(frequency_text, sizeof(frequency_text), frequency);
        snprintf(value, sizeof(value), "RAW %s %up", frequency_text, radio->rx.raw_count);
        radio->save_index++;
        radio->last_saved_frequency = frequency;
        radio->last_saved_hash = hash;
        radio->last_saved_tick = now;
        strlcpy(radio->last_saved_path, path, sizeof(radio->last_saved_path));
        const char* history_protocol = radio->rx.dynamic_detected ? "RAW_LOCKED" : "RAW";
        strlcpy(radio->last_saved_protocol, history_protocol, sizeof(radio->last_saved_protocol));
        furi_mutex_acquire(radio->mutex, FuriWaitForever);
        fg_history_add_subghz(
            radio->storage, radio->model, value, rssi, path, history_protocol, frequency);
        furi_mutex_release(radio->mutex);
    } else if(opened) {
        storage_common_remove(radio->storage, path);
    }
    return saved;
}

static bool fg_radio_save_static(FgRadio* radio, SubGhzProtocolDecoderBase* decoder) {
    if(subghz_protocol_decoder_base_get_type(decoder) != SubGhzProtocolTypeStatic) return false;

    uint8_t hash = subghz_protocol_decoder_base_get_hash_data(decoder);
    uint32_t now = furi_get_tick();
    if(radio->last_saved_frequency == radio->current_frequency &&
       radio->last_saved_hash == hash &&
       now - radio->last_saved_tick < furi_ms_to_ticks(2000)) {
        return false;
    }

    FuriString* description = furi_string_alloc();
    subghz_protocol_decoder_base_get_string(decoder, description);

    DateTime date_time;
    furi_hal_rtc_get_datetime(&date_time);
    char path[96];
    bool opened = false;
    FlipperFormat* format = flipper_format_file_alloc(radio->storage);
    SubGhzRadioPreset preset = {
        .name = furi_string_alloc_set("AM650"),
        .frequency = radio->current_frequency,
        .data = NULL,
        .data_size = 0,
    };

    for(uint8_t attempt = 0; attempt < 8 && !opened; attempt++) {
        snprintf(
            path, sizeof(path),
            FG_SUBGHZ_DIR "/FlipperGuard_%04u%02u%02u_%02u%02u%02u_%lu.sub",
            date_time.year, date_time.month, date_time.day,
            date_time.hour, date_time.minute, date_time.second,
            (unsigned long)(radio->save_index + attempt));
        opened = flipper_format_file_open_new(format, path);
    }

    bool saved = opened &&
        subghz_protocol_decoder_base_serialize(decoder, format, &preset) == SubGhzProtocolStatusOk;
    if(opened) flipper_format_file_close(format);
    flipper_format_free(format);
    furi_string_free(preset.name);
    furi_string_free(description);

    if(saved) {
        strlcpy(radio->last_saved_path, path, sizeof(radio->last_saved_path));
        strlcpy(radio->last_saved_protocol, decoder->protocol->name, sizeof(radio->last_saved_protocol));
        radio->save_index++;
        radio->last_saved_frequency = radio->current_frequency;
        radio->last_saved_hash = hash;
        radio->last_saved_tick = now;
        char value[FG_VALUE_LEN];
        char frequency[12];
        fg_format_freq(frequency, sizeof(frequency), radio->current_frequency);
        snprintf(value, sizeof(value), "%.10s %s MHz", decoder->protocol->name, frequency);
        furi_mutex_acquire(radio->mutex, FuriWaitForever);
        fg_history_add_subghz(
            radio->storage, radio->model, value, 0, path,
            decoder->protocol->name, radio->current_frequency);
        furi_mutex_release(radio->mutex);
    } else if(opened) {
        storage_common_remove(radio->storage, path);
    }
    return saved;
}

static void fg_radio_decoded_callback(
    SubGhzReceiver* receiver,
    SubGhzProtocolDecoderBase* decoder,
    void* context) {
    FgRadio* radio = context;
    if(subghz_protocol_decoder_base_get_type(decoder) != SubGhzProtocolTypeStatic) {
        /* Preserve dynamic-code captures for study, but never enable replay. */
        radio->rx.dynamic_detected = true;
    } else {
        fg_radio_save_static(radio, decoder);
    }
    subghz_receiver_reset(receiver);
}

FgRadio* fg_radio_alloc(Storage* storage, FgModel* model, FuriMutex* mutex) {
    FgRadio* radio = malloc(sizeof(FgRadio));
    furi_check(radio);
    memset(radio, 0, sizeof(FgRadio));
    radio->storage = storage;
    radio->model = model;
    radio->mutex = mutex;
    radio->rx.stream = furi_stream_buffer_alloc(
        sizeof(LevelDuration) * 1024, sizeof(LevelDuration));
    radio->environment = subghz_environment_alloc();
    subghz_environment_set_protocol_registry(
        radio->environment, &subghz_protocol_registry);
    radio->receiver = subghz_receiver_alloc_init(radio->environment);
    subghz_receiver_set_filter(radio->receiver, SubGhzProtocolFlag_Decodable);
    subghz_receiver_set_rx_callback(
        radio->receiver, fg_radio_decoded_callback, radio);
    subghz_devices_init();
    radio->device = subghz_devices_get_by_name(SUBGHZ_DEVICE_CC1101_INT_NAME);
    return radio;
}

void fg_radio_free(FgRadio* radio) {
    fg_radio_stop(radio);
    subghz_devices_deinit();
    subghz_receiver_free(radio->receiver);
    subghz_environment_free(radio->environment);
    furi_stream_buffer_free(radio->rx.stream);
    free(radio);
}

bool fg_radio_start(FgRadio* radio) {
    if(radio->active) return true;
    if(!radio->device || !subghz_devices_begin(radio->device)) return false;
    subghz_devices_reset(radio->device);
    subghz_devices_idle(radio->device);
    subghz_devices_load_preset(radio->device, FuriHalSubGhzPresetOok650Async, NULL);
    radio->active = true;
    storage_common_mkdir(radio->storage, FG_SUBGHZ_DIR);
    return true;
}

void fg_radio_stop(FgRadio* radio) {
    if(!radio->active) return;
    if(radio->rx_active) {
        subghz_devices_stop_async_rx(radio->device);
        radio->rx_active = false;
    }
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
    if(radio->rx_active) {
        subghz_devices_stop_async_rx(radio->device);
        radio->rx_active = false;
    }
    subghz_devices_idle(radio->device);
    radio->current_frequency = subghz_devices_set_frequency(radio->device, frequency);
    subghz_devices_set_rx(radio->device);
    furi_delay_ms(FG_SETTLE_MS);
    int rssi = (int)subghz_devices_get_rssi(radio->device);

    radio->rx.overrun = false;
    radio->rx.raw_count = 0;
    radio->rx.raw_overflow = false;
    radio->rx.dynamic_detected = false;
    subghz_receiver_reset(radio->receiver);
    subghz_devices_start_async_rx(radio->device, fg_radio_rx_callback, &radio->rx);
    radio->rx_active = true;
    /*
     * Drain the edge stream while RX is running. Waiting for the whole capture
     * window before decoding lets the stream buffer overflow on busy signals;
     * the firmware's own Sub-GHz receiver follows this continuous-drain model.
     */
    uint32_t capture_started = furi_get_tick();
    LevelDuration item;
    while(furi_get_tick() - capture_started < furi_ms_to_ticks(FG_CAPTURE_MS)) {
        if(furi_stream_buffer_receive(
               radio->rx.stream, &item, sizeof(item), furi_ms_to_ticks(2)) ==
           sizeof(item)) {
            if(level_duration_is_reset(item)) {
                subghz_receiver_reset(radio->receiver);
            } else {
                fg_radio_raw_append(radio, item);
                subghz_receiver_decode(
                    radio->receiver,
                    level_duration_get_level(item),
                    level_duration_get_duration(item));
            }
        }
    }
    subghz_devices_stop_async_rx(radio->device);
    radio->rx_active = false;
    fg_radio_save_raw(radio, rssi);
    return rssi;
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

bool fg_radio_can_transmit_last(FgRadio* radio) {
    return radio->active && radio->last_saved_path[0] &&
           radio->last_saved_protocol[0] &&
           strcmp(radio->last_saved_protocol, "RAW_LOCKED") != 0 &&
           subghz_devices_is_frequency_valid(radio->device, radio->last_saved_frequency) &&
           furi_hal_subghz_is_tx_allowed(radio->last_saved_frequency);
}

/* Replay static Princeton and standard RAW captures, subject to firmware
 * frequency validation and regional transmit restrictions. */
static bool fg_radio_transmit_saved(
    FgRadio* radio, const char* path, const char* protocol, uint32_t frequency) {
    bool is_raw = protocol && strcmp(protocol, "RAW") == 0;
    bool is_key = protocol && protocol[0] && strcmp(protocol, "RAW_LOCKED") != 0 && !is_raw;
    if(!path || !path[0] || (!is_raw && !is_key) ||
       !subghz_devices_is_frequency_valid(radio->device, frequency) ||
       !furi_hal_subghz_is_tx_allowed(frequency)) return false;
    bool was_active = radio->active;
    if(!was_active && !fg_radio_start(radio)) return false;
    if(radio->rx_active) {
        subghz_devices_stop_async_rx(radio->device);
        radio->rx_active = false;
    }
    FlipperFormat* format = flipper_format_file_alloc(radio->storage);
    bool opened = flipper_format_file_open_existing(format, path);
    SubGhzTransmitter* transmitter = NULL;
    int32_t* raw_samples = is_raw ? malloc(sizeof(int32_t) * FG_RAW_MAX_SAMPLES) : NULL;
    uint16_t raw_count = 0;
    FgRawTxContext raw_tx = {.samples = raw_samples, .count = 0, .index = 0};
    bool sent = false;
    if(opened) {
        FuriString* file_type = furi_string_alloc();
        FuriString* file_preset = furi_string_alloc();
        FuriString* file_protocol = furi_string_alloc();
        uint32_t file_version = 0, file_frequency = 0;
        const char* expected_type = is_raw ? "Flipper SubGhz RAW File" :
                                             "Flipper SubGhz Key File";
        bool metadata_ok =
            flipper_format_read_string(format, "Filetype", file_type) &&
            strcmp(furi_string_get_cstr(file_type), expected_type) == 0 &&
            flipper_format_read_uint32(format, "Version", &file_version, 1) &&
            file_version == 1 &&
            flipper_format_read_uint32(format, "Frequency", &file_frequency, 1) &&
            file_frequency == frequency &&
            flipper_format_read_string(format, "Preset", file_preset) &&
            (strcmp(furi_string_get_cstr(file_preset),
                    "FuriHalSubGhzPresetOok650Async") == 0 ||
             (!is_raw && strcmp(furi_string_get_cstr(file_preset), "AM650") == 0)) &&
            flipper_format_read_string(format, "Protocol", file_protocol) &&
            strcmp(furi_string_get_cstr(file_protocol), protocol) == 0;
        furi_string_free(file_protocol);
        furi_string_free(file_preset);
        furi_string_free(file_type);

        if(metadata_ok && is_raw) {
            metadata_ok = raw_samples &&
                fg_radio_raw_load(format, raw_samples, FG_RAW_MAX_SAMPLES, &raw_count);
            raw_tx.count = raw_count;
        } else if(metadata_ok && is_key) {
            metadata_ok = flipper_format_rewind(format);
            transmitter = metadata_ok ?
                subghz_transmitter_alloc_init(radio->environment, protocol) : NULL;
            metadata_ok = transmitter &&
                subghz_transmitter_deserialize(transmitter, format) ==
                    SubGhzProtocolStatusOk;
        }

        if(metadata_ok && (is_raw || transmitter) &&
           furi_hal_subghz_is_tx_allowed(frequency)) {
            /* Captures currently store the matching OOK650 preset. */
            subghz_devices_reset(radio->device);
            subghz_devices_load_preset(
                radio->device, FuriHalSubGhzPresetOok650Async, NULL);
            uint32_t actual = subghz_devices_set_frequency(radio->device, frequency);
            /* CC1101 frequency synthesizer quantizes in ~397 Hz steps; exact equality
             * rejects ordinary requested frequencies and silently prevents TX. */
            uint32_t frequency_error = actual > frequency ? actual - frequency : frequency - actual;
            if(actual && frequency_error <= 1000U && furi_hal_subghz_is_tx_allowed(actual)) {
                furi_hal_power_suppress_charge_enter();
                if(subghz_devices_set_tx(radio->device)) {
                    bool tx_started = is_raw ?
                        subghz_devices_start_async_tx(
                            radio->device, fg_radio_raw_tx_yield, &raw_tx) :
                        subghz_devices_start_async_tx(
                            radio->device, subghz_transmitter_yield, transmitter);
                    if(tx_started) {
                        uint32_t waited_ms = 0;
                        while(!subghz_devices_is_async_complete_tx(radio->device) &&
                              waited_ms < 15000U) {
                            furi_delay_ms(2);
                            waited_ms += 2;
                        }
                        sent = subghz_devices_is_async_complete_tx(radio->device);
                        subghz_devices_stop_async_tx(radio->device);
                    }
                    if(transmitter) subghz_transmitter_stop(transmitter);
                }
                furi_hal_power_suppress_charge_exit();
            }
        }
    }
    if(transmitter) subghz_transmitter_free(transmitter);
    if(raw_samples) free(raw_samples);
    if(opened) flipper_format_file_close(format);
    flipper_format_free(format);
    subghz_devices_idle(radio->device);
    if(!was_active) fg_radio_stop(radio);
    return sent;
}

bool fg_radio_transmit_last(FgRadio* radio) {
    if(!fg_radio_can_transmit_last(radio)) return false;
    return fg_radio_transmit_saved(
        radio, radio->last_saved_path, radio->last_saved_protocol,
        radio->last_saved_frequency);
}

bool fg_radio_transmit_entry(FgRadio* radio, const FgEntry* entry) {
    if(!entry || entry->kind != FgKindSubGhz || !entry->tx_supported) return false;
    return fg_radio_transmit_saved(
        radio, entry->signal_path, entry->protocol, entry->frequency);
}
