#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "driver/rmt_tx.h"
#include "driver/rtc_io.h"
#include "driver/spi_master.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_err.h"
#include "esp_sleep.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mp3dec.h"

#define PERIPH_EN GPIO_NUM_22
#define PIR_GPIO GPIO_NUM_0
#define REFERENCE_GPIO GPIO_NUM_14
#define LIGHT_CHANNEL ADC_CHANNEL_4
#define ONBOARD_RGB_GPIO GPIO_NUM_8
#define LED_RMT_HZ 10000000
#define STATUS_INTERVAL_MS 5000
#define PIR_DEBOUNCE_MS 100
#define TRACK_COUNT 6
#define TEST_GAIN_PERCENT 30
#define SD_PIN_MASK (BIT64(18) | BIT64(19) | BIT64(20) | BIT64(21))

static void release_sd_pins(void)
{
    const gpio_config_t idle = {
        .pin_bit_mask = SD_PIN_MASK, .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE, .pull_down_en = GPIO_PULLDOWN_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&idle));
}

static bool play_track(FILE *file)
{
    unsigned char tag[10];
    if (fread(tag, 1, sizeof(tag), file) != sizeof(tag)) return false;
    long offset = 0;
    if (memcmp(tag, "ID3", 3) == 0) {
        if ((tag[6] | tag[7] | tag[8] | tag[9]) & 0x80) return false;
        offset = 10 + (((long)tag[6] << 21) | ((long)tag[7] << 14)
                       | ((long)tag[8] << 7) | tag[9]);
        if (tag[3] == 4 && (tag[5] & 0x10)) offset += 10;
    }
    if (fseek(file, offset, SEEK_SET) != 0) return false;

    HMP3Decoder decoder = MP3InitDecoder();
    if (!decoder) return false;
    static unsigned char input[8192];
    static short pcm[2304];
    static int16_t output[2304];
    i2s_chan_handle_t tx = NULL;
    bool enabled = false;
    esp_err_t err = ESP_OK;
    int rate = 0;
    uint64_t samples_sent = 0;
    bool reached_end = false;
    size_t available = 0;
    while (err == ESP_OK) {
        if (available < 4096) {
            available += fread(input + available, 1, sizeof(input) - available, file);
        }
        if (ferror(file)) break;
        if (available < 4) {
            reached_end = feof(file);
            break;
        }
        int sync = MP3FindSyncWord(input, (int)available);
        if (sync < 0) {
            if (feof(file)) {
                reached_end = true; // Trailing bytes without a sync word.
                break;
            }
            input[0] = input[available - 1];
            available = 1;
            continue;
        }
        available -= sync;
        memmove(input, input + sync, available);
        if (available < 4) continue;

        MP3FrameInfo info = {0};
        if (MP3GetNextFrameInfo(decoder, &info, input) != ERR_MP3_NONE
            || info.layer != 3 || info.bitrate <= 0 || info.samprate <= 0) {
            memmove(input, input + 1, --available);
            continue;
        }
        size_t frame_bytes = (info.version == MPEG1 ? 144ULL : 72ULL)
                             * info.bitrate / info.samprate + ((input[2] >> 1) & 1);
        if (frame_bytes > available && !feof(file)) {
            available += fread(input + available, 1, sizeof(input) - available, file);
        }
        if (ferror(file) || frame_bytes > available) break;

        unsigned char *next = input;
        int remaining = (int)available;
        int decoded = MP3Decode(decoder, &next, &remaining, pcm, 0);
        if (remaining < 0 || remaining >= (int)available) break;
        available = remaining;
        memmove(input, next, available);
        if (decoded == ERR_MP3_MAINDATA_UNDERFLOW) continue;
        if (decoded != ERR_MP3_NONE) break;
        MP3GetLastFrameInfo(decoder, &info);
        if ((info.nChans != 1 && info.nChans != 2) || info.bitsPerSample != 16
            || info.samprate < 8000 || info.samprate > 48000
            || info.outputSamps <= 0 || info.outputSamps > 1152 * info.nChans) break;
        if (rate == 0) {
            rate = info.samprate;
            i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
            channel.dma_desc_num = 12;
            channel.dma_frame_num = 480;
            channel.auto_clear = true;
            err = i2s_new_channel(&channel, &tx, NULL);
            if (err != ESP_OK) break;
            const i2s_std_config_t config = {
                .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(rate),
                .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                                I2S_SLOT_MODE_STEREO),
                .gpio_cfg = {
                    .mclk = I2S_GPIO_UNUSED, .bclk = GPIO_NUM_2, .ws = GPIO_NUM_3,
                    .dout = GPIO_NUM_1, .din = I2S_GPIO_UNUSED,
                },
            };
            err = i2s_channel_init_std_mode(tx, &config);
            if (err == ESP_OK) err = i2s_channel_enable(tx);
            if (err != ESP_OK) break;
            enabled = true;
            printf("I2S | %d Hz | gain=%d%%\n", rate, TEST_GAIN_PERCENT);
            fflush(stdout);
        }
        if (info.samprate != rate) break;
        int samples = info.outputSamps / info.nChans;
        for (int i = 0; i < samples; i++) {
            int sample = pcm[i * info.nChans];
            if (info.nChans == 2) sample = (sample + pcm[2 * i + 1]) / 2;
            output[2 * i] = output[2 * i + 1] = sample * TEST_GAIN_PERCENT / 100;
        }
        size_t bytes = samples * 2 * sizeof(output[0]);
        size_t written = 0;
        err = i2s_channel_write(tx, output, bytes, &written, 500);
        if (err != ESP_OK || written != bytes) break;
        samples_sent += samples;
    }
    if (enabled) {
        // Give the queued samples time to leave DMA before releasing I2S.
        vTaskDelay(pdMS_TO_TICKS(5760000 / rate + 20));
        ESP_ERROR_CHECK(i2s_channel_disable(tx));
    }
    if (tx) ESP_ERROR_CHECK(i2s_del_channel(tx));
    MP3FreeDecoder(decoder);
    if (err != ESP_OK) printf("I2S error: %s\n", esp_err_to_name(err));
    if (rate > 0) printf("Audio sent | %llu ms\n", (unsigned long long)(samples_sent * 1000 / rate));
    return reached_end && samples_sent > 0 && err == ESP_OK;
}

static void access_track(unsigned track, bool play)
{
    char path[32];
    snprintf(path, sizeof(path), "/sdcard/%u_mono.mp3", track);
    printf("%s | %s\n", play ? "Playing" : "Motion | reading", path);
    fflush(stdout);

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.max_freq_khz = 4000;
    const spi_bus_config_t bus = {
        .mosi_io_num = GPIO_NUM_19, .miso_io_num = GPIO_NUM_21,
        .sclk_io_num = GPIO_NUM_20, .quadwp_io_num = -1, .quadhd_io_num = -1,
        .max_transfer_sz = 4096,
    };
    esp_err_t err = spi_bus_initialize(host.slot, &bus, SDSPI_DEFAULT_DMA);
    if (err != ESP_OK) {
        printf("SD SPI setup failed: %s\n", esp_err_to_name(err));
        release_sd_pins();
        return;
    }

    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.host_id = host.slot;
    slot.gpio_cs = GPIO_NUM_18;
    const esp_vfs_fat_sdmmc_mount_config_t mount = {
        .format_if_mount_failed = false, .max_files = 1,
    };
    sdmmc_card_t *card = NULL;
    err = esp_vfs_fat_sdspi_mount("/sdcard", &host, &slot, &mount, &card);
    if (err != ESP_OK) {
        printf("SD mount failed: %s\n", esp_err_to_name(err));
    } else {
        FILE *file = fopen(path, "rb");
        if (file == NULL) {
            printf("Cannot open %s\n", path);
        } else if (play) {
            bool complete = play_track(file);
            fclose(file);
            printf("Playback %s | %s\n", complete ? "complete" : "failed", path);
        } else {
            static unsigned char buffer[4096];
            size_t total = 0;
            size_t count;
            while ((count = fread(buffer, 1, sizeof(buffer), file)) != 0) {
                total += count;
            }
            bool complete = feof(file) && !ferror(file);
            fclose(file);
            printf("SD %s | %s | %zu bytes\n",
                   complete && total > 0 ? "read OK" : "read failed or empty", path, total);
        }
        ESP_ERROR_CHECK(esp_vfs_fat_sdcard_unmount("/sdcard", card));
    }
    ESP_ERROR_CHECK(spi_bus_free(host.slot));
    release_sd_pins();
}

static void set_onboard_led(rmt_channel_handle_t channel, rmt_encoder_handle_t encoder,
                            bool on)
{
    const uint8_t grb[] = {on ? 24 : 0, 0, 0};
    rmt_symbol_word_t symbols[25];
    size_t index = 0;
    for (size_t byte = 0; byte < sizeof(grb); ++byte) {
        for (unsigned mask = 0x80; mask != 0; mask >>= 1) {
            bool one = (grb[byte] & mask) != 0;
            // At 10 MHz, each tick is 0.1 us.
            symbols[index++] = (rmt_symbol_word_t) {
                .level0 = 1, .duration0 = one ? 9 : 3,
                .level1 = 0, .duration1 = one ? 3 : 9,
            };
        }
    }
    // Hold the line low for 300 us to latch the color.
    symbols[index] = (rmt_symbol_word_t) {.duration0 = 1500, .duration1 = 1500};

    const rmt_transmit_config_t tx = {0};
    ESP_ERROR_CHECK(rmt_transmit(channel, encoder, symbols, sizeof(symbols), &tx));
    ESP_ERROR_CHECK(rmt_tx_wait_all_done(channel, -1));
}

void app_main(void)
{
    release_sd_pins();
    const gpio_config_t test_pins = {
        .pin_bit_mask = (1ULL << PERIPH_EN) | (1ULL << REFERENCE_GPIO),
        .mode = GPIO_MODE_INPUT_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_set_level(PERIPH_EN, 0));
    ESP_ERROR_CHECK(gpio_set_level(REFERENCE_GPIO, 0));
    ESP_ERROR_CHECK(gpio_config(&test_pins));
    ESP_ERROR_CHECK(gpio_hold_dis(PERIPH_EN));
    ESP_ERROR_CHECK(gpio_hold_dis(REFERENCE_GPIO));

    ESP_ERROR_CHECK(rtc_gpio_deinit(PIR_GPIO));
    const gpio_config_t pir_config = {
        .pin_bit_mask = 1ULL << PIR_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&pir_config));

    adc_oneshot_unit_handle_t light_adc;
    const adc_oneshot_unit_init_cfg_t adc_unit = {.unit_id = ADC_UNIT_1};
    const adc_oneshot_chan_cfg_t adc_channel = {
        .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12,
    };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&adc_unit, &light_adc));
    ESP_ERROR_CHECK(adc_oneshot_config_channel(light_adc, LIGHT_CHANNEL, &adc_channel));
    adc_cali_handle_t light_calibration = NULL;
    const adc_cali_curve_fitting_config_t light_cal_config = {
        .unit_id = ADC_UNIT_1, .chan = LIGHT_CHANNEL,
        .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12,
    };
    if (adc_cali_create_scheme_curve_fitting(&light_cal_config, &light_calibration) != ESP_OK) {
        puts("Light ADC calibration unavailable. Reporting raw readings.");
    }

    usb_serial_jtag_driver_config_t usb = {
        .rx_buffer_size = 256,
        .tx_buffer_size = 256,
    };
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&usb));
    usb_serial_jtag_vfs_use_driver();

    const rmt_tx_channel_config_t led_config = {
        .gpio_num = ONBOARD_RGB_GPIO,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = LED_RMT_HZ,
        .mem_block_symbols = 48,
        .trans_queue_depth = 1,
    };
    const rmt_copy_encoder_config_t copy_config = {};
    rmt_channel_handle_t led_channel = NULL;
    rmt_encoder_handle_t led_encoder = NULL;
    ESP_ERROR_CHECK(rmt_new_tx_channel(&led_config, &led_channel));
    ESP_ERROR_CHECK(rmt_new_copy_encoder(&copy_config, &led_encoder));
    ESP_ERROR_CHECK(rmt_enable(led_channel));
    set_onboard_led(led_channel, led_encoder, false);

    esp_sleep_wakeup_cause_t wake_cause = esp_sleep_get_wakeup_cause();
    bool pir_wake = wake_cause == ESP_SLEEP_WAKEUP_EXT1
                    && (esp_sleep_get_ext1_wakeup_status() & (1ULL << PIR_GPIO)) != 0;
    bool timer_wake = wake_cause == ESP_SLEEP_WAKEUP_TIMER;
    if (pir_wake || timer_wake) {
        ESP_ERROR_CHECK(gpio_set_level(PERIPH_EN, 1));
        set_onboard_led(led_channel, led_encoder, true);
    }

    puts("FW=birdbox-peripheral-power-test");
    const char *wake_source = pir_wake ? "PIR (EXT1)" : timer_wake ? "timer" : "startup";
    puts("Onboard RGB LED enabled as a command indicator (GPIO8).");
    puts("Pad readback enabled: GPIO22 and GPIO14 (reference).");
    puts("Commands: on, off, play, pir, sleep, timer. Press Enter to submit.");
    fflush(stdout);

    char command[16];
    size_t length = 0;
    bool invalid = false;
    unsigned next_track = 1;
    int last_pir = -1;
    int last_enable = -1;
    TickType_t last_status = xTaskGetTickCount();
    int stable_pir = 1; // Require a stable LOW before accepting the first HIGH.
    int sampled_pir = gpio_get_level(PIR_GPIO);
    TickType_t pir_changed_at = last_status;
    for (;;) {
        int pir_level = gpio_get_level(PIR_GPIO);
        int enable_level = gpio_get_level(PERIPH_EN);
        TickType_t now = xTaskGetTickCount();
        if (pir_level != sampled_pir) {
            sampled_pir = pir_level;
            pir_changed_at = now;
        }
        bool motion = false;
        if (stable_pir != sampled_pir && now - pir_changed_at >= pdMS_TO_TICKS(PIR_DEBOUNCE_MS)) {
            stable_pir = sampled_pir;
            motion = stable_pir == 1;
        }
        if (pir_level != last_pir || enable_level != last_enable
            || now - last_status >= pdMS_TO_TICKS(STATUS_INTERVAL_MS)) {
            printf("Awake | wake=%s | PIR GPIO0=%d | rail enable GPIO22=%d",
                   wake_source, pir_level, enable_level);
            int raw;
            int mv;
            if (!gpio_get_level(REFERENCE_GPIO)) {
                puts(" | light GPIO4=inactive (GPIO14 LOW)");
            } else if (adc_oneshot_read(light_adc, LIGHT_CHANNEL, &raw) != ESP_OK) {
                puts(" | light GPIO4=read failed");
            } else if (light_calibration
                       && adc_cali_raw_to_voltage(light_calibration, raw, &mv) == ESP_OK) {
                printf(" | light GPIO4=%d mV\n", mv);
            } else {
                printf(" | light GPIO4=%d raw\n", raw);
            }
            fflush(stdout);
            last_pir = pir_level;
            last_enable = enable_level;
            last_status = now;
        }

        if (motion && enable_level) {
            access_track(next_track, false);
            next_track = next_track % TRACK_COUNT + 1;
            // Samples taken during a blocking operation cannot establish stability.
            pir_changed_at = xTaskGetTickCount();
            fflush(stdout);
        }

        unsigned char key;
        if (usb_serial_jtag_read_bytes(&key, 1, pdMS_TO_TICKS(20)) != 1) {
            continue;
        }

        if (key == '\r' || key == '\n') {
            command[length] = '\0';
            if (invalid) {
                puts("Invalid command. Use on, off, play, pir, sleep, or timer.");
            } else if (strcmp(command, "on") == 0 || strcmp(command, "off") == 0) {
                bool on = strcmp(command, "on") == 0;
                ESP_ERROR_CHECK(gpio_set_level(PERIPH_EN, on));
                ESP_ERROR_CHECK(gpio_set_level(REFERENCE_GPIO, on));
                set_onboard_led(led_channel, led_encoder, on);
                if (on) {
                    // Allow the peripheral rail, card and light divider to settle.
                    vTaskDelay(pdMS_TO_TICKS(200));
                    stable_pir = 1;
                    pir_changed_at = xTaskGetTickCount();
                }
                last_enable = -1;
                printf("Commanded %s; pad readback: GPIO22=%d GPIO14=%d\n",
                       on ? "ON" : "OFF",
                       gpio_get_level(PERIPH_EN), gpio_get_level(REFERENCE_GPIO));
            } else if (strcmp(command, "play") == 0) {
                if (gpio_get_level(PERIPH_EN)) {
                    access_track(1, true);
                    stable_pir = 1;
                    pir_changed_at = xTaskGetTickCount();
                } else {
                    puts("Send on before play.");
                }
            } else if (strcmp(command, "pir") == 0) {
                printf("PIR GPIO0=%d (raw), debounced=%d\n",
                       gpio_get_level(PIR_GPIO), stable_pir);
                printf("Wake source: %s\n", wake_source);
            } else if (strcmp(command, "sleep") == 0 || strcmp(command, "timer") == 0) {
                bool use_timer = strcmp(command, "timer") == 0;
                bool pir_clear = true;
                if (!use_timer) {
                    puts("Keep clear of the PIR. Checking GPIO0 for 2 seconds.");
                    fflush(stdout);
                    for (int sample = 0; sample < 100; ++sample) {
                        if (gpio_get_level(PIR_GPIO) != 0) {
                            pir_clear = false;
                            break;
                        }
                        vTaskDelay(pdMS_TO_TICKS(20));
                    }
                }
                if (!pir_clear || (!use_timer && gpio_get_level(PIR_GPIO) != 0)) {
                    stable_pir = 1;
                    pir_changed_at = xTaskGetTickCount();
                    puts("Sleep canceled: PIR GPIO0 went HIGH. Let the sensor clear and retry.");
                } else {
                    ESP_ERROR_CHECK(gpio_set_level(PERIPH_EN, 0));
                    ESP_ERROR_CHECK(gpio_set_level(REFERENCE_GPIO, 0));
                    set_onboard_led(led_channel, led_encoder, false);
                    ESP_ERROR_CHECK(gpio_hold_en(PERIPH_EN));
                    ESP_ERROR_CHECK(gpio_hold_en(REFERENCE_GPIO));
                    if (use_timer) {
                        ESP_ERROR_CHECK(esp_sleep_enable_timer_wakeup(10000000ULL));
                        puts("Deep sleep: timer only, 10 seconds. LEDs OFF.");
                    } else {
                        ESP_ERROR_CHECK(esp_sleep_enable_ext1_wakeup_io(
                            1ULL << PIR_GPIO, ESP_EXT1_WAKEUP_ANY_HIGH));
                        puts("Deep sleep: GPIO0 HIGH wakes the board. LEDs OFF.");
                    }
                    fflush(stdout);
                    esp_deep_sleep_start();
                }
            } else if (length != 0) {
                puts("Unknown command. Use on, off, play, pir, sleep, or timer.");
            }
            fflush(stdout);
            length = 0;
            invalid = false;
        } else if (key == '\b' || key == 127) {
            if (!invalid && length != 0) {
                --length;
            }
        } else if (key >= ' ' && key <= '~' && length < sizeof(command) - 1) {
            command[length++] = (char)key;
        } else {
            invalid = true;
        }
    }
}
