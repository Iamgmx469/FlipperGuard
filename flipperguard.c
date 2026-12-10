/* FlipperGuard: app lifecycle, input handling and the IR / NFC / radio engines. */
#include "fg.h"
#include <string.h>
#include <infrared_worker.h>
#include <nfc/nfc.h>
#include <nfc/nfc_device.h>
#include <nfc/nfc_poller.h>
#include <nfc/nfc_scanner.h>
#include <nfc/protocols/iso14443_3a/iso14443_3a.h>
#include <nfc/protocols/iso14443_3a/iso14443_3a_poller.h>
#include <nfc/protocols/iso14443_3b/iso14443_3b_poller.h>
#include <nfc/protocols/iso15693_3/iso15693_3_poller.h>
#include <nfc/protocols/felica/felica_poller.h>

#define FG_TICK_MS         40
#define FG_RELOG_MS        3000
#define FG_IR_RELOG_MS     1000
#define FG_NFC_TIMEOUT_MS  3000
#define FG_THRESHOLD_MIN   (-90)
#define FG_THRESHOLD_MAX   (-40)
#define FG_THRESHOLD_STEP  5
#define FG_GROUP_HZ        1500000

typedef enum {
    FgEventInput,
    FgEventIr,
    FgEventNfcDetected,
    FgEventNfcRead,
    FgEventSubGhzTxDone,
} FgEventType;

typedef struct {
    FgEventType type;
    union {
        InputEvent input;
        struct {
            bool decoded;
            InfraredMessage message;
            uint32_t* timings;
            size_t timings_count;
        } ir;
        NfcProtocol protocol;
        bool tx_sent;
    };
} FgEvent;

typedef struct {
    FgModel model;
    FuriMutex* mutex;
    FuriMessageQueue* queue;
    ViewPort* view_port;
    NotificationApp* notifications;
    Storage* storage;
    FgRadio* radio;
    FuriThread* tx_thread;
    FgEntry tx_entry;
    volatile bool tx_done;
    volatile bool tx_sent;

    InfraredWorker* ir;
    uint32_t ir_last_tick;
    char ir_last_value[FG_VALUE_LEN];
    InfraredMessage ir_last_message;
    uint32_t ir_last_timings[FG_IR_RAW_MAX_TIMINGS];
    size_t ir_last_timings_count;
    bool ir_last_decoded;
    bool ir_last_valid;
    uint32_t ir_last_frequency;
    uint8_t ir_last_duty_percent;

    Nfc* nfc;
    NfcScanner* scanner;
    NfcPoller* poller;
    NfcProtocol nfc_protocol; /* most specific protocol, for the label */
    NfcProtocol nfc_root; /* protocol actually polled */
    uint32_t nfc_started;
} FgApp;

/* Green LED for ordinary detections, orange (red + part green) for warnings */
static const NotificationSequence fg_sequence_green = {
    &message_green_255,
    &message_delay_50,
    &message_green_0,
    NULL,
};
static const NotificationMessage fg_message_amber = {
    .type = NotificationMessageTypeLedGreen,
    .data.led.value = 0x60,
};
static const NotificationSequence fg_sequence_orange = {
    &message_red_255,
    &fg_message_amber,
    &message_delay_100,
    &message_red_0,
    &message_green_0,
    NULL,
};

static void fg_blink(FgApp* app, bool warning) {
    if(warning) {
        notification_message(app->notifications, &fg_sequence_orange);
    } else {
        notification_message(app->notifications, &fg_sequence_green);
    }
}

/* ---------- Sub-GHz ---------- */

/* A strong transmitter also lifts nearby channels: keep only the strongest of each group */
static bool fg_is_peak(const int* rssi, uint8_t index) {
    for(uint8_t i = 0; i < FG_FREQ_COUNT; i++) {
        uint32_t a = fg_frequencies[i], b = fg_frequencies[index];
        if((a > b ? a - b : b - a) > FG_GROUP_HZ) continue;
        if(rssi[i] > rssi[index] || (rssi[i] == rssi[index] && i < index)) return false;
    }
    return true;
}

static void fg_radio_sweep(FgApp* app) {
    FgModel* model = &app->model;
    int rssi[FG_FREQ_COUNT];
    /* Measure without the lock so drawing never waits on the radio */
    for(uint8_t i = 0; i < FG_FREQ_COUNT; i++) {
        rssi[i] = model->channel[i].valid ?
                      fg_radio_measure(app->radio, fg_frequencies[i]) :
                      FG_RSSI_FLOOR;
    }

    bool detected = false;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    uint32_t now = furi_get_tick();
    for(uint8_t i = 0; i < FG_FREQ_COUNT; i++) {
        if(!model->channel[i].valid) continue;
        FgChannel* channel = &model->channel[i];
        channel->rssi = rssi[i];
        if(rssi[i] > channel->peak) channel->peak = rssi[i];
        if(rssi[i] < model->threshold || !fg_is_peak(rssi, i)) continue;

        channel->hit_tick = now;
        channel->hit_rssi = rssi[i];
        uint8_t best = model->strongest;
        if(best >= FG_FREQ_COUNT || now - model->channel[best].hit_tick > 1000 ||
           rssi[i] >= model->channel[best].hit_rssi) {
            model->strongest = i;
        }
        if(!channel->log_tick || now - channel->log_tick > furi_ms_to_ticks(FG_RELOG_MS)) {
            channel->log_tick = now;
            detected = true;
        }
    }
    model->subghz_can_send = fg_radio_can_transmit_last(app->radio);
    furi_mutex_release(app->mutex);
    if(detected) fg_blink(app, false);
}

static void fg_radio_enter(FgApp* app) {
    app->model.radio_ok = fg_radio_start(app->radio);
    notification_message(app->notifications, &sequence_display_backlight_enforce_on);
}

static void fg_radio_leave(FgApp* app) {
    fg_radio_stop(app->radio);
    notification_message(app->notifications, &sequence_display_backlight_enforce_auto);
}

/* ---------- Infrared receive and decoded transmission ---------- */

static void fg_ir_callback(void* context, InfraredWorkerSignal* signal) {
    FgApp* app = context;
    FgEvent event = {.type = FgEventIr};
    event.ir.decoded = infrared_worker_signal_is_decoded(signal);
    if(event.ir.decoded) {
        event.ir.message = *infrared_worker_get_decoded_signal(signal);
    } else {
        const uint32_t* timings = NULL;
        size_t count = 0;
        infrared_worker_get_raw_signal(signal, &timings, &count);
        event.ir.timings_count = count;
        if(timings && count > 0 && count <= FG_IR_RAW_MAX_TIMINGS) {
            event.ir.timings = malloc(count * sizeof(uint32_t));
            if(event.ir.timings) {
                memcpy(event.ir.timings, timings, count * sizeof(uint32_t));
            }
        }
    }
    if(furi_message_queue_put(app->queue, &event, 0) != FuriStatusOk) {
        free(event.ir.timings);
    }
}

static void fg_ir_start(FgApp* app) {
    app->ir = infrared_worker_alloc();
    infrared_worker_rx_set_received_signal_callback(app->ir, fg_ir_callback, app);
    infrared_worker_rx_enable_blink_on_receiving(app->ir, false);
    infrared_worker_rx_start(app->ir);
}

static void fg_ir_stop(FgApp* app) {
    if(!app->ir) return;
    infrared_worker_rx_stop(app->ir);
    infrared_worker_free(app->ir);
    app->ir = NULL;
}

/* Send one captured IR frame. Raw captures use the explicit receiver profile. */
static bool fg_ir_transmit_raw(
    FgApp* app, const uint32_t* timings, size_t count, uint32_t frequency,
    uint8_t duty_percent, bool resume_rx) {
    if(!timings || count < 2 || count >= FG_IR_RAW_MAX_TIMINGS ||
       frequency < 10000 || duty_percent == 0 || duty_percent > 100) return false;
    fg_ir_stop(app);
    InfraredWorker* tx = infrared_worker_alloc();
    infrared_worker_set_raw_signal(
        tx, timings, count, frequency, (float)duty_percent / 100.0f);
    infrared_worker_tx_set_get_signal_callback(
        tx, infrared_worker_tx_get_signal_steady_callback, NULL);
    infrared_worker_tx_start(tx);
    uint64_t duration_us = 0;
    for(size_t i = 0; i < count; i++) duration_us += timings[i];
    uint32_t wait_ms = (uint32_t)CLAMP((duration_us / 1000U) + 60U, 250U, 2000U);
    furi_delay_ms(wait_ms);
    infrared_worker_tx_stop(tx);
    infrared_worker_free(tx);
    if(resume_rx) fg_ir_start(app);
    return true;
}

static void fg_ir_transmit_last(FgApp* app) {
    if(!app->ir_last_valid) return;
    if(!app->ir_last_decoded) {
        fg_ir_transmit_raw(
            app, app->ir_last_timings, app->ir_last_timings_count,
            app->ir_last_frequency, app->ir_last_duty_percent, true);
        return;
    }

    fg_ir_stop(app);
    InfraredWorker* tx = infrared_worker_alloc();
    infrared_worker_set_decoded_signal(tx, &app->ir_last_message);
    infrared_worker_tx_set_get_signal_callback(
        tx, infrared_worker_tx_get_signal_steady_callback, NULL);
    infrared_worker_tx_start(tx);
    furi_delay_ms(250);
    infrared_worker_tx_stop(tx);
    infrared_worker_free(tx);
    fg_ir_start(app);
}

static void fg_ir_handle(FgApp* app, const FgEvent* event) {
    FgIrInfo* ir = &app->model.ir;
    app->ir_last_valid = false;
    if(event->ir.decoded) {
        app->ir_last_message = event->ir.message;
        app->ir_last_decoded = true;
        app->ir_last_valid = true;
    } else if(event->ir.timings && event->ir.timings_count > 1 &&
              event->ir.timings_count <= FG_IR_RAW_MAX_TIMINGS) {
        memcpy(app->ir_last_timings, event->ir.timings,
               event->ir.timings_count * sizeof(uint32_t));
        app->ir_last_timings_count = event->ir.timings_count;
        app->ir_last_decoded = false;
        /* The Flipper demodulating receiver does not expose the source carrier.
         * Store and replay using its explicit nominal 38 kHz / 33% profile. */
        app->ir_last_frequency = 38000;
        app->ir_last_duty_percent = 33;
        app->ir_last_valid = true;
    }
    ir->can_send = app->ir_last_valid;
    char value[FG_VALUE_LEN];
    if(event->ir.decoded) {
        const InfraredMessage* message = &event->ir.message;
        const char* name = infrared_get_protocol_name(message->protocol);
        strlcpy(ir->protocol, name, sizeof(ir->protocol));
        snprintf(ir->line1, sizeof(ir->line1), "Address: 0x%lX", message->address);
        snprintf(ir->line2, sizeof(ir->line2), "Command: 0x%lX", message->command);
        snprintf(
            value, sizeof(value), "%s A:%lX C:%lX", name, message->address, message->command);
    } else {
        /* Very short bursts are usually sunlight or lamp noise */
        if(event->ir.timings_count < 10) return;
        strlcpy(ir->protocol, "RAW / unknown", sizeof(ir->protocol));
        snprintf(
            ir->line1,
            sizeof(ir->line1),
            "%lu timings captured",
            (unsigned long)event->ir.timings_count);
        uint32_t hash = 2166136261U;
        if(event->ir.timings) {
            for(size_t i = 0; i < event->ir.timings_count; i++) {
                hash ^= event->ir.timings[i];
                hash *= 16777619U;
            }
        } else {
            hash = 0;
        }
        snprintf(
            value,
            sizeof(value),
            "RAW %lu %08lX",
            (unsigned long)event->ir.timings_count,
            (unsigned long)hash);
    }
    ir->warning = !event->ir.decoded;

    /* A held button repeats the same frame many times: log it once */
    uint32_t now = furi_get_tick();
    bool repeat = strcmp(value, app->ir_last_value) == 0 &&
                  now - app->ir_last_tick < furi_ms_to_ticks(FG_IR_RELOG_MS);
    app->ir_last_tick = now;
    if(repeat) return;
    strlcpy(app->ir_last_value, value, sizeof(app->ir_last_value));
    char raw_path[96] = {0};
    bool raw_saved = false;
    if(!event->ir.decoded) {
        raw_saved = event->ir.timings &&
            fg_ir_raw_save(app->storage, event->ir.timings, event->ir.timings_count,
                           raw_path, sizeof(raw_path));
        strlcpy(
            ir->line2,
            raw_saved ? "Raw data saved to SD" :
                (event->ir.timings ? "RAW save failed" : "RAW buffer unavailable"),
            sizeof(ir->line2));
    }
    ir->count++;
    if(event->ir.decoded) {
        const InfraredMessage* message = &event->ir.message;
        fg_history_add_ir(
            app->storage, &app->model, value, infrared_get_protocol_name(message->protocol),
            (uint32_t)message->protocol, message->address, message->command);
    } else if(raw_saved) {
        fg_history_add_ir_raw(app->storage, &app->model, value, raw_path, 38000, 33);
    } else {
        fg_history_add(app->storage, &app->model, FgKindIr, value, 0);
    }
    fg_blink(app, ir->warning);
}

/* ---------- NFC (identification only) ---------- */

static void fg_nfc_scanner_callback(NfcScannerEvent scanner_event, void* context) {
    FgApp* app = context;
    if(scanner_event.type != NfcScannerEventTypeDetected || !scanner_event.data.protocol_num)
        return;
    FgEvent event = {.type = FgEventNfcDetected, .protocol = scanner_event.data.protocols[0]};
    furi_message_queue_put(app->queue, &event, 0);
}

static NfcCommand fg_nfc_poller_callback(NfcGenericEvent generic, void* context) {
    FgApp* app = context;
    bool ready = false;
    if(generic.protocol == NfcProtocolIso14443_3a) {
        const Iso14443_3aPollerEvent* e = generic.event_data;
        ready = e->type == Iso14443_3aPollerEventTypeReady;
    } else if(generic.protocol == NfcProtocolIso14443_3b) {
        const Iso14443_3bPollerEvent* e = generic.event_data;
        ready = e->type == Iso14443_3bPollerEventTypeReady;
    } else if(generic.protocol == NfcProtocolIso15693_3) {
        const Iso15693_3PollerEvent* e = generic.event_data;
        ready = e->type == Iso15693_3PollerEventTypeReady;
    } else if(generic.protocol == NfcProtocolFelica) {
        const FelicaPollerEvent* e = generic.event_data;
        ready = e->type == FelicaPollerEventTypeReady ||
                e->type == FelicaPollerEventTypeIncomplete;
    }
    if(!ready) return NfcCommandContinue;
    FgEvent event = {.type = FgEventNfcRead};
    furi_message_queue_put(app->queue, &event, 0);
    return NfcCommandStop;
}

static void fg_nfc_release(FgApp* app) {
    if(app->scanner) {
        nfc_scanner_stop(app->scanner);
        nfc_scanner_free(app->scanner);
        app->scanner = NULL;
    }
    if(app->poller) {
        nfc_poller_stop(app->poller);
        nfc_poller_free(app->poller);
        app->poller = NULL;
    }
}

static void fg_nfc_scan(FgApp* app) {
    fg_nfc_release(app);
    app->model.nfc.state = FgNfcScanning;
    app->scanner = nfc_scanner_alloc(app->nfc);
    nfc_scanner_start(app->scanner, fg_nfc_scanner_callback, app);
}

static void fg_nfc_stop(FgApp* app) {
    if(!app->nfc) return;
    fg_nfc_release(app);
    nfc_free(app->nfc);
    app->nfc = NULL;
}

static void fg_nfc_finish(FgApp* app, const char* uid_text) {
    FgNfcInfo* nfc = &app->model.nfc;
    nfc->state = FgNfcDone;
    nfc->warning = app->nfc_protocol == NfcProtocolMfClassic;
    strlcpy(
        nfc->type, nfc_device_get_protocol_name(app->nfc_protocol), sizeof(nfc->type));
    char value[FG_VALUE_LEN];
    snprintf(value, sizeof(value), "%.8s %s", nfc->type, uid_text);
    fg_history_add(app->storage, &app->model, FgKindNfc, value, 0);
    fg_blink(app, nfc->warning);
    notification_message(app->notifications, &sequence_single_vibro);
}

static void fg_nfc_detected(FgApp* app, NfcProtocol protocol) {
    if(!app->scanner) return; /* stale event */
    nfc_scanner_stop(app->scanner);
    nfc_scanner_free(app->scanner);
    app->scanner = NULL;

    app->nfc_protocol = protocol;
    NfcProtocol root = protocol;
    while(nfc_protocol_get_parent(root) != NfcProtocolInvalid) {
        root = nfc_protocol_get_parent(root);
    }
    app->nfc_root = root;

    if(root == NfcProtocolIso14443_3a || root == NfcProtocolIso14443_3b ||
       root == NfcProtocolIso15693_3 || root == NfcProtocolFelica) {
        app->model.nfc.state = FgNfcReading;
        app->nfc_started = furi_get_tick();
        app->poller = nfc_poller_alloc(app->nfc, root);
        nfc_poller_start(app->poller, fg_nfc_poller_callback, app);
    } else {
        /* Other tag families: report the type without reading anything */
        strlcpy(app->model.nfc.uid, "not read for this type", sizeof(app->model.nfc.uid));
        app->model.nfc.extra[0] = '\0';
        fg_nfc_finish(app, "");
    }
}

static void fg_nfc_read(FgApp* app) {
    if(!app->poller) return; /* stale event */
    nfc_poller_stop(app->poller);

    NfcDevice* device = nfc_device_alloc();
    nfc_device_set_data(device, app->nfc_root, nfc_poller_get_data(app->poller));
    size_t length = 0;
    const uint8_t* uid = nfc_device_get_uid(device, &length);

    FgNfcInfo* nfc = &app->model.nfc;
    nfc->uid[0] = '\0';
    nfc->extra[0] = '\0';
    char compact[24] = "";
    for(size_t i = 0; i < length && i < 10; i++) {
        size_t used = strlen(nfc->uid);
        snprintf(nfc->uid + used, sizeof(nfc->uid) - used, i ? " %02X" : "%02X", uid[i]);
        used = strlen(compact);
        snprintf(compact + used, sizeof(compact) - used, "%02X", uid[i]);
    }
    if(app->nfc_root == NfcProtocolIso14443_3a) {
        const Iso14443_3aData* data = nfc_device_get_data(device, NfcProtocolIso14443_3a);
        uint8_t atqa[2];
        iso14443_3a_get_atqa(data, atqa);
        snprintf(
            nfc->extra,
            sizeof(nfc->extra),
            "ATQA %02X %02X  SAK %02X",
            atqa[0],
            atqa[1],
            iso14443_3a_get_sak(data));
    }
    nfc_device_free(device);
    nfc_poller_free(app->poller);
    app->poller = NULL;
    fg_nfc_finish(app, compact);
}

/* Sub-GHz replay runs outside the UI event loop. The completion event is
 * consumed by the app thread, which owns the model and thread lifecycle. */
static int32_t fg_subghz_tx_worker(void* context) {
    FgApp* app = context;
    FgEntry entry = app->tx_entry;
    app->tx_sent = fg_radio_transmit_entry(app->radio, &entry);
    /* Completion is polled by the UI thread; never block on a full input queue. */
    app->tx_done = true;
    return 0;
}

/* ---------- Navigation ---------- */

static void fg_open(FgApp* app, FgScreen screen) {
    FgModel* model = &app->model;
    model->screen = screen;
    model->scroll = 0;
}

static void fg_menu_select(FgApp* app) {
    FgModel* model = &app->model;
    switch(model->menu_index) {
    case 0:
    case 1:
        fg_radio_enter(app);
        fg_open(app, model->menu_index == 0 ? FgScreenRadar : FgScreenScanner);
        break;
    case 2:
        fg_open(app, FgScreenIr);
        fg_ir_start(app);
        break;
    case 3:
        fg_open(app, FgScreenNfc);
        app->nfc = nfc_alloc();
        fg_nfc_scan(app);
        break;
    case 4:
        model->history_index = 0;
        fg_open(app, FgScreenHistory);
        break;
    case 5:
        model->diag.count = 0;
        fg_open(app, FgScreenDiag);
        break;
    case 6:
        model->tip_index = 0;
        fg_open(app, FgScreenTips);
        break;
    }
}

static void fg_show_tip(FgApp* app, uint8_t tip) {
    app->model.tip_index = tip;
    fg_open(app, FgScreenTipText);
}

static uint8_t fg_step(uint8_t value, InputKey key, uint8_t count) {
    if(key == InputKeyUp) return value ? value - 1 : count - 1;
    if(key == InputKeyDown) return (value + 1) % count;
    return value;
}

static void fg_scroll(FgModel* model, InputKey key, uint8_t total, uint8_t rows) {
    uint8_t max = total > rows ? total - rows : 0;
    if(key == InputKeyUp && model->scroll) model->scroll--;
    if(key == InputKeyDown && model->scroll < max) model->scroll++;
}

/* Returns false when the app should exit */
static bool fg_input(FgApp* app, const InputEvent* input) {
    FgModel* model = &app->model;
    InputKey key = input->key;

    if(model->screen == FgScreenHistory && key == InputKeyOk && input->type == InputTypeLong) {
        if(model->history_count) fg_open(app, FgScreenHistoryClear);
        return true;
    }
    if(model->screen == FgScreenScanner && key == InputKeyOk &&
       input->type == InputTypeLong) {
        if(model->subghz_can_send) {
            bool sent = fg_radio_transmit_last(app->radio);
            model->subghz_can_send = false;
            if(sent) fg_blink(app, false);
        }
        return true;
    }
    if(model->tx_in_progress) return true;
    if(input->type != InputTypeShort && input->type != InputTypeRepeat) return true;

    if(key == InputKeyBack) {
        switch(model->screen) {
        case FgScreenMenu:
            return false;
        case FgScreenRadar:
        case FgScreenScanner:
            fg_radio_leave(app);
            break;
        case FgScreenIr:
            fg_ir_stop(app);
            break;
        case FgScreenNfc:
            fg_nfc_stop(app);
            break;
        case FgScreenHistoryDetail:
        case FgScreenHistoryClear:
            fg_open(app, FgScreenHistory);
            return true;
        case FgScreenTipText:
            fg_open(app, FgScreenTips);
            return true;
        default:
            break;
        }
        fg_open(app, FgScreenMenu);
        return true;
    }

    switch(model->screen) {
    case FgScreenMenu:
        model->menu_index = fg_step(model->menu_index, key, fg_menu_count());
        if(key == InputKeyOk) fg_menu_select(app);
        break;
    case FgScreenRadar:
        if(key == InputKeyLeft && model->threshold > FG_THRESHOLD_MIN)
            model->threshold -= FG_THRESHOLD_STEP;
        if(key == InputKeyRight && model->threshold < FG_THRESHOLD_MAX)
            model->threshold += FG_THRESHOLD_STEP;
        if(key == InputKeyOk) fg_open(app, FgScreenScanner);
        break;
    case FgScreenScanner:
        fg_scroll(model, key, FG_FREQ_COUNT, 5);
        if(key == InputKeyOk) {
            for(uint8_t i = 0; i < FG_FREQ_COUNT; i++)
                model->channel[i].peak = FG_RSSI_FLOOR;
        }
        break;
    case FgScreenIr:
        if(key == InputKeyOk) fg_ir_transmit_last(app);
        if(key == InputKeyRight) {
            fg_ir_stop(app);
            fg_show_tip(app, 1);
        }
        break;
    case FgScreenNfc:
        if(key == InputKeyOk && (model->nfc.state == FgNfcDone || model->nfc.state == FgNfcFailed))
            fg_nfc_scan(app);
        if(key == InputKeyRight && model->nfc.state == FgNfcDone) {
            uint8_t tip = model->nfc.warning ? 3 : 2;
            fg_nfc_stop(app);
            fg_show_tip(app, tip);
        }
        break;
    case FgScreenHistory:
        if(!model->history_count) break;
        model->history_index = fg_step(model->history_index, key, model->history_count);
        if(key == InputKeyOk) {
            FgEntry* entry = &model->history[model->history_index];
            if(entry->kind == FgKindSubGhz && strncmp(entry->protocol, "RAW", 3) == 0) {
                fg_history_read_raw_info(app->storage, entry);
            }
            fg_open(app, FgScreenHistoryDetail);
        }
        break;
    case FgScreenHistoryDetail:
        if(key == InputKeyOk) {
            FgEntry entry = model->history[model->history_index];
            bool sent = false;
            if(entry.kind == FgKindSubGhz) {
                if(entry.tx_supported && !app->tx_thread) {
                    app->tx_entry = entry;
                    app->tx_thread = furi_thread_alloc();
                    furi_thread_set_name(app->tx_thread, "FG_SubGHz_TX");
                    furi_thread_set_stack_size(app->tx_thread, 8192);
                    furi_thread_set_context(app->tx_thread, app);
                    furi_thread_set_callback(app->tx_thread, fg_subghz_tx_worker);
                    app->tx_done = false;
                    app->tx_sent = false;
                    model->tx_in_progress = true;
                    furi_thread_start(app->tx_thread);
                }
            } else if(entry.kind == FgKindIr && entry.ir_supported) {
                if(entry.ir_raw_path[0]) {
                    uint32_t* timings = malloc(
                        (FG_IR_RAW_MAX_TIMINGS - 1) * sizeof(uint32_t));
                    size_t count = 0;
                    if(timings && fg_ir_raw_load(
                           app->storage, &entry, timings,
                           FG_IR_RAW_MAX_TIMINGS - 1, &count)) {
                        sent = fg_ir_transmit_raw(
                            app, timings, count, entry.ir_frequency,
                            entry.ir_duty_percent, false);
                    }
                    free(timings);
                } else {
                    fg_ir_stop(app);
                    InfraredMessage message = {
                        .protocol = (InfraredProtocol)entry.ir_protocol,
                        .address = entry.ir_address,
                        .command = entry.ir_command,
                    };
                    InfraredWorker* tx = infrared_worker_alloc();
                    infrared_worker_set_decoded_signal(tx, &message);
                    infrared_worker_tx_set_get_signal_callback(
                        tx, infrared_worker_tx_get_signal_steady_callback, NULL);
                    infrared_worker_tx_start(tx);
                    furi_delay_ms(250);
                    infrared_worker_tx_stop(tx);
                    infrared_worker_free(tx);
                    sent = true;
                }
            }
            if(sent) fg_blink(app, false);
        }
        break;
    case FgScreenHistoryClear:
        if(key == InputKeyOk) {
            fg_history_clear(app->storage, model);
            fg_open(app, FgScreenHistory);
        }
        break;
    case FgScreenDiag:
        fg_scroll(model, key, model->diag.count, 5);
        if(key == InputKeyOk) model->diag.count = 0; /* main loop re-runs the checks */
        break;
    case FgScreenTips:
        model->tip_index = fg_step(model->tip_index, key, fg_tip_count());
        if(key == InputKeyOk) fg_show_tip(app, model->tip_index);
        break;
    case FgScreenTipText:
        fg_scroll(model, key, fg_tip_lines(model->tip_index), 5);
        break;
    default:
        break;
    }
    return true;
}

/* ---------- Lifecycle ---------- */

static void fg_draw_callback(Canvas* canvas, void* context) {
    FgApp* app = context;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    app->model.tick = furi_get_tick();
    fg_draw(canvas, &app->model);
    furi_mutex_release(app->mutex);
}

static void fg_input_callback(InputEvent* input, void* context) {
    FgApp* app = context;
    FgEvent event = {.type = FgEventInput, .input = *input};
    furi_message_queue_put(app->queue, &event, FuriWaitForever);
}

static FgApp* fg_app_alloc(void) {
    FgApp* app = malloc(sizeof(FgApp));
    memset(app, 0, sizeof(FgApp));
    app->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    app->queue = furi_message_queue_alloc(16, sizeof(FgEvent));
    app->notifications = furi_record_open(RECORD_NOTIFICATION);
    app->storage = furi_record_open(RECORD_STORAGE);
    app->radio = fg_radio_alloc(app->storage, &app->model, app->mutex);

    app->model.threshold = -70;
    app->model.strongest = FG_FREQ_COUNT;
    for(uint8_t i = 0; i < FG_FREQ_COUNT; i++) {
        app->model.channel[i].rssi = FG_RSSI_FLOOR;
        app->model.channel[i].peak = FG_RSSI_FLOOR;
        app->model.channel[i].valid = fg_radio_valid(app->radio, fg_frequencies[i]);
    }
    fg_history_load(app->storage, &app->model);

    app->view_port = view_port_alloc();
    view_port_draw_callback_set(app->view_port, fg_draw_callback, app);
    view_port_input_callback_set(app->view_port, fg_input_callback, app);
    Gui* gui = furi_record_open(RECORD_GUI);
    gui_add_view_port(gui, app->view_port, GuiLayerFullscreen);
    return app;
}

static void fg_app_free(FgApp* app) {
    /* Stop producers first so no callback blocks on a queue nobody reads */
    fg_ir_stop(app);
    fg_nfc_stop(app);

    Gui* gui = furi_record_open(RECORD_GUI);
    view_port_enabled_set(app->view_port, false);
    gui_remove_view_port(gui, app->view_port);
    furi_record_close(RECORD_GUI); /* this open */
    furi_record_close(RECORD_GUI); /* the one in fg_app_alloc */
    view_port_free(app->view_port);

    if(app->tx_thread) {
        furi_thread_join(app->tx_thread);
        furi_thread_free(app->tx_thread);
        app->tx_thread = NULL;
    }
    fg_radio_free(app->radio);
    furi_record_close(RECORD_STORAGE);
    furi_record_close(RECORD_NOTIFICATION);
    furi_message_queue_free(app->queue);
    furi_mutex_free(app->mutex);
    free(app);
}

int32_t flipperguard_app(void* p) {
    UNUSED(p);
    FgApp* app = fg_app_alloc();
    FgModel* model = &app->model;
    FgEvent event;
    bool running = true;

    while(running) {
        FuriStatus status =
            furi_message_queue_get(app->queue, &event, furi_ms_to_ticks(FG_TICK_MS));

        furi_mutex_acquire(app->mutex, FuriWaitForever);
        if(status == FuriStatusOk) {
            if(event.type == FgEventInput) {
                running = fg_input(app, &event.input);
            } else if(event.type == FgEventIr && app->ir) {
                fg_ir_handle(app, &event);
            } else if(event.type == FgEventNfcDetected) {
                fg_nfc_detected(app, event.protocol);
            } else if(event.type == FgEventNfcRead) {
                fg_nfc_read(app);
            }
            if(event.type == FgEventIr && !event.ir.decoded) {
                free(event.ir.timings);
                event.ir.timings = NULL;
            }
        }
        if(app->tx_done) {
            if(app->tx_thread) {
                furi_thread_join(app->tx_thread);
                furi_thread_free(app->tx_thread);
                app->tx_thread = NULL;
            }
            bool sent = app->tx_sent;
            app->tx_done = false;
            model->tx_in_progress = false;
            if(sent) fg_blink(app, false);
            else fg_blink(app, true);
        }
        if(app->poller &&
           furi_get_tick() - app->nfc_started > furi_ms_to_ticks(FG_NFC_TIMEOUT_MS)) {
            /* Tag was pulled away mid-read */
            fg_nfc_release(app);
            model->nfc.state = FgNfcFailed;
        }
        model->sweep_angle = (furi_get_tick() / furi_ms_to_ticks(30)) % 64;
        furi_mutex_release(app->mutex);
        view_port_update(app->view_port);

        bool radio_screen = model->screen == FgScreenRadar || model->screen == FgScreenScanner;
        if(running && radio_screen && model->radio_ok && !model->tx_in_progress) {
            fg_radio_sweep(app);
        } else if(running && model->screen == FgScreenDiag && !model->diag.count) {
            furi_delay_ms(FG_TICK_MS); /* let "Checking..." appear */
            FgDiag diag;
            fg_diag_run(&diag, app->storage, app->radio);
            furi_mutex_acquire(app->mutex, FuriWaitForever);
            model->diag = diag;
            model->scroll = 0;
            furi_mutex_release(app->mutex);
        }
    }

    fg_app_free(app); /* Back only exits from the menu, so the radio is already off */
    return 0;
}
