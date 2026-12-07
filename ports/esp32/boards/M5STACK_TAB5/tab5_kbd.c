/*
 * This file is part of the MicroPython project, http://micropython.org/
 *
 * The MIT License (MIT)
 *
 * Copyright (c) 2026 Edi Permadi
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

// M5Stack Tab5 Keyboard (A164) as a REPL input.
//
// The keyboard is an STM32F030 at I2C address 0x6d on Ext.Port1 (SDA G0,
// SCL G1, active-low INT G50). It is put into "Character" mode, where the
// firmware applies Shift/Sym itself and queues each key press as one modifier
// byte followed by up to 9 characters. Those characters go into the REPL's
// stdin ring buffer, with Ctrl applied to letters (so Ctrl-C, Ctrl-D, Ctrl-E
// etc work) and Alt sent as an ESC prefix. Ctrl-C raises KeyboardInterrupt
// immediately, even while Python code is running.
//
// A task polls the INT line and drains the queue when it is asserted. If the
// keyboard is unplugged it is looked for again once a second. The same task
// watches the BOOT button, which powers the Tab5 off.

#include <string.h>
#include "py/mphal.h"
#include "py/ringbuf.h"
#include "py/runtime.h"
#include "tab5_board.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_task.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define REG_INT_CFG         (0x00)
#define REG_INT_STAT        (0x01)
#define REG_EVENT_NUM       (0x02)
#define REG_MODE_KEYBOARD   (0x10)
#define REG_MODE_RGB        (0x11)
#define REG_CHAR_EVENT_LEN  (0x40)
#define REG_CHAR_EVENT      (0x50)
#define REG_RGB1_B          (0x60)
#define REG_FW_VERSION      (0xfe)

#define MODE_CHARACTER      (2)
#define INT_CHARACTER       (1 << 2)
#define MOD_CTRL            (0x11)
#define MOD_ALT             (0x44)
#define CHAR_EVENT_MAX      (TAB5_KBD_EVENT_MAX - 1)

#define I2C_HZ              (100000)
#define I2C_TIMEOUT_MS      (20)
#define POLL_MS             (10)
#define IDLE_DRAIN_MS       (200) // drain without INT now and then, in case an edge is missed
#define PROBE_MS            (1000)
#define BUTTON_MS           (50)  // debounce for the BOOT button

static const char *TAG = "tab5_kbd";

static i2c_master_bus_handle_t kbd_bus;
static i2c_master_dev_handle_t kbd_dev;
static volatile bool kbd_present;
static volatile uint8_t kbd_fw;
static portMUX_TYPE stdin_mux = portMUX_INITIALIZER_UNLOCKED;

static esp_err_t reg_write(uint8_t reg, uint8_t val) {
    uint8_t b[2] = { reg, val };
    return i2c_master_transmit(kbd_dev, b, 2, I2C_TIMEOUT_MS);
}

static esp_err_t reg_read(uint8_t reg, uint8_t *buf, size_t len) {
    return i2c_master_transmit_receive(kbd_dev, &reg, 1, buf, len, I2C_TIMEOUT_MS);
}

static void stdin_put(uint8_t c) {
    if (c == mp_interrupt_char) {
        mp_sched_keyboard_interrupt();
        return;
    }
    portENTER_CRITICAL(&stdin_mux);
    ringbuf_put(&stdin_ringbuf, c);
    portEXIT_CRITICAL(&stdin_mux);
}

static void stdin_put_str(const char *s) {
    while (*s) {
        stdin_put((uint8_t)*s++);
    }
}

// Character mode sends printable keys as the character itself and special
// keys as their name, eg "enter" or "backspace" (hence up to 9 characters).
// Names are matched without regard to case and turned into what a VT100
// terminal would send.
static const struct {
    const char *name;
    const char *seq;
} key_names[] = {
    { "enter", "\r" },
    { "return", "\r" },
    { "ret", "\r" },
    { "backspace", "\x08" },
    { "bksp", "\x08" },
    { "bs", "\x08" },
    { "tab", "\t" },
    { "space", " " },
    { "esc", "\x1b" },
    { "escape", "\x1b" },
    { "del", "\x1b[3~" },
    { "delete", "\x1b[3~" },
    { "up", "\x1b[A" },
    { "down", "\x1b[B" },
    { "right", "\x1b[C" },
    { "left", "\x1b[D" },
    { "home", "\x1b[H" },
    { "end", "\x1b[F" },
};

// The last few raw events, for tab5.keyboard_events().
#define EVENT_LOG_LEN (8)
static struct {
    uint8_t len;
    uint8_t buf[CHAR_EVENT_MAX + 1];
} event_log[EVENT_LOG_LEN];
static unsigned event_log_next;

static const char *lookup_name(const uint8_t *s, size_t n) {
    for (size_t i = 0; i < MP_ARRAY_SIZE(key_names); i++) {
        const char *k = key_names[i].name;
        if (strlen(k) != n) {
            continue;
        }
        size_t j = 0;
        while (j < n && (s[j] | 0x20) == k[j]) {
            j++;
        }
        if (j == n) {
            return key_names[i].seq;
        }
    }
    return NULL;
}

// Ctrl+Alt+Q asks before powering off: Y then powers off, any other key
// (or no answer for CONFIRM_MS) cancels. 0 while not asking.
#define CONFIRM_MS          (10000)
static TickType_t poweroff_asked_until;

// Whether the key answers the power off question (and so is swallowed).
static bool poweroff_answer(uint8_t mod, const uint8_t *chars, size_t n) {
    if (poweroff_asked_until == 0) {
        return false;
    }
    bool asking = (int32_t)(xTaskGetTickCount() - poweroff_asked_until) < 0;
    poweroff_asked_until = 0;
    if (!asking) {
        // Too late: the question is gone, so this is an ordinary key.
        return false;
    }
    if (!(mod & (MOD_CTRL | MOD_ALT)) && n == 1 && (chars[0] | 0x20) == 'y') {
        tab5_term_show_status("Powering off...", CONFIRM_MS);
        tab5_boot_button_pressed();
    } else {
        tab5_term_show_status("Power off cancelled", 1500);
    }
    return true;
}

static void handle_event(const uint8_t *buf, size_t len) {
    unsigned slot = event_log_next++ % EVENT_LOG_LEN;
    memcpy(event_log[slot].buf, buf, len);
    event_log[slot].len = len;

    uint8_t mod = buf[0];
    const uint8_t *chars = buf + 1;
    size_t n = len - 1;
    if (poweroff_answer(mod, chars, n)) {
        return;
    }
    if ((mod & MOD_CTRL) && (mod & MOD_ALT) && n == 1 && (chars[0] | 0x20) == 'q') {
        // Ctrl+Alt+Q: power off, once confirmed.
        tab5_term_wake();
        tab5_term_show_status("Power off? Y = yes, any other key = no", CONFIRM_MS);
        poweroff_asked_until = (xTaskGetTickCount() + pdMS_TO_TICKS(CONFIRM_MS)) | 1;
        return;
    }
    if ((mod & MOD_CTRL) && (mod & MOD_ALT) && n == 1 && (chars[0] | 0x20) == 'c') {
        // Ctrl+Alt+C: the settings screen.
        tab5_term_wake();
        tab5_term_view_live();
        tab5_settings_key_pressed();
        return;
    }
    if ((mod & MOD_CTRL) && (mod & MOD_ALT) && n == 1 && (chars[0] | 0x20) == 's') {
        // Ctrl+Alt+S shows the status bar.
        tab5_term_wake();
        tab5_status_key_pressed();
        return;
    }
    if ((mod & MOD_CTRL) && (mod & MOD_ALT)) {
        // Ctrl+Alt+Up/Down: brightness. Ctrl+Alt+-/+ (or =): volume.
        int bright = 0, vol = 0;
        if (n == 1) {
            vol = (chars[0] == '-' || chars[0] == '_') ? -1 : (chars[0] == '+' || chars[0] == '=') ? 1 : 0;
        } else {
            const char *seq = lookup_name(chars, n);
            bright = seq == NULL ? 0 : !strcmp(seq, "\x1b[A") ? 1 : !strcmp(seq, "\x1b[B") ? -1 : 0;
        }
        if (bright || vol) {
            tab5_term_wake();
            if (bright) {
                tab5_brightness_key_pressed(bright);
            } else {
                tab5_volume_key_pressed(vol);
            }
            return;
        }
    }
    if ((mod & MOD_CTRL) && !(mod & MOD_ALT) && n == 1
        && (chars[0] == '=' || chars[0] == '+' || chars[0] == '-' || chars[0] == '0')) {
        // Ctrl+= (or +) / Ctrl+- : font size; Ctrl+0: the smallest.
        tab5_term_wake();
        tab5_term_font_step(chars[0] == '-' ? -1 : chars[0] == '0' ? 0 : 1);
        return;
    }
    if ((mod & MOD_CTRL) && !(mod & MOD_ALT) && n > 1) {
        // Ctrl+Up/Down: scroll back or forward a line; Ctrl+Home/End: a page.
        const char *seq = lookup_name(chars, n);
        int step = seq == NULL ? 0 : !strcmp(seq, "\x1b[A") || !strcmp(seq, "\x1b[H") ? 1
            : !strcmp(seq, "\x1b[B") || !strcmp(seq, "\x1b[F") ? -1 : 0;
        if (step) {
            if (!tab5_term_wake()) {
                tab5_term_scroll_by(step, seq[2] == 'H' || seq[2] == 'F');
            }
            return;
        }
    }
    if (mod & MOD_CTRL && !(mod & MOD_ALT) && n == 1 && (chars[0] | 0x20) == 'l') {
        // Ctrl+L clears the screen (the REPL ignores it anyway); while a
        // script has the screen (tab5.display), it gives it back instead.
        tab5_term_wake();
        if (tab5_display_is_open()) {
            tab5_display_release();
            return;
        }
        tab5_term_view_live();
        tab5_term_clear_keep_line();
        return;
    }
    if (tab5_term_wake()) {
        // The key that wakes up a blank screen isn't typed.
        return;
    }
    // Typing goes back to the live screen.
    tab5_term_view_live();
    if ((mod & MOD_ALT)) {
        stdin_put(0x1b);
    }
    if (n == 1) {
        uint8_t c = chars[0];
        if (mod & MOD_CTRL) {
            if (c >= 'a' && c <= 'z') {
                c -= 'a' - 'A';
            }
            if (c >= '@' && c <= '_') {
                c &= 0x1f;
            }
        }
        if (c == '\n') {
            // The REPL's line editor ends a line on CR.
            c = '\r';
        }
        stdin_put(c);
    } else {
        const char *seq = lookup_name(chars, n);
        if (seq != NULL) {
            stdin_put_str(seq);
        } else {
            ESP_LOGW(TAG, "unknown key \"%.*s\"", (int)n, (const char *)chars);
        }
    }
    mp_hal_wake_main_task();
}

size_t tab5_kbd_get_events(uint8_t out[][TAB5_KBD_EVENT_MAX], uint8_t *lens, size_t max) {
    size_t count = 0;
    unsigned next = event_log_next;
    unsigned first = next > EVENT_LOG_LEN ? next - EVENT_LOG_LEN : 0;
    for (unsigned i = first; i < next && count < max; i++, count++) {
        unsigned slot = i % EVENT_LOG_LEN;
        lens[count] = event_log[slot].len;
        memcpy(out[count], event_log[slot].buf, event_log[slot].len);
    }
    return count;
}

static esp_err_t drain(void) {
    for (int guard = 0; guard < 64; guard++) {
        uint8_t len = 0;
        esp_err_t err = reg_read(REG_CHAR_EVENT_LEN, &len, 1);
        if (err != ESP_OK) {
            return err;
        }
        if (len == 0) {
            break;
        }
        // len counts the modifier byte plus the characters. (The protocol
        // document says to read len + 1 bytes; M5Stack's driver notes this is a
        // documentation error.)
        if (len > CHAR_EVENT_MAX + 1) {
            reg_write(REG_EVENT_NUM, 0); // corrupt; drop the queue
            break;
        }
        uint8_t buf[CHAR_EVENT_MAX + 1];
        err = reg_read(REG_CHAR_EVENT, buf, len);
        if (err != ESP_OK) {
            return err;
        }
        if (len >= 2) {
            handle_event(buf, len);
        }
    }
    return reg_write(REG_INT_STAT, 0);
}

static bool configure(void) {
    if (i2c_master_probe(kbd_bus, TAB5_KBD_I2C_ADDR, I2C_TIMEOUT_MS) != ESP_OK) {
        return false;
    }
    uint8_t fw = 0;
    esp_err_t err = reg_read(REG_FW_VERSION, &fw, 1);
    err |= reg_write(REG_MODE_KEYBOARD, MODE_CHARACTER);
    err |= reg_write(REG_INT_CFG, INT_CHARACTER);
    err |= reg_write(REG_EVENT_NUM, 0);
    err |= reg_write(REG_INT_STAT, 0);
    if (err != ESP_OK) {
        return false;
    }
    kbd_fw = fw;
    ESP_LOGI(TAG, "keyboard found, firmware %u", fw);
    return true;
}

// Called every POLL_MS: a press of the BOOT button held for BUTTON_MS powers
// the Tab5 off. It fires once per press.
static void poll_boot_button(void) {
    static int low_ticks;
    if (gpio_get_level(TAB5_BOOT_BUTTON_GPIO) != 0) {
        low_ticks = 0;
    } else if (++low_ticks == BUTTON_MS / POLL_MS) {
        tab5_boot_button_pressed();
    }
}

static void kbd_task(void *arg) {
    int errors = 0;
    TickType_t last_drain = 0;
    TickType_t last_probe = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
        poll_boot_button();
        tab5_settings_poll();
        TickType_t now = xTaskGetTickCount();

        if (!kbd_present) {
            if (now - last_probe >= pdMS_TO_TICKS(PROBE_MS)) {
                last_probe = now;
                if (configure()) {
                    kbd_present = true;
                    errors = 0;
                }
            }
            continue;
        }
        if (gpio_get_level(TAB5_KBD_INT_GPIO) != 0 && now - last_drain < pdMS_TO_TICKS(IDLE_DRAIN_MS)) {
            continue;
        }
        last_drain = now;
        if (drain() == ESP_OK) {
            errors = 0;
        } else if (++errors >= 3) {
            ESP_LOGW(TAG, "keyboard lost");
            kbd_present = false;
        }
    }
}

esp_err_t tab5_kbd_init(void) {
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << TAB5_KBD_INT_GPIO) | (1ULL << TAB5_BOOT_BUTTON_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&io);

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = LP_I2C_NUM_0,
        .sda_io_num = TAB5_KBD_I2C_SDA,
        .scl_io_num = TAB5_KBD_I2C_SCL,
        .lp_source_clk = LP_I2C_SCLK_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&bus_cfg, &kbd_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "LP I2C bus failed: %s", esp_err_to_name(err));
        return err;
    }
    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = TAB5_KBD_I2C_ADDR,
        .scl_speed_hz = I2C_HZ,
    };
    err = i2c_master_bus_add_device(kbd_bus, &dev_cfg, &kbd_dev);
    if (err != ESP_OK) {
        return err;
    }
    // Above the MicroPython task so typing works while Python is busy. It
    // also saves settings to NVS (tab5_settings_poll), hence the stack.
    if (xTaskCreate(kbd_task, "tab5_kbd", 4096, NULL, ESP_TASK_PRIO_MIN + 3, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool tab5_kbd_connected(void) {
    return kbd_present;
}

uint8_t tab5_kbd_fw_version(void) {
    return kbd_fw;
}

esp_err_t tab5_kbd_set_leds(uint8_t r1, uint8_t g1, uint8_t b1, uint8_t r2, uint8_t g2, uint8_t b2) {
    if (!kbd_present) {
        return ESP_ERR_INVALID_STATE;
    }
    // Registers 0x60..0x62 are B, G, R of LED 1, 0x64..0x66 those of LED 2.
    // Written one at a time: register auto-increment is not documented.
    const uint8_t vals[] = { b1, g1, r1, 0, b2, g2, r2 };
    esp_err_t err = reg_write(REG_MODE_RGB, 1);
    for (int i = 0; i < 7 && err == ESP_OK; i++) {
        if (i != 3) {
            err = reg_write(REG_RGB1_B + i, vals[i]);
        }
    }
    return err;
}
