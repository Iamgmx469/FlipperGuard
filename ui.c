/*
 * Dark terminal theme: the whole screen is filled with black pixels and everything is
 * drawn in the lit backlight colour. All drawing happens in this file.
 */
#include "fg.h"
#include <string.h>

#define FG_BG ColorBlack
#define FG_FG ColorWhite

#define FG_ROWS     5
#define FG_TIP_ROWS 5

static const char* const fg_menu[] = {
    "Live Signal Radar",
    "Signal Scanner",
    "IR Detector",
    "NFC Inspector",
    "Signal History",
    "Hardware Diagnostics",
    "Security Tips",
};

typedef struct {
    const char* title;
    const char* const* lines;
    uint8_t count;
} FgTip;

/* Lines are pre-wrapped to fit the 128px screen */
static const char* const tip_sub[] = {
    "Gates, garages, sensors and",
    "car fobs often use Sub-GHz.",
    "RISK: fixed codes can be",
    "recorded and replayed.",
    "RISK: jamming can block a",
    "remote or alarm sensor.",
    "FIX: use rolling-code gear,",
    "check that doors really",
    "locked, update old openers.",
};
static const char* const tip_ir[] = {
    "TV, AC and audio remotes.",
    "RISK: no authentication, so",
    "any IR sender in line of",
    "sight can control a device.",
    "FIX: cover sensors on public",
    "screens, disable IR where",
    "the device allows it.",
};
static const char* const tip_nfc[] = {
    "Cards, tags, phones, keys.",
    "RISK: UID-only door systems",
    "can be fooled by a copy.",
    "RISK: unknown tags may hold",
    "malicious links.",
    "FIX: use encrypted cards",
    "(DESFire EV2/EV3), do not",
    "trust the UID as a secret.",
};
static const char* const tip_mfc[] = {
    "MIFARE Classic uses Crypto1,",
    "which is broken.",
    "RISK: cards can be cloned.",
    "FIX: ask the system owner to",
    "move to DESFire EV2/EV3 or",
    "another AES-based card.",
};
static const char* const tip_law[] = {
    "Only scan tags and systems",
    "you own or have permission",
    "to test.",
    "IR sends decoded commands.",
    "Sub-GHz sends static Princeton.",
    "Dynamic codes are blocked.",
    "NFC reads public tag info.",
    "Use only with permission.",
    "History is saved to your SD",
    "card, so guard it.",
};

static const FgTip fg_tips[] = {
    {"Sub-GHz radio", tip_sub, COUNT_OF(tip_sub)},
    {"Infrared", tip_ir, COUNT_OF(tip_ir)},
    {"NFC tags", tip_nfc, COUNT_OF(tip_nfc)},
    {"MIFARE Classic", tip_mfc, COUNT_OF(tip_mfc)},
    {"Stay legal", tip_law, COUNT_OF(tip_law)},
};

uint8_t fg_menu_count(void) {
    return COUNT_OF(fg_menu);
}

uint8_t fg_tip_count(void) {
    return COUNT_OF(fg_tips);
}

uint8_t fg_tip_lines(uint8_t tip) {
    return fg_tips[tip].count;
}

void fg_format_freq(char* out, size_t size, uint32_t hz) {
    snprintf(out, size, "%lu.%02lu", hz / 1000000, (hz % 1000000) / 10000);
}

/* sin(i * 2pi / 64) * 127 for the first quadrant */
static const int8_t fg_quarter[17] =
    {0, 12, 25, 37, 49, 60, 71, 81, 90, 98, 106, 112, 117, 122, 125, 126, 127};

static int fg_sin(uint8_t a) {
    a &= 63;
    if(a <= 16) return fg_quarter[a];
    if(a <= 32) return fg_quarter[32 - a];
    if(a <= 48) return -fg_quarter[a - 32];
    return -fg_quarter[64 - a];
}

static void fg_polar(int cx, int cy, int radius, uint8_t angle, int* x, int* y) {
    *x = cx + fg_sin(angle) * radius / 127; /* 0 = straight up, clockwise */
    *y = cy - fg_sin(angle + 16) * radius / 127;
}

/* Warning marker: a blinking solid triangle with "!" */
static void fg_warning(Canvas* canvas, int x, int y, uint32_t tick) {
    if((tick / 400) % 2) return;
    for(int row = 0; row < 7; row++) {
        canvas_draw_line(canvas, x + 6 - row, y + row, x + 6 + row, y + row);
    }
    canvas_set_color(canvas, FG_BG);
    canvas_draw_line(canvas, x + 6, y + 2, x + 6, y + 4);
    canvas_draw_dot(canvas, x + 6, y + 6);
    canvas_set_color(canvas, FG_FG);
}

static void fg_header(Canvas* canvas, const char* title) {
    char text[32];
    snprintf(text, sizeof(text), ">%s", title);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 1, 9, text);
    canvas_draw_line(canvas, 0, 11, 127, 11);
    canvas_set_font(canvas, FontSecondary);
}

/* Highlighted list row */
static void fg_row(Canvas* canvas, int y, const char* text, bool selected) {
    if(selected) {
        canvas_draw_box(canvas, 0, y - 8, 124, 10);
        canvas_set_color(canvas, FG_BG);
    }
    canvas_draw_str(canvas, 3, y, text);
    canvas_set_color(canvas, FG_FG);
}

static uint8_t fg_first_row(uint8_t selected) {
    return selected >= FG_ROWS ? selected - FG_ROWS + 1 : 0;
}

static void fg_scrollbar(Canvas* canvas, uint8_t position, uint8_t total) {
    if(total < 2) return;
    int y = 13 + (position * 45) / (total - 1);
    canvas_draw_box(canvas, 126, y, 2, 6);
}

/* Five ascending bars: -90 dBm lights one, -50 dBm or better lights all */
static void fg_bars(Canvas* canvas, int x, int bottom, int rssi) {
    for(int i = 0; i < 5; i++) {
        int height = 3 + i * 2;
        if(rssi >= -90 + i * 10) {
            canvas_draw_box(canvas, x + i * 4, bottom - height, 3, height);
        } else {
            canvas_draw_line(canvas, x + i * 4, bottom - 1, x + i * 4 + 2, bottom - 1);
        }
    }
}

static void fg_draw_menu(Canvas* canvas, const FgModel* model) {
    fg_header(canvas, "FlipperGuard_");
    uint8_t first = fg_first_row(model->menu_index);
    for(uint8_t i = 0; i < FG_ROWS && first + i < COUNT_OF(fg_menu); i++) {
        fg_row(canvas, 21 + i * 10, fg_menu[first + i], first + i == model->menu_index);
    }
    fg_scrollbar(canvas, model->menu_index, COUNT_OF(fg_menu));
}

static void fg_draw_radar(Canvas* canvas, const FgModel* model) {
    const int cx = 31, cy = 32, radius = 30;
    char text[32];
    int x, y;

    canvas_draw_circle(canvas, cx, cy, radius);
    canvas_draw_circle(canvas, cx, cy, radius * 2 / 3);
    canvas_draw_circle(canvas, cx, cy, radius / 3);
    for(int i = -radius; i <= radius; i += 4) {
        canvas_draw_dot(canvas, cx + i, cy);
        canvas_draw_dot(canvas, cx, cy + i);
    }

    /* Sweep arm with a short dotted trail */
    fg_polar(cx, cy, radius, model->sweep_angle, &x, &y);
    canvas_draw_line(canvas, cx, cy, x, y);
    for(int r = 4; r < radius; r += 3) {
        fg_polar(cx, cy, r, model->sweep_angle + 61, &x, &y);
        canvas_draw_dot(canvas, x, y);
    }

    /* Blips: angle = position in the frequency list, closer to centre = stronger */
    for(uint8_t i = 0; i < FG_FREQ_COUNT; i++) {
        const FgChannel* channel = &model->channel[i];
        if(!channel->hit_tick || model->tick - channel->hit_tick > FG_HOLD_MS) continue;
        int distance = (-30 - channel->hit_rssi) * radius / 70;
        distance = CLAMP(distance, radius - 3, 5);
        fg_polar(cx, cy, distance, i * (64 / FG_FREQ_COUNT), &x, &y);
        if(model->tick - channel->hit_tick < FG_HOLD_MS / 2) {
            canvas_draw_disc(canvas, x, y, 2);
        } else {
            canvas_draw_circle(canvas, x, y, 2);
        }
    }

    canvas_set_font(canvas, FontPrimary);
    if(!model->radio_ok) {
        canvas_draw_str(canvas, 65, 20, "RADIO ERR");
        fg_warning(canvas, 90, 30, model->tick);
        return;
    }

    const FgChannel* best =
        model->strongest < FG_FREQ_COUNT ? &model->channel[model->strongest] : NULL;
    bool live = best && model->tick - best->hit_tick <= FG_HOLD_MS;
    if(best) {
        fg_format_freq(text, sizeof(text), fg_frequencies[model->strongest]);
        canvas_draw_str(canvas, 65, 9, text);
        canvas_set_font(canvas, FontSecondary);
        snprintf(text, sizeof(text), "%d dBm", best->hit_rssi);
        canvas_draw_str(canvas, 65, 18, text);
        fg_bars(canvas, 108, 23, best->hit_rssi);
        if(live) fg_warning(canvas, 115, 0, model->tick);
    } else {
        canvas_draw_str(canvas, 65, 9, "LISTENING");
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str(canvas, 65, 18, "no signal");
    }

    canvas_set_font(canvas, FontSecondary);
    canvas_draw_line(canvas, 64, 25, 127, 25);
    uint8_t shown = 0;
    for(uint8_t i = 0; i < model->history_count && shown < 3; i++) {
        const FgEntry* entry = &model->history[i];
        if(entry->kind != FgKindSubGhz) continue;
        /* "HH:MM 433.92": value begins with the frequency */
        snprintf(text, sizeof(text), "%.5s %.6s", entry->time + 11, entry->value);
        canvas_draw_str(canvas, 65, 34 + shown * 9, text);
        shown++;
    }
    snprintf(text, sizeof(text), "<thr %d>", model->threshold);
    canvas_draw_str(canvas, 70, 63, text);
}

static void fg_draw_scanner(Canvas* canvas, const FgModel* model) {
    char text[32];
    char freq[12];
    fg_header(canvas, "Sub-GHz Scan");
    if(model->subghz_can_send) canvas_draw_str(canvas, 88, 11, "HOLD OK");
    if(!model->radio_ok) {
        canvas_draw_str(canvas, 3, 30, "Radio unavailable");
        fg_warning(canvas, 110, 22, model->tick);
        return;
    }
    uint8_t first = MIN(model->scroll, FG_FREQ_COUNT - FG_ROWS);
    for(uint8_t i = 0; i < FG_ROWS; i++) {
        const FgChannel* channel = &model->channel[first + i];
        int y = 21 + i * 10;
        fg_format_freq(freq, sizeof(freq), fg_frequencies[first + i]);
        canvas_draw_str(canvas, 1, y, freq);
        if(!channel->valid) {
            canvas_draw_str(canvas, 44, y, "n/a");
            continue;
        }
        snprintf(text, sizeof(text), "%d", channel->rssi);
        canvas_draw_str(canvas, 40, y, text);
        /* Live level as a bar, peak as a tick mark */
        int width = CLAMP((channel->rssi - FG_RSSI_FLOOR) * 56 / 70, 56, 0);
        int peak = CLAMP((channel->peak - FG_RSSI_FLOOR) * 56 / 70, 56, 0);
        if(width) canvas_draw_box(canvas, 62, y - 6, width, 5);
        canvas_draw_line(canvas, 62 + peak, y - 7, 62 + peak, y);
        if(channel->rssi >= model->threshold) fg_warning(canvas, 112, y - 7, model->tick);
    }
    fg_scrollbar(canvas, first, FG_FREQ_COUNT - FG_ROWS + 1);
}

static void fg_draw_ir(Canvas* canvas, const FgModel* model) {
    char text[32];
    fg_header(canvas, "IR Detector");
    if(!model->ir.count) {
        canvas_draw_str(canvas, 3, 28, "Waiting for a remote...");
        canvas_draw_str(canvas, 3, 40, "Point it at the top edge");
        for(uint32_t i = 0; i <= (model->tick / 300) % 8; i++) {
            canvas_draw_box(canvas, 3 + i * 6, 52, 4, 4);
        }
        return;
    }
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 3, 23, model->ir.protocol);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 3, 34, model->ir.line1);
    canvas_draw_str(canvas, 3, 44, model->ir.line2);
    snprintf(text, sizeof(text), "Logged: %lu", model->ir.count);
    canvas_draw_str(canvas, 3, 62, text);
    canvas_draw_str(canvas, 3, 62, model->ir.can_send ? "OK: Send  >: Tips" : ">: Tips");
    if(model->ir.warning) fg_warning(canvas, 112, 16, model->tick);
}

static void fg_draw_nfc(Canvas* canvas, const FgModel* model) {
    const FgNfcInfo* nfc = &model->nfc;
    fg_header(canvas, "NFC Inspector");
    if(nfc->state == FgNfcScanning || nfc->state == FgNfcReading) {
        canvas_draw_str(
            canvas, 3, 26, nfc->state == FgNfcScanning ? "Hold a tag to" : "Reading...");
        canvas_draw_str(
            canvas, 3, 36, nfc->state == FgNfcScanning ? "the Flipper's back" : "keep it still");
        int ring = (model->tick / 150) % 18;
        canvas_draw_circle(canvas, 106, 36, 3 + ring);
        canvas_draw_disc(canvas, 106, 36, 2);
        return;
    }
    if(nfc->state == FgNfcFailed) {
        canvas_draw_str(canvas, 3, 30, "Could not read the tag");
        canvas_draw_str(canvas, 3, 62, "OK: retry");
        fg_warning(canvas, 112, 36, model->tick);
        return;
    }
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 1, 22, nfc->type);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 1, 33, "UID:");
    canvas_draw_str(canvas, 1, 42, nfc->uid);
    canvas_draw_str(canvas, 1, 52, nfc->extra);
    canvas_draw_str(canvas, 1, 62, "OK: rescan");
    canvas_draw_str(canvas, 92, 62, "Tips >");
    if(nfc->warning) fg_warning(canvas, 112, 25, model->tick);
}

static void fg_entry_label(const FgEntry* entry, char* out, size_t size) {
    static const char* const tags[] = {"RF", "IR", "NF"};
    snprintf(out, size, "%.5s %s %s", entry->time + 11, tags[entry->kind], entry->value);
}

static void fg_draw_history(Canvas* canvas, const FgModel* model) {
    char text[56];
    fg_header(canvas, model->sd_error ? "History (SD ERR)" : "Signal History");
    if(!model->history_count) {
        canvas_draw_str(canvas, 3, 32, "Nothing detected yet");
        return;
    }
    uint8_t first = fg_first_row(model->history_index);
    for(uint8_t i = 0; i < FG_ROWS && first + i < model->history_count; i++) {
        fg_entry_label(&model->history[first + i], text, sizeof(text));
        text[24] = '\0';
        fg_row(canvas, 21 + i * 10, text, first + i == model->history_index);
    }
    fg_scrollbar(canvas, model->history_index, model->history_count);
}

static void fg_draw_history_detail(Canvas* canvas, const FgModel* model) {
    static const char* const kinds[] = {"Sub-GHz signal", "Infrared signal", "NFC tag"};
    char text[32];
    const FgEntry* entry = &model->history[model->history_index];
    fg_header(canvas, kinds[entry->kind]);
    canvas_draw_str(canvas, 3, 22, entry->time);
    canvas_draw_str(canvas, 3, 33, entry->value);
    if(entry->kind == FgKindSubGhz) {
        if(entry->protocol[0]) {
            char frequency[12];
            fg_format_freq(frequency, sizeof(frequency), entry->frequency);
            if(strncmp(entry->protocol, "RAW", 3) == 0) {
                snprintf(text, sizeof(text), "RAW %sMHz %up", frequency, entry->raw_count);
            } else {
                snprintf(text, sizeof(text), "%.10s %sMHz", entry->protocol, frequency);
            }
            canvas_draw_str(canvas, 3, 44, text);
        } else {
            canvas_draw_str(canvas, 3, 44, "Legacy capture");
        }
        if(strncmp(entry->protocol, "RAW", 3) == 0 && entry->raw_preview_count) {
            int length = snprintf(text, sizeof(text), "%+ld %+ld %+ld",
                (long)entry->raw_preview[0],
                (long)(entry->raw_preview_count > 1 ? entry->raw_preview[1] : 0),
                (long)(entry->raw_preview_count > 2 ? entry->raw_preview[2] : 0));
            if(length > 0) canvas_draw_str(canvas, 3, 55, text);
        } else if(entry->rssi) {
            snprintf(text, sizeof(text), "%d dBm", entry->rssi);
            canvas_draw_str(canvas, 3, 55, text);
        }
        canvas_draw_str(canvas, 3, 63,
            model->tx_in_progress ? "Transmitting..." :
            (strcmp(entry->protocol, "RAW_LOCKED") == 0 ? "Dynamic: replay blocked" :
             (entry->tx_supported ? "OK: Replay" : "TX unavailable")));
    } else if(entry->kind == FgKindIr) {
        if(entry->ir_raw_path[0]) {
            snprintf(text, sizeof(text), "RAW %lukHz %u%%",
                (unsigned long)(entry->ir_frequency / 1000U),
                entry->ir_duty_percent);
            canvas_draw_str(canvas, 3, 44, text);
        } else {
            canvas_draw_str(canvas, 3, 44, entry->protocol);
        }
        canvas_draw_str(canvas, 3, 63,
                        entry->ir_supported ? "OK: Transmit" : "Capture only");
    } else {
        canvas_draw_str(canvas, 3, 63, "NFC: read only");
    }
}

static void fg_draw_clear(Canvas* canvas, const FgModel* model) {
    fg_header(canvas, "Clear history?");
    canvas_draw_str(canvas, 3, 28, "Deletes the log files");
    canvas_draw_str(canvas, 3, 38, "on the SD card.");
    canvas_draw_str(canvas, 3, 62, "OK: delete   Back: keep");
    fg_warning(canvas, 112, 24, model->tick);
}

static void fg_draw_diag(Canvas* canvas, const FgModel* model) {
    fg_header(canvas, "Diagnostics");
    if(!model->diag.count) {
        canvas_draw_str(canvas, 3, 32, "Checking hardware...");
        return;
    }
    for(uint8_t i = 0; i < FG_ROWS && model->scroll + i < model->diag.count; i++) {
        uint8_t line = model->scroll + i;
        canvas_draw_str(canvas, 3, 21 + i * 10, model->diag.text[line]);
        if(model->diag.warn[line]) fg_warning(canvas, 110, 14 + i * 10, model->tick);
    }
    fg_scrollbar(canvas, model->scroll, model->diag.count - FG_ROWS + 1);
}

static void fg_draw_tips(Canvas* canvas, const FgModel* model) {
    fg_header(canvas, "Security Tips");
    for(uint8_t i = 0; i < COUNT_OF(fg_tips); i++) {
        fg_row(canvas, 21 + i * 10, fg_tips[i].title, i == model->tip_index);
    }
}

static void fg_draw_tip_text(Canvas* canvas, const FgModel* model) {
    const FgTip* tip = &fg_tips[model->tip_index];
    fg_header(canvas, tip->title);
    for(uint8_t i = 0; i < FG_TIP_ROWS && model->scroll + i < tip->count; i++) {
        canvas_draw_str(canvas, 1, 21 + i * 10, tip->lines[model->scroll + i]);
    }
    if(tip->count > FG_TIP_ROWS) {
        fg_scrollbar(canvas, model->scroll, tip->count - FG_TIP_ROWS + 1);
    }
}

void fg_draw(Canvas* canvas, const FgModel* model) {
    canvas_clear(canvas);
    canvas_set_color(canvas, FG_BG);
    canvas_draw_box(canvas, 0, 0, 128, 64);
    canvas_set_color(canvas, FG_FG);
    canvas_set_font(canvas, FontSecondary);

    switch(model->screen) {
    case FgScreenMenu:
        fg_draw_menu(canvas, model);
        break;
    case FgScreenRadar:
        fg_draw_radar(canvas, model);
        break;
    case FgScreenScanner:
        fg_draw_scanner(canvas, model);
        break;
    case FgScreenIr:
        fg_draw_ir(canvas, model);
        break;
    case FgScreenNfc:
        fg_draw_nfc(canvas, model);
        break;
    case FgScreenHistory:
        fg_draw_history(canvas, model);
        break;
    case FgScreenHistoryDetail:
        fg_draw_history_detail(canvas, model);
        break;
    case FgScreenHistoryClear:
        fg_draw_clear(canvas, model);
        break;
    case FgScreenDiag:
        fg_draw_diag(canvas, model);
        break;
    case FgScreenTips:
        fg_draw_tips(canvas, model);
        break;
    case FgScreenTipText:
        fg_draw_tip_text(canvas, model);
        break;
    }
}
