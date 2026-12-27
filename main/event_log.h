// Included by main.c. Only the controller writes history. The USB task
// copies committed records with the same mutex and prints after unlocking.
#include <sys/time.h>
#include <strings.h>
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "history.h"

#if !CONFIG_PARTITION_TABLE_CUSTOM
#error "Select the custom partitions.csv table in menuconfig for Birdbox history"
#endif

static RTC_DATA_ATTR int64_t boot_us;
static RTC_DATA_ATTR bool light_fault;
static SemaphoreHandle_t history_mutex;
enum { PLAYER_IDLE, PLAYER_STARTING, PLAYER_PLAYING, PLAYER_COOLDOWN };
static atomic_int player_phase;
static const char *const labels[EVENT_COUNT] = {
    "CLEAR", "BOOT", "NIGHT_ENTER", "NIGHT_EXIT", "LIGHT_ERROR", "OK",
    "DARK_STOP", "SD_ERROR", "FILE_ERROR", "MP3_ERROR", "I2S_ERROR", "ADC_STOP", "PIR_SHORT",
    "PIR_WAIT", "PIR_DIRECT"
};

static int64_t rtc_time_us(void)
{
    struct timeval t;
    gettimeofday(&t, NULL);
    return (int64_t)t.tv_sec * 1000000 + t.tv_usec;
}

static event_t snapshot(enum event_kind kind, unsigned track)
{
    return (event_t){
        .magic = HISTORY_MAGIC, .seconds = (rtc_time_us() - boot_us) / 1000000,
        .track = (uint8_t)track, .track_high = track >> 8, .night = light_policy.night, .kind = kind,
        .mv = light_valid ? light_mv : -1,
        .volume = peripherals_on && filtered_volume >= 0 ?
            (atomic_load(&volume_gain_q15) * 100 + 16384) / 32768 : -1,
    };
}

static void show_history(unsigned count, const event_t *events, bool stats)
{
    unsigned counts[EVENT_COUNT] = {0};
    uint64_t ms = 0;
    if (!stats && !console_reply("Elapsed  Track Night Light(mV) Volume(%%) PIR(ms) Status")) return;
    for (unsigned n = 0; n < count; ++n) {
        const event_t *e = &events[n];
        ++counts[e->kind];
        ms += e->audio_ms;
        if (stats) continue;
        if (!usb_serial_jtag_is_connected()) return;
        char track[11] = "-", mv[8] = "-", volume[8] = "-";
        if (event_track(e)) snprintf(track, sizeof(track), "%" PRIu32, event_track(e));
        if (e->mv >= 0) snprintf(mv, sizeof(mv), "%d", e->mv);
        if (e->volume >= 0) snprintf(volume, sizeof(volume), "%d", e->volume);
        unsigned s = e->seconds;
        char pulse[10] = "-";
        if (e->pir_time & 0x7fff)
            snprintf(pulse, sizeof(pulse), "%s%u", e->pir_time & 0x8000 ? ">=" : "",
                     (e->pir_time & 0x7fffu) - 1);
        if (!console_reply("%02u:%02u:%02u %5s %5s %9s %9s %7s %s", s/3600, s/60%60,
                           s%60, track, e->night ? "YES" : "NO", mv, volume, pulse,
                           labels[e->kind])) return;
    }
    if (stats) {
        static const char *const phases[] = {"idle", "starting", "playing", "cooldown"};
        console_reply("Player: %s", phases[atomic_load(&player_phase)]);
        console_reply("Boots: %u  Completed: %u  Dark stops: %u  Night entries: %u",
                      counts[BOOTED], counts[PLAY_OK], counts[DARK_STOP], counts[NIGHT_ENTER]);
        console_reply("Playback errors: %u  Light faults: %u  Audio: %" PRIu64 " s",
                      counts[SD_ERROR]+counts[FILE_ERROR]+counts[MP3_ERROR]+counts[I2S_ERROR]+counts[ADC_STOP],
                      counts[LIGHT_ERROR], ms/1000);
    }
    console_reply("Retained: %u/%u", count, CAPACITY);
}

// A NULL entry requests a chronological copy. No serial I/O while locked.
static bool history_locked(event_t *entry, event_t **copy, unsigned *count)
{
    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "history");
    const void *data;
    esp_partition_mmap_handle_t map;
    if (!part || part->size != SLOTS * sizeof(event_t) ||
        esp_partition_mmap(part, 0, part->size, ESP_PARTITION_MMAP_DATA, &data, &map) != ESP_OK) {
        return false;
    }
    history_t h;
    history_scan(&h, data);
    if (!entry && h.count) {
        const event_t *slots = data;
        *count = h.count;
        *copy = malloc(h.count * sizeof(event_t));
        if (*copy) {
            for (unsigned i = 0; i < h.count; ++i)
                (*copy)[i] = slots[h.newest_first[h.count - 1 - i]];
        }
    }
    esp_partition_munmap(map);
    if (!entry) return !h.count || *copy != NULL;
    entry->sequence = h.sequence + 1;
    entry->crc = esp_rom_crc32_le(0, (const uint8_t *)entry, sizeof(*entry)-4);
    size_t offset = h.next * sizeof(*entry);
    esp_err_t err = ESP_OK;
    if (h.next % SECTOR_SLOTS == 0) err = esp_partition_erase_range(part, offset, 4096);
    if (err == ESP_OK) err = esp_partition_write(part, offset, entry, sizeof(*entry));
    return err == ESP_OK;
}

static bool history_access(event_t *entry, bool stats)
{
    event_t *copy = NULL;
    unsigned count = 0;
    xSemaphoreTake(history_mutex, portMAX_DELAY);
    bool ok = history_locked(entry, &copy, &count);
    xSemaphoreGive(history_mutex);
    if (!ok) ESP_LOGE(TAG, "History %s failed", entry ? "write" : "read");
    if (!entry && ok) show_history(count, copy, stats);
    free(copy);
    return ok;
}

static void log_sensors(void)
{
    if (light_valid && saved_night != light_policy.night) {
        saved_night = light_policy.night;
        event_t e = snapshot(saved_night ? NIGHT_ENTER : NIGHT_EXIT, 0);
        history_access(&e, false);
    }
    if (!light_valid && !light_fault) {
        event_t e = snapshot(LIGHT_ERROR, 0);
        history_access(&e, false);
    }
    light_fault = !light_valid;
}
