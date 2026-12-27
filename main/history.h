#pragma once
#include <stdbool.h>
#include <stdint.h>

// On-flash v1. Append new status codes without renumbering existing ones.
enum event_kind {
    CLEARED, BOOTED, NIGHT_ENTER, NIGHT_EXIT, LIGHT_ERROR, PLAY_OK,
    DARK_STOP, SD_ERROR, FILE_ERROR, MP3_ERROR, I2S_ERROR, ADC_STOP, PIR_SHORT,
    PIR_WAIT, PIR_DIRECT, EVENT_COUNT
};
typedef struct {
    uint32_t magic, sequence, seconds, audio_ms;
    int16_t mv;
    int8_t volume;
    uint8_t track, night, kind;
    uint16_t pir_time; // Previously reserved, see motion_encode.
    uint32_t track_high; // Formerly zero-filled reserved bytes in v1 records.
    uint32_t crc;
} event_t;
_Static_assert(sizeof(event_t) == 32, "history format changed");
enum { CAPACITY = 1000, SLOTS = 2048, SECTOR_SLOTS = 4096 / sizeof(event_t) };
_Static_assert(SLOTS - SECTOR_SLOTS >= CAPACITY, "erase overlaps live history");
#define HISTORY_MAGIC 0x42580101u

static inline uint32_t event_track(const event_t *e)
{
    return (e->track_high << 8) | e->track;
}

static bool event_valid(const event_t *e)
{
    return e->magic == HISTORY_MAGIC && e->kind < EVENT_COUNT &&
           e->crc == esp_rom_crc32_le(0, (const uint8_t *)e, sizeof(*e) - 4);
}

// Recover without a frequently rewritten head pointer. Ignore torn writes.
typedef struct {
    uint32_t sequence;
    unsigned next, count;
    uint16_t newest_first[CAPACITY];
} history_t;

static void history_scan(history_t *h, const event_t *slots)
{
    h->sequence = h->next = h->count = 0;
    for (unsigned i = 0; i < SLOTS; ++i) {
        if (slots[i].sequence > h->sequence && event_valid(&slots[i])) {
            h->sequence = slots[i].sequence;
            h->next = (i + 1) % SLOTS;
        }
    }
    for (unsigned n = 1; n <= SLOTS && h->count < CAPACITY; ++n) {
        unsigned i = (h->next + SLOTS - n) % SLOTS;
        if (!event_valid(&slots[i])) continue;
        if (slots[i].kind == CLEARED) break;
        h->newest_first[h->count++] = i;
    }
    // Never program a partially written slot again. At a sector boundary
    // the writer erases the whole sector before using its first slot.
    while (h->next % SECTOR_SLOTS) {
        const uint8_t *p = (const uint8_t *)&slots[h->next];
        unsigned j = 0;
        while (j < sizeof(event_t) && p[j] == 0xff) ++j;
        if (j == sizeof(event_t)) break;
        h->next = (h->next + 1) % SLOTS;
    }
}
