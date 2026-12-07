#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/rmt_tx.h"
#include "driver/rtc_io.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_err.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define PERIPH_EN GPIO_NUM_22
#define PIR_GPIO GPIO_NUM_0
#define REFERENCE_GPIO GPIO_NUM_14
#define ONBOARD_RGB_GPIO GPIO_NUM_8
#define LED_RMT_HZ 10000000
#define STATUS_INTERVAL_MS 5000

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
    puts("Commands: on, off, pir, sleep, timer. Press Enter to submit.");
    fflush(stdout);

    char command[16];
    size_t length = 0;
    bool invalid = false;
    int last_pir = -1;
    int last_enable = -1;
    TickType_t last_status = xTaskGetTickCount();
    for (;;) {
        int pir_level = gpio_get_level(PIR_GPIO);
        int enable_level = gpio_get_level(PERIPH_EN);
        TickType_t now = xTaskGetTickCount();
        if (pir_level != last_pir || enable_level != last_enable
            || now - last_status >= pdMS_TO_TICKS(STATUS_INTERVAL_MS)) {
            printf("Awake | wake=%s | PIR GPIO0=%d | rail enable GPIO22=%d\n",
                   wake_source, pir_level, enable_level);
            fflush(stdout);
            last_pir = pir_level;
            last_enable = enable_level;
            last_status = now;
        }

        unsigned char key;
        if (usb_serial_jtag_read_bytes(&key, 1, pdMS_TO_TICKS(20)) != 1) {
            continue;
        }

        if (key == '\r' || key == '\n') {
            command[length] = '\0';
            if (invalid) {
                puts("Invalid command. Use on, off, pir, sleep, or timer.");
            } else if (strcmp(command, "on") == 0 || strcmp(command, "off") == 0) {
                bool on = strcmp(command, "on") == 0;
                ESP_ERROR_CHECK(gpio_set_level(PERIPH_EN, on));
                ESP_ERROR_CHECK(gpio_set_level(REFERENCE_GPIO, on));
                set_onboard_led(led_channel, led_encoder, on);
                printf("Commanded %s; pad readback: GPIO22=%d GPIO14=%d\n",
                       on ? "ON" : "OFF",
                       gpio_get_level(PERIPH_EN), gpio_get_level(REFERENCE_GPIO));
            } else if (strcmp(command, "pir") == 0) {
                printf("PIR GPIO0=%d\n", gpio_get_level(PIR_GPIO));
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
                puts("Unknown command. Use on, off, pir, sleep, or timer.");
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
