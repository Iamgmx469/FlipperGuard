/* Detection log: newest FG_HISTORY_MAX in RAM, everything appended to CSV on the SD card. */
#include "fg.h"
#include <stdlib.h>
#include <string.h>
#include <lib/flipper_format/flipper_format.h>

#define FG_LOG_PATH     APP_DATA_PATH("history.csv")
#define FG_LOG_OLD_PATH APP_DATA_PATH("history_old.csv")
#define FG_LOG_MAX_SIZE (64 * 1024)
#define FG_LOG_HEADER   "timestamp,type,value,rssi_dbm,signal_path,protocol,frequency,ir_protocol,ir_address,ir_command,ir_raw_path,ir_frequency,ir_duty_percent\n"

static const char* const fg_kind_names[] = {"SUB", "IR", "NFC"};

static void fg_history_push(FgModel* model, const FgEntry* entry) {
    uint8_t keep = model->history_count < FG_HISTORY_MAX ? model->history_count :
                                                           FG_HISTORY_MAX - 1;
    memmove(&model->history[1], &model->history[0], keep * sizeof(FgEntry));
    model->history[0] = *entry;
    model->history_count = keep + 1;
}

/* Parses legacy rows and the extended signal metadata schema. */
static void fg_history_parse(FgModel* model, char* line) {
    char* fields[13] = {0};
    size_t count = 0;
    char* cursor = line;
    while(cursor && count < COUNT_OF(fields)) {
        fields[count++] = cursor;
        char* comma = strchr(cursor, ',');
        if(!comma) break;
        *comma = '\0';
        cursor = comma + 1;
    }
    if(count < 4) return;

    FgEntry entry = {0};
    uint8_t i = 0;
    while(i < COUNT_OF(fg_kind_names) && strcmp(fields[1], fg_kind_names[i]) != 0)
        i++;
    if(i == COUNT_OF(fg_kind_names)) return;
    entry.kind = i;
    strlcpy(entry.time, fields[0], sizeof(entry.time));
    strlcpy(entry.value, fields[2], sizeof(entry.value));
    entry.rssi = atoi(fields[3]);

    if(count > 4) strlcpy(entry.signal_path, fields[4], sizeof(entry.signal_path));
    if(count > 5) strlcpy(entry.protocol, fields[5], sizeof(entry.protocol));
    if(count > 6) entry.frequency = strtoul(fields[6], NULL, 10);
    if(count > 7) entry.ir_protocol = strtoul(fields[7], NULL, 10);
    if(count > 8) entry.ir_address = strtoul(fields[8], NULL, 16);
    if(count > 9) entry.ir_command = strtoul(fields[9], NULL, 16);
    if(count > 10) strlcpy(entry.ir_raw_path, fields[10], sizeof(entry.ir_raw_path));
    if(count > 11) entry.ir_frequency = strtoul(fields[11], NULL, 10);
    if(count > 12) entry.ir_duty_percent = (uint8_t)strtoul(fields[12], NULL, 10);

    entry.ir_supported = entry.kind == FgKindIr &&
        ((entry.protocol[0] != 0 && strcmp(entry.protocol, "RAW") != 0) ||
         (entry.ir_raw_path[0] && entry.ir_frequency >= 10000 &&
          entry.ir_duty_percent > 0 && entry.ir_duty_percent <= 100));
    entry.tx_supported = entry.kind == FgKindSubGhz && entry.signal_path[0] &&
        entry.protocol[0] && strcmp(entry.protocol, "RAW_LOCKED") != 0 &&
        entry.frequency != 0;
    fg_history_push(model, &entry);
}

void fg_history_load(Storage* storage, FgModel* model) {
    File* file = storage_file_alloc(storage);
    if(storage_file_open(file, FG_LOG_PATH, FSAM_READ, FSOM_OPEN_EXISTING)) {
        char chunk[64];
        char line[400];
        size_t length = 0;
        size_t got;
        while((got = storage_file_read(file, chunk, sizeof(chunk))) > 0) {
            for(size_t i = 0; i < got; i++) {
                if(chunk[i] == '\n') {
                    line[length] = '\0';
                    fg_history_parse(model, line);
                    length = 0;
                } else if(length < sizeof(line) - 1) {
                    line[length++] = chunk[i];
                }
            }
        }
    }
    storage_file_close(file);
    storage_file_free(file);
}

static bool fg_history_write(Storage* storage, const FgEntry* entry) {
    File* file = storage_file_alloc(storage);
    bool ok = false;
    if(storage_file_open(file, FG_LOG_PATH, FSAM_WRITE, FSOM_OPEN_APPEND)) {
        uint64_t size = storage_file_size(file);
        if(size > FG_LOG_MAX_SIZE) {
            storage_file_close(file);
            storage_common_remove(storage, FG_LOG_OLD_PATH);
            storage_common_rename(storage, FG_LOG_PATH, FG_LOG_OLD_PATH);
            size = 0;
            if(!storage_file_open(file, FG_LOG_PATH, FSAM_WRITE, FSOM_OPEN_APPEND)) {
                storage_file_free(file);
                return false;
            }
        }
        char line[400];
        if(size == 0) storage_file_write(file, FG_LOG_HEADER, strlen(FG_LOG_HEADER));
        int length = snprintf(
            line,
            sizeof(line),
            "%s,%s,%s,%d,%s,%s,%lu,%lu,%lX,%lX,%s,%lu,%u\n",
            entry->time,
            fg_kind_names[entry->kind],
            entry->value,
            entry->rssi,
            entry->signal_path,
            entry->protocol,
            (unsigned long)entry->frequency,
            (unsigned long)entry->ir_protocol,
            (unsigned long)entry->ir_address,
            (unsigned long)entry->ir_command,
            entry->ir_raw_path,
            (unsigned long)entry->ir_frequency,
            entry->ir_duty_percent);
        ok = storage_file_write(file, line, length) == (size_t)length;
    }
    storage_file_close(file);
    storage_file_free(file);
    return ok;
}

static void fg_history_add_entry(Storage* storage, FgModel* model, FgEntry* entry) {
    DateTime now;
    furi_hal_rtc_get_datetime(&now);
    snprintf(
        entry->time,
        sizeof(entry->time),
        "%04u-%02u-%02u %02u:%02u:%02u",
        now.year % 10000U,
        now.month % 100U,
        now.day % 100U,
        now.hour % 100U,
        now.minute % 100U,
        now.second % 100U);
    fg_history_push(model, entry);
    model->sd_error = !fg_history_write(storage, entry);
}

void fg_history_add(Storage* storage, FgModel* model, FgKind kind, const char* value, int rssi) {
    FgEntry entry = {0};
    entry.kind = kind;
    entry.rssi = rssi;
    strlcpy(entry.value, value, sizeof(entry.value));
    fg_history_add_entry(storage, model, &entry);
}

void fg_history_add_subghz(
    Storage* storage, FgModel* model, const char* value, int rssi,
    const char* path, const char* protocol, uint32_t frequency) {
    FgEntry entry = {0};
    entry.kind = FgKindSubGhz;
    entry.rssi = rssi;
    entry.frequency = frequency;
    strlcpy(entry.value, value, sizeof(entry.value));
    strlcpy(entry.signal_path, path, sizeof(entry.signal_path));
    strlcpy(entry.protocol, protocol, sizeof(entry.protocol));
    entry.tx_supported = path && path[0] && protocol && protocol[0] &&
        strcmp(protocol, "RAW_LOCKED") != 0 && frequency != 0;
    fg_history_add_entry(storage, model, &entry);
}

void fg_history_add_ir(
    Storage* storage, FgModel* model, const char* value, const char* protocol_name,
    uint32_t protocol, uint32_t address, uint32_t command) {
    FgEntry entry = {0};
    entry.kind = FgKindIr;
    entry.ir_protocol = protocol;
    entry.ir_address = address;
    entry.ir_command = command;
    entry.ir_supported = true;
    strlcpy(entry.protocol, protocol_name, sizeof(entry.protocol));
    strlcpy(entry.value, value, sizeof(entry.value));
    fg_history_add_entry(storage, model, &entry);
}


/*
 * Store each unknown IR frame separately so a history row always points to
 * its own waveform. Flipper's demodulating IR receiver does not report the
 * original carrier, so captures use the receiver's standard 38 kHz / 33%
 * replay profile explicitly rather than pretending those values were measured.
 */
bool fg_ir_raw_save(
    Storage* storage, const uint32_t* timings, size_t count, char* path, size_t path_size) {
    if(!timings || count < 2 || count >= FG_IR_RAW_MAX_TIMINGS || !path || path_size == 0)
        return false;

    DateTime now;
    furi_hal_rtc_get_datetime(&now);
    File* file = storage_file_alloc(storage);
    bool opened = false;
    for(uint8_t attempt = 0; attempt < 8 && !opened; attempt++) {
        snprintf(path, path_size, APP_DATA_PATH("ir_raw_%04u%02u%02u_%02u%02u%02u_%lu.txt"),
            now.year, now.month, now.day, now.hour, now.minute, now.second,
            (unsigned long)(furi_get_tick() + attempt));
        opened = storage_file_open(file, path, FSAM_WRITE, FSOM_CREATE_NEW);
    }
    bool ok = opened;
    char header[96];
    int header_len = snprintf(header, sizeof(header),
        "IRRAW 2 frequency=38000 duty=33 count=%lu\n", (unsigned long)count);
    if(ok) ok = header_len > 0 && (size_t)header_len < sizeof(header) &&
        storage_file_write(file, header, (size_t)header_len) == (size_t)header_len;
    for(size_t i = 0; ok && i < count; i++) {
        char token[16];
        int token_len = snprintf(token, sizeof(token), "%lu%c",
            (unsigned long)timings[i], (i + 1 == count) ? '\n' : ' ');
        ok = token_len > 0 && (size_t)token_len < sizeof(token) &&
            storage_file_write(file, token, (size_t)token_len) == (size_t)token_len;
    }
    if(opened) storage_file_close(file);
    storage_file_free(file);
    if(!ok && path[0]) storage_common_remove(storage, path);
    return ok;
}

bool fg_ir_raw_load(
    Storage* storage, const FgEntry* entry, uint32_t* timings, size_t capacity, size_t* count) {
    if(!entry || !entry->ir_raw_path[0] || !timings || !count ||
       entry->ir_frequency < 10000 || entry->ir_duty_percent == 0 ||
       entry->ir_duty_percent > 100) return false;

    File* file = storage_file_alloc(storage);
    bool opened = storage_file_open(file, entry->ir_raw_path, FSAM_READ, FSOM_OPEN_EXISTING);
    bool ok = false;
    if(opened) {
        size_t size = storage_file_size(file);
        char* data = malloc(size + 1);
        if(data && storage_file_read(file, data, size) == size) {
            data[size] = '\0';
            char* newline = strchr(data, '\n');
            unsigned long frequency = 0, duty = 0, saved_count = 0;
            if(newline && sscanf(data, "IRRAW 2 frequency=%lu duty=%lu count=%lu",
                &frequency, &duty, &saved_count) == 3 &&
               frequency == entry->ir_frequency && duty == entry->ir_duty_percent &&
               saved_count > 1 && saved_count <= capacity) {
                size_t loaded = 0;
                char* cursor = newline + 1;
                while(loaded < saved_count) {
                    while(*cursor == ' ' || *cursor == '\r' || *cursor == '\n') cursor++;
                    if(!*cursor) break;
                    char* end = NULL;
                    unsigned long value = strtoul(cursor, &end, 10);
                    if(end == cursor || value == 0 || value > UINT32_MAX) break;
                    timings[loaded++] = (uint32_t)value;
                    cursor = end;
                }
                if(loaded == saved_count) {
                    *count = loaded;
                    ok = true;
                }
            }
        }
        free(data);
        storage_file_close(file);
    }
    storage_file_free(file);
    return ok;
}

void fg_history_add_ir_raw(
    Storage* storage, FgModel* model, const char* value, const char* path,
    uint32_t frequency, uint8_t duty_percent) {
    FgEntry entry = {0};
    entry.kind = FgKindIr;
    entry.ir_frequency = frequency;
    entry.ir_duty_percent = duty_percent;
    entry.ir_supported = path && path[0] && frequency >= 10000 &&
        duty_percent > 0 && duty_percent <= 100;
    strlcpy(entry.value, value, sizeof(entry.value));
    strlcpy(entry.protocol, "RAW", sizeof(entry.protocol));
    if(path) strlcpy(entry.ir_raw_path, path, sizeof(entry.ir_raw_path));
    fg_history_add_entry(storage, model, &entry);
}

bool fg_history_read_raw_info(Storage* storage, FgEntry* entry) {
    if(!entry || entry->kind != FgKindSubGhz ||
       (strcmp(entry->protocol, "RAW") != 0 &&
        strcmp(entry->protocol, "RAW_LOCKED") != 0) || !entry->signal_path[0]) return false;

    const char* count_text = strrchr(entry->value, ' ');
    if(count_text) entry->raw_count = (uint16_t)strtoul(count_text + 1, NULL, 10);

    FlipperFormat* format = flipper_format_file_alloc(storage);
    bool opened = flipper_format_file_open_existing(format, entry->signal_path);
    bool ok = false;
    if(opened) {
        uint32_t count = 0;
        if(flipper_format_get_value_count(format, "RAW_Data", &count) && count) {
            uint16_t preview_count = count > COUNT_OF(entry->raw_preview) ?
                COUNT_OF(entry->raw_preview) : (uint16_t)count;
            ok = flipper_format_read_int32(
                format, "RAW_Data", entry->raw_preview, preview_count);
            if(ok) entry->raw_preview_count = preview_count;
        }
        flipper_format_file_close(format);
    }
    flipper_format_free(format);
    return ok;
}

void fg_history_clear(Storage* storage, FgModel* model) {
    storage_common_remove(storage, FG_LOG_PATH);
    storage_common_remove(storage, FG_LOG_OLD_PATH);
    model->history_count = 0;
    model->history_index = 0;
}
