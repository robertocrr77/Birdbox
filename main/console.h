// Included by main.c after event_log.h. The lower-priority USB task owns
// command parsing and replies. The controller owns ADC state and flash writes.
enum { CLEAR_IDLE, CLEAR_PENDING, CLEAR_DONE, CLEAR_FAILED };
static atomic_int clear_state;

// Called only outside the audio path. Even a sector erase cannot interrupt I2S.
static void service_clear(void)
{
    if (clear_state != CLEAR_PENDING) return;
    event_t marker = snapshot(CLEARED, 0);
    clear_state = history_access(&marker, false) ? CLEAR_DONE : CLEAR_FAILED;
}

static void report_clear(void)
{
    int result = clear_state;
    if (result != CLEAR_DONE && result != CLEAR_FAILED) return;
    clear_state = CLEAR_IDLE;
    console_reply("%s", result == CLEAR_DONE ? "Log cleared" : "Clear failed");
}

static void console_command(const char *line)
{
    static int64_t confirm_until;
    int64_t now = esp_timer_get_time();
    bool confirming = confirm_until > now;
    confirm_until = 0;
    if (confirming) {
        if (strcasecmp(line, "Y")) {
            console_reply("Clear cancelled");
            return;
        }
        clear_state = CLEAR_PENDING;
        // Let the idle or cooling controller commit before a following LOG.
        // Never hold up subsequent commands for the length of a track.
        for (int i = 0; i < 5 && clear_state == CLEAR_PENDING; ++i)
            vTaskDelay(pdMS_TO_TICKS(10));
        if (clear_state == CLEAR_PENDING) console_reply("Clear queued until audio is idle");
        report_clear();
    } else if (!strcasecmp(line, "CLEAR")) {
        if (clear_state != CLEAR_IDLE) {
            console_reply("Clear already queued");
            return;
        }
        if (!console_reply("Clear history and stats? Y/N within 15 seconds")) return;
        confirm_until = esp_timer_get_time() + 15000000;
    } else if (!strcasecmp(line, "LOG") || !strcasecmp(line, "STATS")) {
        if (!history_access(NULL, !strcasecmp(line, "STATS"))) console_reply("History unavailable");
    } else if (!strcasecmp(line, "DEBUG")) {
        set_debug(!debug_enabled);
    } else if (!strcasecmp(line, "DEBUG ON") || !strcasecmp(line, "DEBUG OFF")) {
        set_debug(!strcasecmp(line, "DEBUG ON"));
    } else console_reply("Commands: LOG / STATS / CLEAR / DEBUG [ON|OFF]");
}

static void console_task(void *arg)
{
    (void)arg;
    char line[16], buf[64];
    unsigned used = 0;
    for (;;) {
        int n = usb_serial_jtag_read_bytes(buf, sizeof(buf), pdMS_TO_TICKS(40));
        report_clear();
        for (int i = 0; i < n; ++i) {
            char c = buf[i];
            if (c != '\r' && c != '\n') {
                if (used < sizeof(line)) line[used++] = c ? c : '?';
                continue;
            }
            if (!used) continue;
            line[used < sizeof(line) ? used : 0] = 0;
            used = 0;
            console_command(line);
        }
    }
}

// Submit a whole line at once so live diagnostics cannot split a history
// row. Only the USB task may wait for TX space. Never stall the audio feed.
static int console_send(const char *fmt, va_list args, TickType_t wait)
{
    char msg[384];
    int n = vsnprintf(msg, sizeof(msg) - 1, fmt, args);
    if (n < 0) return n;
    if ((size_t)n >= sizeof(msg) - 1) n = sizeof(msg) - 2;
    while (n && (msg[n - 1] == '\n' || msg[n - 1] == '\r')) --n;
    msg[n++] = '\r';
    msg[n++] = '\n';
    return usb_serial_jtag_write_bytes(msg, n, wait);
}

static int console_log(const char *fmt, va_list args)
{
    return console_send(fmt, args, 0);
}

static bool console_reply(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int n = console_send(fmt, args, pdMS_TO_TICKS(250));
    va_end(args);
    return n > 0;
}

static void console_start(void)
{
    static bool started;
    if (started) return;
#ifndef BIRDBOX_USB_DEBUG
    if (!usb_serial_jtag_is_connected()) return;
#endif
    usb_serial_jtag_driver_config_t cfg = {.rx_buffer_size = 512, .tx_buffer_size = 4096};
    if (usb_serial_jtag_driver_install(&cfg) != ESP_OK) return;
    usb_serial_jtag_vfs_use_driver();
    if (xTaskCreate(console_task, "usb_console", 8192, NULL, 3, NULL) != pdPASS) {
        usb_serial_jtag_vfs_use_nonblocking();
        usb_serial_jtag_driver_uninstall();
        return;
    }
    esp_log_set_vprintf(console_log);
    started = true;
}
