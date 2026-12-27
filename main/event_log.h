// Included by main.c. Only the controller accesses flash and the console.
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
static const char *const labels[EVENT_COUNT] = {
    "CLEAR", "BOOT", "NIGHT_ENTER", "NIGHT_EXIT", "LIGHT_ERROR", "OK",
    "DARK_STOP", "SD_ERROR", "FILE_ERROR", "MP3_ERROR", "I2S_ERROR", "ADC_STOP"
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

static void show_history(const history_t *h, const event_t *slots, bool stats)
{
    unsigned counts[EVENT_COUNT] = {0};
    uint64_t ms = 0;
    if (!stats) puts("Elapsed  Track Night Light(mV) Volume(%) Status");
    for (unsigned n = h->count; n; --n) {
        const event_t *e = &slots[h->newest_first[n-1]];
        ++counts[e->kind];
        ms += e->audio_ms;
        if (stats) continue;
        char track[11] = "-", mv[8] = "-", volume[8] = "-";
        if (event_track(e)) snprintf(track, sizeof(track), "%" PRIu32, event_track(e));
        if (e->mv >= 0) snprintf(mv, sizeof(mv), "%d", e->mv);
        if (e->volume >= 0) snprintf(volume, sizeof(volume), "%d", e->volume);
        unsigned s = e->seconds;
        printf("%02u:%02u:%02u %5s %5s %9s %9s %s\n", s/3600, s/60%60, s%60,
               track, e->night ? "YES" : "NO", mv, volume, labels[e->kind]);
    }
    if (stats) {
        printf("Boots: %u  Completed: %u  Dark stops: %u  Night entries: %u\n",
               counts[BOOTED], counts[PLAY_OK], counts[DARK_STOP], counts[NIGHT_ENTER]);
        printf("Playback errors: %u  Light faults: %u  Audio: %" PRIu64 " s\n",
               counts[SD_ERROR]+counts[FILE_ERROR]+counts[MP3_ERROR]+counts[I2S_ERROR]+counts[ADC_STOP],
               counts[LIGHT_ERROR], ms/1000);
    }
    printf("Retained: %u/%u\n", h->count, CAPACITY);
}

// A NULL entry requests a read. CLEAR is a durable logical boundary.
static bool history_access(event_t *entry, bool stats)
{
    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "history");
    const void *data;
    esp_partition_mmap_handle_t map;
    if (!part || part->size != SLOTS * sizeof(event_t) ||
        esp_partition_mmap(part, 0, part->size, ESP_PARTITION_MMAP_DATA, &data, &map) != ESP_OK) {
        ESP_LOGE(TAG, "History unavailable; check partition table");
        return false;
    }
    history_t h;
    history_scan(&h, data);
    if (!entry) show_history(&h, data, stats);
    esp_partition_munmap(map);
    if (!entry) return true;
    entry->sequence = h.sequence + 1;
    entry->crc = esp_rom_crc32_le(0, (const uint8_t *)entry, sizeof(*entry)-4);
    size_t offset = h.next * sizeof(*entry);
    esp_err_t err = ESP_OK;
    if (h.next % SECTOR_SLOTS == 0) err = esp_partition_erase_range(part, offset, 4096);
    if (err == ESP_OK) err = esp_partition_write(part, offset, entry, sizeof(*entry));
    if (err != ESP_OK) ESP_LOGE(TAG, "History write failed: %s", esp_err_to_name(err));
    return err == ESP_OK;
}

static void log_sensors(void)
{
    if (saved_night != light_policy.night) {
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

static bool console_ready;
static void console_poll(void)
{
    static char line[16];
    static unsigned used;
    static int64_t confirm_until;
    if (!console_ready) {
        usb_serial_jtag_driver_config_t cfg = {.rx_buffer_size = 256, .tx_buffer_size = 1024};
        if (usb_serial_jtag_driver_install(&cfg) != ESP_OK) return;
        usb_serial_jtag_vfs_use_driver();
        console_ready = true;
    }
    char c;
    for (int i = 0; i < 64 && usb_serial_jtag_read_bytes(&c, 1, 0) == 1; ++i) {
        if (c != '\r' && c != '\n') {
            if (used < sizeof(line)) line[used++] = c ? c : '?';
            continue;
        }
        if (!used) continue;
        line[used < sizeof(line) ? used : 0] = 0;
        used = 0;
        int64_t now = esp_timer_get_time();
        if (confirm_until > now) {
            if (!strcasecmp(line, "Y")) {
                event_t e = snapshot(CLEARED, 0);
                puts(history_access(&e, false) ? "Log cleared" : "Clear failed");
            } else puts("Clear cancelled");
        } else if (!strcasecmp(line, "CLEAR")) {
            confirm_until = now + 15000000;
            puts("Clear history and stats? Y/N within 15 seconds");
            continue;
        } else if (!strcasecmp(line, "LOG") || !strcasecmp(line, "STATS")) {
            if (!history_access(NULL, !strcasecmp(line, "STATS"))) puts("History unavailable");
        } else if (!strcasecmp(line, "DEBUG")) {
            set_debug(!debug_enabled);
        } else if (!strcasecmp(line, "DEBUG ON") || !strcasecmp(line, "DEBUG OFF")) {
            set_debug(!strcasecmp(line, "DEBUG ON"));
        } else puts("Commands: LOG / STATS / CLEAR / DEBUG [ON|OFF]");
        confirm_until = 0;
    }
}
