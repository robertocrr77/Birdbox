#include <errno.h>
#include <stdatomic.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "driver/i2s_std.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_adc/adc_oneshot.h"
#include "driver/spi_common.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "mp3dec.h"

// Verified exposed header pins; keep synchronized with README.md.
#define AUDIO_DIN GPIO_NUM_1
#define AUDIO_BCLK GPIO_NUM_2
#define AUDIO_LRC GPIO_NUM_3
#define SD_CS GPIO_NUM_18
#define SD_MOSI GPIO_NUM_19
#define SD_CLK GPIO_NUM_20
#define SD_MISO GPIO_NUM_21
#define PIR_INPUT GPIO_NUM_0
#define PIR_POLL_MS 20
// 1 enables motion-triggered audio; 0 runs only the sensor monitor.
#define ENABLE_AUDIO_PLAYBACK 1
static atomic_bool debug_enabled;
static atomic_bool refresh_debug;
static void set_debug(bool enabled);
static bool console_reply(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// Potentiometer full-scale ceiling; keep conservative for the small speaker.
#define VOLUME_PERCENT 30
#define VOLUME_ADC_CHANNEL ADC_CHANNEL_5 // ADC1 channel 5 = exposed GPIO5
#define VOLUME_POLL_MS 50
#define VOLUME_ADC_MIN 40
#define VOLUME_ADC_MAX 4000
#if VOLUME_PERCENT < 0 || VOLUME_PERCENT > 100
#error VOLUME_PERCENT must be between 0 and 100
#endif
// 120 ms at 48 kHz: covers measured ~39 ms SD read stalls with margin.
// 12 x 480 stereo 16-bit frames consume 23,040 bytes of DMA sample memory.
#define DMA_DESCRIPTORS 12
#define DMA_FRAMES 480

#define DECODER_LOGI(...) do { if (debug_enabled) { ESP_LOGI(__VA_ARGS__); } } while (0)

typedef struct {
    uint64_t read_us, decode_us, prepare_us, pace_us, audio_us;
    uint64_t max_read_us, max_decode_us, max_feed_gap_us;
    unsigned frames, over_budget, long_feed_gaps;
    int64_t last_write_end, last_report;
} timing_t;

static void report_timing(timing_t *t)
{
    if (!t->frames) return;
    DECODER_LOGI("audio_diag", "frames=%u audio/frame=%" PRIu64 "us | SD avg/max=%" PRIu64 "/%" PRIu64
             "us | decode avg/max=%" PRIu64 "/%" PRIu64 "us",
             t->frames, t->audio_us / t->frames, t->read_us / t->frames,
             t->max_read_us, t->decode_us / t->frames, t->max_decode_us);
    DECODER_LOGI("audio_diag", "prepare+pace avg=%" PRIu64 "us | over-budget=%u | max feed gap=%" PRIu64
             "us | gaps exceeding DMA capacity=%u",
             (t->prepare_us + t->pace_us) / t->frames, t->over_budget,
             t->max_feed_gap_us, t->long_feed_gaps);
    int64_t last_write = t->last_write_end;
    *t = (timing_t){.last_write_end = last_write, .last_report = esp_timer_get_time()};
}

#include "playlist.h"
#include "motion.h"
#if CONFIG_FATFS_LFN_NONE
#error "Enable FatFS long filenames (stack or heap) for numbered tracks above 999"
#endif

static const char *TAG = "birdbox";
static uint8_t input[16384];
static int16_t pcm[2304];
static int16_t stereo[2304];
static i2s_chan_handle_t tx;
static bool tx_enabled;
static int current_rate = 32000;
static atomic_int volume_gain_q15 = 0; // Start muted until the first valid ADC reading.


#include "v2_sensing.h"
#include "event_log.h"
#include "console.h"

static enum event_kind outcome;
static uint64_t played_us;

static esp_err_t write_audio(const int16_t *data, size_t bytes)
{
    size_t written = 0;
    esp_err_t err = i2s_channel_write(tx, data, bytes, &written, 2000);
    return err != ESP_OK ? err : (written == bytes ? ESP_OK : ESP_FAIL);
}

static void silence(unsigned seconds)
{
    memset(stereo, 0, sizeof(stereo));
    unsigned remaining = current_rate * seconds;
    while (remaining) {
        unsigned count = remaining > 1152 ? 1152 : remaining;
        esp_err_t err = write_audio(stereo, count * 2 * sizeof(int16_t));
        if (err != ESP_OK) {
            outcome = I2S_ERROR;
            ESP_LOGW(TAG, "Silence drain failed: %s; continuing shutdown", esp_err_to_name(err));
            break;
        }
        remaining -= count;
    }
}

static bool skip_id3(FILE *file)
{
    uint8_t header[10];
    size_t count = fread(header, 1, sizeof(header), file);
    if (count == sizeof(header) && memcmp(header, "ID3", 3) == 0) {
        if ((header[6] | header[7] | header[8] | header[9]) & 0x80) return false;
        long size = ((long)header[6] << 21) | ((long)header[7] << 14)
                    | ((long)header[8] << 7) | header[9];
        if (header[3] == 4 && (header[5] & 0x10)) size += 10;
        return fseek(file, 10 + size, SEEK_SET) == 0;
    }
    return fseek(file, 0, SEEK_SET) == 0;
}

static bool play_mp3(unsigned *track)
{
    outcome = FILE_ERROR;
    char path[sizeof("/sdcard/4294967295_mono.mp3")];
    FILE *file;
    for (;;) {
        snprintf(path, sizeof(path), "/sdcard/%u_mono.mp3", *track);
        file = fopen(path, "rb");
        if (file) break;
        int error = errno;
        if (playlist_wrap(track, error == ENOENT)) {
            next_track = playlist_after(*track);
            continue;
        }
        if (*track == 1 && error == ENOENT) next_track = 1;
        ESP_LOGE(TAG, "Cannot open %s: %s. Check the card root directory.",
                 path, strerror(error));
        return false;
    }
    outcome = MP3_ERROR;
    bool ok = skip_id3(file);
    size_t available = 0;
    unsigned frames = 0;
    int previous_gain = 0;
    timing_t timing = {.last_report = esp_timer_get_time()};
    HMP3Decoder decoder = MP3InitDecoder();
    if (!decoder) {
        ESP_LOGE(TAG, "Cannot allocate Helix decoder");
        fclose(file);
        return false;
    }
    ESP_LOGI(TAG, "Playing %s (potentiometer volume; maximum %d%%)", path, VOLUME_PERCENT);
    int64_t fade_start = -1;
    enum event_kind fade_reason = DARK_STOP;
    int fade_gain = 0;
    bool faded_out = false;
    while (ok) {
        v2_sense();
        if ((!light_valid || light_policy.night) && fade_start < 0) {
            fade_start = esp_timer_get_time();
            fade_reason = light_valid ? DARK_STOP : ADC_STOP;
            fade_gain = previous_gain;
            ESP_LOGI(TAG, "Fading out for darkness or light ADC failure");
        }
        int64_t cycle_start = esp_timer_get_time();
        // Read ahead in larger chunks instead of a small SD read every frame.
        if (available < 4096 && !feof(file)) {
            available += fread(input + available, 1, sizeof(input) - available, file);
        }
        uint64_t read_us = esp_timer_get_time() - cycle_start;
        timing.read_us += read_us;
        if (read_us > timing.max_read_us) timing.max_read_us = read_us;
        if (ferror(file)) {
            outcome = SD_ERROR;
            ESP_LOGE(TAG, "SD read error; check card and wiring");
            ok = false;
            break;
        }
        if (available < 4) break;
        int sync = MP3FindSyncWord(input, (int)available);
        if (sync < 0) {
            if (feof(file)) break; // Trailing metadata is not audio.
            // Retain a possible partial sync word across the next refill.
            input[0] = input[available - 1];
            available = 1;
            continue;
        }
        if (sync) {
            available -= sync;
            memmove(input, input + sync, available);
        }
        if (available < 4) break;
        MP3FrameInfo info = {0};
        int header_error = MP3GetNextFrameInfo(decoder, &info, input);
        if (header_error != ERR_MP3_NONE) {
            --available;
            memmove(input, input + 1, available);
            continue;
        }
        if (info.bitrate <= 0 || info.samprate <= 0 || info.layer != 3) {
            ESP_LOGE(TAG, "Unsupported MP3 format (free-bitrate files are not supported)");
            ok = false;
            break;
        }
        // Ensure a complete standard Layer III frame before calling Helix;
        // its low-level side-info parser assumes enough input is present.
        size_t frame_bytes = (info.version == MPEG1 ? 144ULL : 72ULL)
                             * info.bitrate / info.samprate + ((input[2] >> 1) & 1);
        if (available < frame_bytes) {
            ESP_LOGE(TAG, "Truncated MP3 frame at end of file");
            ok = false;
            break;
        }
        unsigned char *next = input;
        int remaining = (int)available;
        int64_t decode_start = esp_timer_get_time();
        int decode_error = MP3Decode(decoder, &next, &remaining, pcm, 0);
        uint64_t decode_us = esp_timer_get_time() - decode_start;
        timing.decode_us += decode_us;
        if (decode_us > timing.max_decode_us) timing.max_decode_us = decode_us;
        if (remaining < 0 || remaining >= (int)available) {
            ESP_LOGE(TAG, "Helix decoder made no valid progress (%d)", decode_error);
            ok = false;
            break;
        }
        available = remaining;
        memmove(input, next, available);
        if (decode_error == ERR_MP3_MAINDATA_UNDERFLOW) continue;
        if (decode_error != ERR_MP3_NONE) {
            ESP_LOGE(TAG, "Helix MP3 decode error: %d", decode_error);
            ok = false;
            break;
        }
        MP3GetLastFrameInfo(decoder, &info);
        if ((info.nChans != 1 && info.nChans != 2) || info.bitsPerSample != 16
            || info.samprate < 8000 || info.samprate > 48000
            || info.outputSamps <= 0 || info.outputSamps > 2304) {
            ESP_LOGE(TAG, "Unsupported MP3 frame format");
            ok = false;
            break;
        }
        if (frames == 0) DECODER_LOGI(TAG, "MP3: %d Hz, %d channel(s), %d kbps",
                                 info.samprate, info.nChans, info.bitrate / 1000);
        if (current_rate != info.samprate) {
            esp_err_t err = i2s_channel_disable(tx);
            i2s_std_clk_config_t clock = I2S_STD_CLK_DEFAULT_CONFIG(info.samprate);
            if (err == ESP_OK) {
                tx_enabled = false;
                err = i2s_channel_reconfig_std_clock(tx, &clock);
                if (err == ESP_OK) err = i2s_channel_enable(tx);
            }
            if (err != ESP_OK) {
                outcome = I2S_ERROR;
                ESP_LOGE(TAG, "I2S sample-rate change to %d Hz failed: %s",
                         info.samprate, esp_err_to_name(err));
                ok = false;
                break;
            }
            tx_enabled = true;
            current_rate = info.samprate;
            timing.last_write_end = 0; // Clock changes intentionally interrupt DMA.
        }
        int samples = info.outputSamps / info.nChans;
        int target_gain = atomic_load_explicit(&volume_gain_q15, memory_order_relaxed);
        if (fade_start >= 0) {
            int64_t elapsed = esp_timer_get_time() - fade_start;
            target_gain = elapsed >= LIGHT_FADE_US ? 0 :
                (int)((int64_t)fade_gain * (LIGHT_FADE_US - elapsed) / LIGHT_FADE_US);
        }
        for (int i = 0; i < samples; ++i) {
            // Mix to mono and duplicate so either amplifier channel works.
            int32_t sample = pcm[i * info.nChans];
            if (info.nChans == 2) sample = (sample + pcm[2 * i + 1]) / 2;
            // Ramp over this frame to avoid clicks when moving the knob.
            int gain = previous_gain + (target_gain - previous_gain) * (i + 1) / samples;
            int16_t quiet = sample * gain / 32768;
            stereo[2 * i] = quiet;
            stereo[2 * i + 1] = quiet;
        }
        previous_gain = target_gain;
        int64_t write_start = esp_timer_get_time();
        uint64_t prepare_us = write_start - cycle_start;
        if (timing.last_write_end) {
            uint64_t gap = write_start - timing.last_write_end;
            if (gap > timing.max_feed_gap_us) timing.max_feed_gap_us = gap;
            // Conservative warning, not a hardware underrun counter: the real
            // queue may contain less than the maximum configured DMA capacity.
            uint64_t capacity_us = (uint64_t)DMA_DESCRIPTORS * DMA_FRAMES * 1000000 / current_rate;
            if (gap > capacity_us) ++timing.long_feed_gaps;
        }
        esp_err_t err = write_audio(stereo, samples * 2 * sizeof(int16_t));
        timing.last_write_end = esp_timer_get_time();
        if (err != ESP_OK) {
            outcome = I2S_ERROR;
            ESP_LOGE(TAG, "I2S write failed: %s", esp_err_to_name(err));
            ok = false;
            break;
        }
        played_us += (uint64_t)samples * 1000000 / info.samprate;
        ++frames;
        if (fade_start >= 0 && target_gain == 0) {
            faded_out = true;
            break;
        }
        // Blocking I2S writes pace playback and let the idle task run once
        // DMA fills; no extra 10 ms sleep is needed after each audio frame.
        uint64_t pace_us = 0;
        uint64_t audio_us = (uint64_t)samples * 1000000 / info.samprate;
        timing.prepare_us += prepare_us;
        timing.pace_us += pace_us;
        timing.audio_us += audio_us;
        ++timing.frames;
        if (prepare_us + pace_us > audio_us) ++timing.over_budget;
        if (esp_timer_get_time() - timing.last_report >= 5000000) report_timing(&timing);
    }
    report_timing(&timing);
    MP3FreeDecoder(decoder);
    fclose(file);
    if (frames == 0) {
        ESP_LOGE(TAG, "No playable MP3 frames found");
        ok = false;
    }
    if (ok) outcome = fade_start < 0 ? PLAY_OK : fade_reason;
    ESP_LOGI(TAG, "Playback %s (%u frames)",
             !ok ? "failed" : faded_out ? "stopped after light-triggered fade" : "finished", frames);
    return ok;
}

static sdmmc_card_t *active_card;
static int active_host;
static bool spi_initialized;

static bool v2_audio_start(void)
{
    outcome = I2S_ERROR;
    if (tx) {
        ESP_LOGE(TAG, "Previous I2S channel still needs cleanup");
        return false;
    }
    ESP_ERROR_CHECK(gpio_set_level(PERIPH_EN, 1));
    peripherals_on = true;
    filtered_volume = -1;
    atomic_store(&volume_gain_q15, 0);
    vTaskDelay(pdMS_TO_TICKS(200)); // Provisional rail/SD stabilization; verify hardware.
    outcome = SD_ERROR;
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.max_freq_khz = 4000; // Conservative for jumper-wire prototypes.
    spi_bus_config_t bus = {
        .mosi_io_num = SD_MOSI, .miso_io_num = SD_MISO, .sclk_io_num = SD_CLK,
        .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = 4096,
    };
    esp_err_t err = spi_bus_initialize(host.slot, &bus, SDSPI_DEFAULT_DMA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SPI initialization failed: %s", esp_err_to_name(err));
        return false;
    }
    active_host = host.slot;
    spi_initialized = true;
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.gpio_cs = SD_CS;
    slot.host_id = host.slot;
    esp_vfs_fat_sdmmc_mount_config_t mount = {
        .format_if_mount_failed = false, .max_files = 2,
        .allocation_unit_size = 16 * 1024,
    };
    active_card = NULL;
    ESP_LOGI(TAG, "SD: CS=18 MOSI=19 CLK=20 MISO=21");
    err = esp_vfs_fat_sdspi_mount("/sdcard", &host, &slot, &mount, &active_card);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SD mount failed: %s. Check FAT32, 3V3 and wiring; next motion retries.",
                 esp_err_to_name(err));
        return false;
    }
    ESP_LOGI(TAG, "SD mounted (card contents are never auto-formatted)");
    if (debug_enabled) sdmmc_card_print_info(stdout, active_card);
    active_host = host.slot;
    outcome = I2S_ERROR;
    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    channel.dma_desc_num = DMA_DESCRIPTORS;
    channel.dma_frame_num = DMA_FRAMES;
    channel.auto_clear = true;
    err = i2s_new_channel(&channel, &tx, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2S allocation failed: %s", esp_err_to_name(err));
        return false;
    }
    i2s_std_config_t config = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(32000),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                       I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED, .bclk = AUDIO_BCLK, .ws = AUDIO_LRC,
            .dout = AUDIO_DIN, .din = I2S_GPIO_UNUSED, .invert_flags = {0},
        },
    };
    err = i2s_channel_init_std_mode(tx, &config);
    if (err == ESP_OK) err = i2s_channel_enable(tx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2S initialization failed: %s", esp_err_to_name(err));
        return false;
    }
    tx_enabled = true;
    current_rate = 32000;
    ESP_LOGI(TAG, "Audio: DIN=1 BCLK=2 LRC=3. Preparing motion-triggered playback.");
    DECODER_LOGI("audio_diag", "Decoder=Helix fixed-point; no artificial per-frame delay");
    DECODER_LOGI("audio_diag", "Timing every 5s; tick=%ums, DMA=%u frames. Feed gaps are estimates, not hardware underrun counts.",
             (unsigned)portTICK_PERIOD_MS, DMA_DESCRIPTORS * DMA_FRAMES);
    return true;
}

static void v2_audio_stop(void)
{
    if (tx) {
        // Drain the DMA with silence before disabling the amplifier rail.
        if (tx_enabled) {
            silence(1);
            esp_err_t err = i2s_channel_disable(tx);
            if (err == ESP_OK) tx_enabled = false;
            else ESP_LOGE(TAG, "I2S shutdown could not disable channel: %s", esp_err_to_name(err));
        }
        if (!tx_enabled) {
            esp_err_t err = i2s_del_channel(tx);
            if (err == ESP_OK) tx = NULL;
            else ESP_LOGE(TAG, "I2S shutdown could not delete channel: %s", esp_err_to_name(err));
        }
    }
    if (active_card) {
        ESP_ERROR_CHECK(esp_vfs_fat_sdcard_unmount("/sdcard", active_card));
        active_card = NULL;
    }
    if (spi_initialized) {
        ESP_ERROR_CHECK(spi_bus_free(active_host));
        spi_initialized = false;
    }
    v2_safe_interfaces();
#ifndef BIRDBOX_BENCH_PREPOWER_SD
    ESP_ERROR_CHECK(gpio_set_level(PERIPH_EN, 0));
#endif
    peripherals_on = false;
    atomic_store(&volume_gain_q15, 0);
}

// Capture only the first falling edge, including during SD setup and audio.
static portMUX_TYPE pir_lock = portMUX_INITIALIZER_UNLOCKED;
static int64_t pir_fell_us;

static void pir_falling(void *arg)
{
    (void)arg;
    portENTER_CRITICAL_ISR(&pir_lock);
    if (!pir_fell_us) pir_fell_us = esp_timer_get_time();
    portEXIT_CRITICAL_ISR(&pir_lock);
}

static int64_t observed_high(int64_t start, bool *high)
{
    portENTER_CRITICAL(&pir_lock);
    int64_t now = esp_timer_get_time();
    if (!pir_fell_us && !gpio_get_level(PIR_INPUT)) pir_fell_us = now;
    *high = !pir_fell_us;
    int64_t end = *high ? now : pir_fell_us;
    portEXIT_CRITICAL(&pir_lock);
    return end - start;
}

static void v2_play_trigger(void)
{
    portENTER_CRITICAL(&pir_lock);
    pir_fell_us = 0;
    int64_t start = esp_timer_get_time();
    portEXIT_CRITICAL(&pir_lock);
    bool high;
    int64_t duration;
    pir_action_t action;
    // If someone enters before the door admits enough light, watch only the same
    // HIGH pulse. Never queue a trigger after it falls. Keep the rail off.
    v2_sense_now();
    for (;;) {
        duration = observed_high(start, &high);
        action = pir_action(high, duration, light_valid, light_policy);
        if (action != PIR_CHECK_LIGHT) break;
        service_clear();
        vTaskDelay(pdMS_TO_TICKS(PIR_POLL_MS));
        v2_sense();
    }
    log_sensors();
    if (action != PIR_PLAY) return;
    unsigned track = next_track;
    player_phase = PLAYER_STARTING;
    // Keep the existing consume-on-failure policy for hardware init errors.
    next_track = playlist_after(track);
    ESP_LOGI(TAG, "Motion accepted: trying track %u", track);
    played_us = 0;
    bool ready = v2_audio_start();
    bool ok = false;
    if (ready) {
        v2_sense_now();
        if (light_allows_start(light_policy, light_valid)) {
            player_phase = PLAYER_PLAYING;
            ok = play_mp3(&track);
        } else outcome = light_valid ? DARK_STOP : ADC_STOP;
    }
    // Cooldown remains three seconds after success, five after failure.
    int64_t cooldown_until = esp_timer_get_time() + (ok ? 3000000 : 5000000);
    event_t attempt = snapshot(outcome, track);
    duration = observed_high(start, &high);
    attempt.pir_time = motion_encode(duration, high);
    attempt.audio_ms = played_us / 1000;
    v2_audio_stop(); // DMA drain is included in cooldown.
    player_phase = PLAYER_COOLDOWN;
    attempt.kind = tx ? I2S_ERROR : outcome;
    history_access(&attempt, false);
    log_sensors();
    while (esp_timer_get_time() < cooldown_until) {
        service_clear();
        v2_sense();
        log_sensors();
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    player_phase = PLAYER_IDLE;
}

static void v2_controller(void *arg)
{
    (void)arg;
    bool resumed = esp_reset_reason() == ESP_RST_DEEPSLEEP && rtc_cookie == 0x42425832;
#ifndef BIRDBOX_USB_DEBUG
    bool motion = resumed && esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT1
                  && armed_for_high;
#endif
    if (!resumed) {
        next_track = 1;
        saved_night = light_fault = false;
        boot_us = rtc_time_us();
    }
    if (!next_track) next_track = 1;
    light_policy.night = saved_night;
    // Prepare OFF latch values before releasing deep-sleep holds.
    const gpio_config_t control_pins = {
        .pin_bit_mask = (1ULL << PERIPH_EN) | (1ULL << LIGHT_POWER),
        .mode = GPIO_MODE_INPUT_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_set_level(PERIPH_EN, 0));
    ESP_ERROR_CHECK(gpio_set_level(LIGHT_POWER, 0));
    ESP_ERROR_CHECK(gpio_config(&control_pins));
    ESP_ERROR_CHECK(gpio_hold_dis(PERIPH_EN));
    ESP_ERROR_CHECK(gpio_hold_dis(LIGHT_POWER));
    // EXT1 leaves its pad in RTC mode; restore digital access before rearming.
    ESP_ERROR_CHECK(rtc_gpio_deinit(PIR_INPUT));
    gpio_config_t pir = {.pin_bit_mask = 1ULL << PIR_INPUT, .mode = GPIO_MODE_INPUT,
                        .pull_up_en = GPIO_PULLUP_DISABLE, .pull_down_en = GPIO_PULLDOWN_DISABLE};
    ESP_ERROR_CHECK(gpio_config(&pir));
    ESP_ERROR_CHECK(gpio_install_isr_service(0));
    ESP_ERROR_CHECK(gpio_set_intr_type(PIR_INPUT, GPIO_INTR_NEGEDGE));
    ESP_ERROR_CHECK(gpio_isr_handler_add(PIR_INPUT, pir_falling, NULL));
    v2_safe_interfaces();
    v2_sensing_init();
#ifdef BIRDBOX_BENCH_PREPOWER_SD
    ESP_ERROR_CHECK(gpio_set_level(PERIPH_EN, 1));
#endif
    // Cold boot only: preserve silent startup and discard initial sensor edges.
    if (!resumed) vTaskDelay(pdMS_TO_TICKS(2000));
    v2_sense();
    if (!resumed) {
        event_t boot = snapshot(BOOTED, 0);
        history_access(&boot, false);
    }
    log_sensors();
    console_start();
#ifndef BIRDBOX_USB_DEBUG
    if (motion && ENABLE_AUDIO_PLAYBACK && light_valid)
        v2_play_trigger();
#endif
    int pir_level = gpio_get_level(PIR_INPUT);
    while (true) {
        service_clear();
#ifndef BIRDBOX_USB_DEBUG
        // Finish confirming darkness before losing the awake timer. Keep PIR
        // wake armed at night to sample hallway light as the door opens.
        if (!usb_serial_jtag_is_connected() &&
            (light_policy.night || light_policy.dark_since < 0)) v2_sleep(!light_valid);
#endif
        console_start();
        v2_sense();
        log_sensors();
        int level = gpio_get_level(PIR_INPUT);
        if (level && !pir_level) {
            if (ENABLE_AUDIO_PLAYBACK && light_valid) {
                v2_play_trigger();
                // Ignore motion during playback and cooldown. Require a fresh edge.
                level = gpio_get_level(PIR_INPUT);
            } else {
                ESP_LOGI(TAG, "Motion ignored: light_valid=%d audio_enabled=%d",
                         light_valid, ENABLE_AUDIO_PLAYBACK);
            }
        }
        pir_level = level;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

static void set_debug(bool enabled)
{
    debug_enabled = enabled;
    esp_log_level_set("*", enabled ? ESP_LOG_INFO : ESP_LOG_NONE);
    console_reply("DEBUG %s", enabled ? "ON" : "OFF");
    if (!enabled) return;
    refresh_debug = true;
#ifdef BIRDBOX_USB_DEBUG
    ESP_LOGI(TAG, "USB bench mode: motion playback enabled, staying awake");
#ifdef BIRDBOX_BENCH_PREPOWER_SD
    ESP_LOGI(TAG, "PERIPH_EN commanded HIGH before motion; GPIO22 readback=%d",
             gpio_get_level(PERIPH_EN));
#endif
#endif
    ESP_LOGI(TAG, "FW=birdbox-v2-light-log built %s %s; PIR=0 PERIPH_EN=22 LDR=4 EXCITE=14; max_volume=%d%%",
             __DATE__, __TIME__, VOLUME_PERCENT);
    ESP_LOGI(TAG, "Single motion, night >%d mV for 3s, day <%d mV", LIGHT_NIGHT_MV, LIGHT_DAY_MV);
}

void app_main(void)
{
    esp_log_level_set("*", ESP_LOG_NONE);
    history_mutex = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(history_mutex ? ESP_OK : ESP_ERR_NO_MEM);
    BaseType_t result = xTaskCreate(v2_controller, "v2_controller", 24576, NULL, 5, NULL);
    ESP_ERROR_CHECK(result == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
}
