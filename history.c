/* Detection log: newest FG_HISTORY_MAX in RAM, everything appended to CSV on the SD card. */
#include "fg.h"
#include <stdlib.h>
#include <string.h>
#include <lib/flipper_format/flipper_format.h>

#define FG_LOG_PATH     APP_DATA_PATH("history.csv")
#define FG_LOG_OLD_PATH APP_DATA_PATH("history_old.csv")
#define FG_LOG_MAX_SIZE (64 * 1024)
#define FG_LOG_HEADER   "timestamp,type,value,rssi_dbm,signal_path,protocol,frequency,ir_protocol,ir_address,ir_command\n"

static const char* const fg_kind_names[] = {"SUB", "IR", "NFC"};

static void fg_history_push(FgModel* model, const FgEntry* entry) {
    uint8_t keep = model->history_count < FG_HISTORY_MAX ? model->history_count :
                                                           FG_HISTORY_MAX - 1;
    memmove(&model->history[1], &model->history[0], keep * sizeof(FgEntry));
    model->history[0] = *entry;
    model->history_count = keep + 1;
}

/* Parses legacy four-column rows and extended rows with saved-signal metadata. */
static void fg_history_parse(FgModel* model, char* line) {
    char* kind = strchr(line, ',');
    if(!kind) return;
    *kind++ = '\0';
    char* value = strchr(kind, ',');
    if(!value) return;
    *value++ = '\0';
    char* rssi = strchr(value, ',');
    if(!rssi) return;
    *rssi++ = '\0';

    FgEntry entry = {0};
    uint8_t i = 0;
    while(i < COUNT_OF(fg_kind_names) && strcmp(kind, fg_kind_names[i]) != 0)
        i++;
    if(i == COUNT_OF(fg_kind_names)) return; /* header or damaged line */
    entry.kind = i;
    entry.rssi = atoi(rssi);
    strlcpy(entry.time, line, sizeof(entry.time));
    strlcpy(entry.value, value, sizeof(entry.value));
    char* path = strchr(rssi, ',');
    if(path) {
        *path++ = '\0';
        char* protocol = strchr(path, ',');
        if(protocol) {
            *protocol++ = '\0';
            char* frequency = strchr(protocol, ',');
            if(frequency) *frequency++ = '\0';
            strlcpy(entry.signal_path, path, sizeof(entry.signal_path));
            strlcpy(entry.protocol, protocol, sizeof(entry.protocol));
            if(frequency) {
                char* ir_protocol = strchr(frequency, ',');
                if(ir_protocol) *ir_protocol++ = '\0';
                entry.frequency = strtoul(frequency, NULL, 10);
                if(ir_protocol) {
                    char* ir_address = strchr(ir_protocol, ',');
                    if(ir_address) *ir_address++ = '\0';
                    entry.ir_protocol = strtoul(ir_protocol, NULL, 10);
                    if(ir_address) {
                        char* ir_command = strchr(ir_address, ',');
                        if(ir_command) *ir_command++ = '\0';
                        entry.ir_address = strtoul(ir_address, NULL, 16);
                        if(ir_command) {
                            entry.ir_command = strtoul(ir_command, NULL, 16);
                            entry.ir_supported = entry.kind == FgKindIr && entry.protocol[0] != 0;
                        }
                    }
                }
            }
            entry.tx_supported = entry.kind == FgKindSubGhz &&
                                 (strcmp(entry.protocol, "Princeton") == 0 ||
                                  strcmp(entry.protocol, "RAW") == 0) &&
                                 entry.frequency != 0;
        }
    }
    fg_history_push(model, &entry);
}

void fg_history_load(Storage* storage, FgModel* model) {
    File* file = storage_file_alloc(storage);
    if(storage_file_open(file, FG_LOG_PATH, FSAM_READ, FSOM_OPEN_EXISTING)) {
        char chunk[64];
        char line[240];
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
        char line[240];
        if(size == 0) storage_file_write(file, FG_LOG_HEADER, strlen(FG_LOG_HEADER));
        int length = snprintf(
            line,
            sizeof(line),
            "%s,%s,%s,%d,%s,%s,%lu,%lu,%lX,%lX\n",
            entry->time,
            fg_kind_names[entry->kind],
            entry->value,
            entry->rssi,
            entry->signal_path,
            entry->protocol,
            (unsigned long)entry->frequency,
            (unsigned long)entry->ir_protocol,
            (unsigned long)entry->ir_address,
            (unsigned long)entry->ir_command);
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
    entry.tx_supported = (strcmp(protocol, "Princeton") == 0 ||
                         strcmp(protocol, "RAW") == 0) && frequency != 0;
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
 * Keep full unknown IR timing sequences separately from the compact history row.
 * The append-only text format is intentionally simple to inspect and recover.
 */
bool fg_ir_raw_save(Storage* storage, const uint32_t* timings, size_t count) {
    if(!timings || count == 0 || count > FG_IR_RAW_MAX_TIMINGS) return false;

    File* file = storage_file_alloc(storage);
    bool ok = storage_file_open(file, APP_DATA_PATH("ir_raw.txt"), FSAM_WRITE, FSOM_OPEN_APPEND);
    if(!ok) {
        storage_file_free(file);
        return false;
    }

    DateTime now;
    furi_hal_rtc_get_datetime(&now);
    char header[80];
    int header_length = snprintf(
        header,
        sizeof(header),
        "\nIRRAW v1 %04u-%02u-%02u %02u:%02u:%02u count=%zu\n",
        now.year % 10000U,
        now.month % 100U,
        now.day % 100U,
        now.hour % 100U,
        now.minute % 100U,
        now.second % 100U,
        count);
    ok = header_length > 0 && (size_t)header_length < sizeof(header) &&
         storage_file_write(file, header, (size_t)header_length) == (size_t)header_length;

    for(size_t i = 0; ok && i < count; i++) {
        char token[16];
        int token_length = snprintf(token, sizeof(token), "%s%lu", i ? " " : "", (unsigned long)timings[i]);
        ok = token_length > 0 && (size_t)token_length < sizeof(token) &&
             storage_file_write(file, token, (size_t)token_length) == (size_t)token_length;
    }

    if(ok) {
        const char newline = '\n';
        ok = storage_file_write(file, &newline, sizeof(newline)) == sizeof(newline);
    }

    storage_file_close(file);
    storage_file_free(file);
    return ok;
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
