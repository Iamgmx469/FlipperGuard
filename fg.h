#pragma once

#include <furi.h>
#include <furi_hal.h>
#include <gui/gui.h>
#include <input/input.h>
#include <notification/notification_messages.h>
#include <storage/storage.h>

#define FG_FREQ_COUNT   16
#define FG_HISTORY_MAX  48
#define FG_VALUE_LEN    28
#define FG_IR_RAW_MAX_TIMINGS 1024U
#define FG_RSSI_FLOOR   (-100)
#define FG_HOLD_MS      8000

typedef enum {
    FgScreenMenu,
    FgScreenRadar,
    FgScreenScanner,
    FgScreenIr,
    FgScreenNfc,
    FgScreenHistory,
    FgScreenHistoryDetail,
    FgScreenHistoryClear,
    FgScreenDiag,
    FgScreenTips,
    FgScreenTipText,
} FgScreen;

typedef enum {
    FgKindSubGhz,
    FgKindIr,
    FgKindNfc,
} FgKind;

typedef struct {
    char time[20]; /* YYYY-MM-DD HH:MM:SS */
    uint8_t kind;
    int16_t rssi; /* 0 = not applicable */
    char value[FG_VALUE_LEN];
    char signal_path[96];
    char protocol[24];
    uint32_t frequency;
    bool tx_supported;
    uint16_t raw_count;
    int32_t raw_preview[3];
    uint8_t raw_preview_count;
    uint32_t ir_protocol;
    uint32_t ir_address;
    uint32_t ir_command;
    bool ir_supported;
    char ir_raw_path[96];
    uint32_t ir_frequency;
    uint8_t ir_duty_percent;
} FgEntry;

typedef struct {
    int16_t rssi; /* last sweep */
    int16_t peak; /* since reset */
    int16_t hit_rssi; /* last detection above threshold */
    uint32_t hit_tick; /* 0 = never */
    uint32_t log_tick;
    bool valid;
} FgChannel;

typedef enum {
    FgNfcScanning,
    FgNfcReading,
    FgNfcDone,
    FgNfcFailed,
} FgNfcState;

typedef struct {
    FgNfcState state;
    char type[28];
    char uid[32];
    char extra[28];
    bool warning;
} FgNfcInfo;

typedef struct {
    uint32_t count;
    bool warning;
    char protocol[20];
    char line1[28];
    char line2[28];
    bool can_send;
} FgIrInfo;

#define FG_DIAG_LINES 14

typedef struct {
    char text[FG_DIAG_LINES][28];
    bool warn[FG_DIAG_LINES];
    uint8_t count;
} FgDiag;

/* Everything the screen needs. Guarded by the app mutex. */
typedef struct {
    FgScreen screen;
    uint8_t menu_index;
    uint8_t scroll;
    uint8_t history_index;
    uint8_t tip_index;
    uint32_t tick;

    FgChannel channel[FG_FREQ_COUNT];
    uint8_t sweep_angle; /* 0..63, 64 steps per turn */
    uint8_t strongest; /* channel index, or FG_FREQ_COUNT if none yet */
    int16_t threshold;
    bool radio_ok;
    bool subghz_can_send;

    FgEntry history[FG_HISTORY_MAX]; /* [0] is newest */
    uint8_t history_count;
    bool sd_error;
    bool tx_in_progress;

    FgIrInfo ir;
    FgNfcInfo nfc;
    FgDiag diag;
} FgModel;

extern const uint32_t fg_frequencies[FG_FREQ_COUNT];

/* ui.c */
void fg_draw(Canvas* canvas, const FgModel* model);
uint8_t fg_menu_count(void);
uint8_t fg_tip_count(void);
uint8_t fg_tip_lines(uint8_t tip);
void fg_format_freq(char* out, size_t size, uint32_t hz);

/* history.c */
void fg_history_load(Storage* storage, FgModel* model);
bool fg_history_read_raw_info(Storage* storage, FgEntry* entry);
void fg_history_add(Storage* storage, FgModel* model, FgKind kind, const char* value, int rssi);
void fg_history_add_subghz(Storage* storage, FgModel* model, const char* value, int rssi, const char* path, const char* protocol, uint32_t frequency);
void fg_history_add_ir(Storage* storage, FgModel* model, const char* value, const char* protocol_name, uint32_t protocol, uint32_t address, uint32_t command);
/* Persist an unknown IR frame's raw timing data on the SD card. */
bool fg_ir_raw_save(Storage* storage, const uint32_t* timings, size_t count, char* path, size_t path_size);
bool fg_ir_raw_load(Storage* storage, const FgEntry* entry, uint32_t* timings, size_t capacity, size_t* count);
void fg_history_add_ir_raw(Storage* storage, FgModel* model, const char* value, const char* path, uint32_t frequency, uint8_t duty_percent);
void fg_history_clear(Storage* storage, FgModel* model);

/* radio.c */
typedef struct FgRadio FgRadio;
FgRadio* fg_radio_alloc(Storage* storage, FgModel* model, FuriMutex* mutex);
void fg_radio_free(FgRadio* radio);
bool fg_radio_start(FgRadio* radio);
void fg_radio_stop(FgRadio* radio);
bool fg_radio_valid(FgRadio* radio, uint32_t frequency);
int fg_radio_measure(FgRadio* radio, uint32_t frequency);
bool fg_radio_external_connected(FgRadio* radio);
bool fg_radio_can_transmit_last(FgRadio* radio);
bool fg_radio_transmit_last(FgRadio* radio);
bool fg_radio_transmit_entry(FgRadio* radio, const FgEntry* entry);

/* diag.c */
void fg_diag_run(FgDiag* diag, Storage* storage, FgRadio* radio);
