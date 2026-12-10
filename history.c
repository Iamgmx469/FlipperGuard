/* Detection log: newest FG_HISTORY_MAX in RAM, everything appended to CSV on the SD card. */
#include "fg.h"
#include <stdlib.h>
#include <string.h>

#define FG_LOG_PATH     APP_DATA_PATH("history.csv")
#define FG_LOG_OLD_PATH APP_DATA_PATH("history_old.csv")
#define FG_LOG_MAX_SIZE (64 * 1024)
#define FG_LOG_HEADER   "timestamp,type,value,rssi_dbm,payload,frequency\n"

static const char* const fg_kind_names[] = {"SUB", "IR", "NFC"};

static void fg_history_push(FgModel* model, const FgEntry* entry) {
    uint8_t keep = model->history_count < FG_HISTORY_MAX ? model->history_count :
                                                           FG_HISTORY_MAX - 1;
    memmove(&model->history[1], &model->history[0], keep * sizeof(FgEntry));
    model->history[0] = *entry;
    model->history_count = keep + 1;
}

/* Parses one "time,type,value,rssi[,payload[,frequency]]" line in place. The last two
   fields are optional so logs written before they existed still load. Values and
   payloads never contain commas. */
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

    char* payload = strchr(rssi, ',');
    if(payload) {
        *payload++ = '\0';
        char* frequency = strchr(payload, ',');
        if(frequency) {
            *frequency++ = '\0';
            entry.frequency = strtoul(frequency, NULL, 10);
        }
        strlcpy(entry.payload, payload, sizeof(entry.payload));
    }
    entry.rssi = atoi(rssi);
    strlcpy(entry.time, line, sizeof(entry.time));
    strlcpy(entry.value, value, sizeof(entry.value));
    fg_history_push(model, &entry);
}

void fg_history_load(Storage* storage, FgModel* model) {
    File* file = storage_file_alloc(storage);
    if(storage_file_open(file, FG_LOG_PATH, FSAM_READ, FSOM_OPEN_EXISTING)) {
        char chunk[64];
        char line[96];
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
        char line[96];
        if(size == 0) storage_file_write(file, FG_LOG_HEADER, strlen(FG_LOG_HEADER));
        int length = snprintf(
            line,
            sizeof(line),
            "%s,%s,%s,%d,%s,%lu\n",
            entry->time,
            fg_kind_names[entry->kind],
            entry->value,
            entry->rssi,
            entry->payload,
            entry->frequency);
        ok = storage_file_write(file, line, length) == (size_t)length;
    }
    storage_file_close(file);
    storage_file_free(file);
    return ok;
}

void fg_history_add(
    Storage* storage,
    FgModel* model,
    FgKind kind,
    const char* value,
    int rssi,
    const char* payload,
    uint32_t frequency) {
    DateTime now;
    furi_hal_rtc_get_datetime(&now);

    FgEntry entry = {0};
    entry.kind = kind;
    entry.rssi = rssi;
    entry.frequency = frequency;
    snprintf(
        entry.time,
        sizeof(entry.time),
        "%04u-%02u-%02u %02u:%02u:%02u",
        now.year % 10000U, /* the modulos prove to the compiler that it all fits */
        now.month % 100U,
        now.day % 100U,
        now.hour % 100U,
        now.minute % 100U,
        now.second % 100U);
    strlcpy(entry.value, value, sizeof(entry.value));
    if(payload) strlcpy(entry.payload, payload, sizeof(entry.payload));
    fg_history_push(model, &entry);
    model->sd_error = !fg_history_write(storage, &entry);
}

void fg_history_clear(Storage* storage, FgModel* model) {
    storage_common_remove(storage, FG_LOG_PATH);
    storage_common_remove(storage, FG_LOG_OLD_PATH);
    model->history_count = 0;
    model->history_index = 0;
}
