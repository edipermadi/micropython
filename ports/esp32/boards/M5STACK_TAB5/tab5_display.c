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

// M5Stack Tab5 power-up and MIPI-DSI display bring-up.
//
// Power and reset lines sit behind two PI4IOE5V6408 I/O expanders on the
// system I2C bus:
//   E1 @0x43: P0 RF antenna switch, P1 SPK_EN, P2 EXT5V_EN, P4 LCD_RST,
//             P5 TP_RST, P6 CAM_RST, P7 HP_DET (input)
//   E2 @0x44: P0 WLAN_PWR_EN (ESP32-C6), P3 USB5V_EN, P4 PWROFF_PULSE,
//             P5 nCHG_QC_EN, P6 CHG_STAT (input), P7 CHG_EN
// The register values and their order follow M5Stack's Tab5 power-on sequence
// (M5GFX / M5Tab5-UserDemo).
//
// The Tab5 has shipped with three panels, told apart by the touch controller:
//   GT911 at 0x14/0x5D           -> ILI9881C
//   0x55, firmware version 1     -> ST7121
//   0x55, other firmware version -> ST7123
// If no touch controller answers, the ILI9881C ID is read over DSI; failing
// that, ST7123 (the panel in current production) is assumed.
//
// The system I2C bus is released once the display is running, so machine.I2C
// can use it afterwards (I2C(1, scl=Pin(32), sda=Pin(31))).

#include <string.h>
#include "tab5_board.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/mcpwm_prelude.h"
#include "esp_check.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_commands.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_ldo_regulator.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "tab5_display";

#define MIPI_DPHY_LDO_CHAN  (3)
#define MIPI_DPHY_LDO_MV    (2500)
#define DSI_LANES           (2)

#define PI4IO_ADDR_E1       (0x43)
#define PI4IO_ADDR_E2       (0x44)
#define PI4IO_REG_ID        (0x01)
#define PI4IO_REG_IO_DIR    (0x03)  // 1 = output
#define PI4IO_REG_OUT       (0x05)
#define PI4IO_REG_OUT_HIZ   (0x07)
#define PI4IO_REG_IN_DEF    (0x09)
#define PI4IO_REG_PULL_EN   (0x0b)
#define PI4IO_REG_PULL_SEL  (0x0d)  // 1 = pull-up
#define PI4IO_REG_INT_MASK  (0x11)

typedef enum {
    PANEL_UNKNOWN = 0,
    PANEL_ILI9881C,
    PANEL_ST7123,
    PANEL_ST7121,
} panel_kind_t;

typedef struct {
    uint8_t cmd;
    const uint8_t *data;
    uint8_t len;
    uint16_t delay_ms;
} lcd_init_cmd_t;

#include "tab5_panel_init.h"

#define N(a) (sizeof(a) / sizeof((a)[0]))

static panel_kind_t panel_kind = PANEL_UNKNOWN;

const char *tab5_display_panel_name(void) {
    switch (panel_kind) {
        case PANEL_ILI9881C:
            return "ILI9881C";
        case PANEL_ST7123:
            return "ST7123";
        case PANEL_ST7121:
            return "ST7121";
        default:
            return "none";
    }
}

static esp_err_t pi4io_wr(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t val) {
    uint8_t b[2] = { reg, val };
    return i2c_master_transmit(dev, b, 2, 50);
}

// Board power-up: 5V rails, ESP32-C6 power, LCD and touch out of reset.
static esp_err_t tab5_power_init(i2c_master_bus_handle_t bus) {
    i2c_master_dev_handle_t e1 = NULL, e2 = NULL;
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = PI4IO_ADDR_E1,
        .scl_speed_hz = 400000,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &cfg, &e1), TAG, "add E1");
    cfg.device_address = PI4IO_ADDR_E2;
    esp_err_t r = i2c_master_bus_add_device(bus, &cfg, &e2);
    if (r != ESP_OK) {
        i2c_master_bus_rm_device(e1);
        return r;
    }

    uint8_t reg = PI4IO_REG_ID, id = 0;
    r = i2c_master_transmit_receive(e1, &reg, 1, &id, 1, 50);
    if (r != ESP_OK) {
        ESP_LOGE(TAG, "I/O expander 0x43 not responding");
        goto done;
    }

    // TP_INT high while the touch controller leaves reset -> GT911 at 0x14.
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << TAB5_TOUCH_INT_GPIO,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&io);
    gpio_set_level(TAB5_TOUCH_INT_GPIO, 1);

    // E1: all outputs except HP_DET; LCD_RST (P4) and TP_RST (P5) held low.
    r |= pi4io_wr(e1, PI4IO_REG_OUT, 0x44); // P2 EXT5V, P6 CAM_RST high
    r |= pi4io_wr(e1, PI4IO_REG_IO_DIR, 0x7f);
    r |= pi4io_wr(e1, PI4IO_REG_OUT_HIZ, 0x00);
    r |= pi4io_wr(e1, PI4IO_REG_PULL_SEL, 0x7f);
    r |= pi4io_wr(e1, PI4IO_REG_PULL_EN, 0x7f);
    // E2: WLAN_PWR_EN, USB5V_EN, CHG_EN on; CHG_STAT is an input.
    r |= pi4io_wr(e2, PI4IO_REG_IO_DIR, 0xb9);
    r |= pi4io_wr(e2, PI4IO_REG_OUT_HIZ, 0x06);
    r |= pi4io_wr(e2, PI4IO_REG_PULL_SEL, 0xb9);
    r |= pi4io_wr(e2, PI4IO_REG_PULL_EN, 0xf9);
    r |= pi4io_wr(e2, PI4IO_REG_IN_DEF, 0x40);
    r |= pi4io_wr(e2, PI4IO_REG_INT_MASK, 0xbf);
    r |= pi4io_wr(e2, PI4IO_REG_OUT, 0x89);
    vTaskDelay(pdMS_TO_TICKS(10));
    // Release LCD_RST by making P4 an input with the expander's pull-up (the
    // panel side has no pull-up), and drive TP_RST high.
    r |= pi4io_wr(e1, PI4IO_REG_IO_DIR, 0x6f);
    r |= pi4io_wr(e1, PI4IO_REG_OUT, 0x64); // P2 EXT5V, P5 TP_RST, P6 CAM_RST
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_direction(TAB5_TOUCH_INT_GPIO, GPIO_MODE_INPUT);
    vTaskDelay(pdMS_TO_TICKS(100)); // panel and touch boot

    // A GT911 released like that answers on I2C but comes up without its
    // configuration (all zero) and never scans. Reset it again with the
    // datasheet's timing: INT high through the reset edge (address 0x14),
    // then INT driven low for 50 ms before it becomes the interrupt output.
    if (i2c_master_probe(bus, 0x14, 20) == ESP_OK) {
        gpio_set_direction(TAB5_TOUCH_INT_GPIO, GPIO_MODE_OUTPUT);
        gpio_set_level(TAB5_TOUCH_INT_GPIO, 1);
        r |= pi4io_wr(e1, PI4IO_REG_OUT, 0x44); // TP_RST low
        vTaskDelay(pdMS_TO_TICKS(10));
        r |= pi4io_wr(e1, PI4IO_REG_OUT, 0x64); // TP_RST high
        vTaskDelay(pdMS_TO_TICKS(10));
        gpio_set_level(TAB5_TOUCH_INT_GPIO, 0);
        vTaskDelay(pdMS_TO_TICKS(55));
        gpio_set_direction(TAB5_TOUCH_INT_GPIO, GPIO_MODE_INPUT);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (r != ESP_OK) {
        ESP_LOGE(TAG, "I/O expander setup failed");
        r = ESP_FAIL;
    }

done:
    i2c_master_bus_rm_device(e2);
    i2c_master_bus_rm_device(e1);
    return r;
}

// Identify the panel from its touch controller (see top of file).
static panel_kind_t probe_by_touch(i2c_master_bus_handle_t bus) {
    for (int tries = 0; tries < 30; tries++) { // up to ~0.6 s after power-up
        if (i2c_master_probe(bus, 0x14, 20) == ESP_OK || i2c_master_probe(bus, 0x5d, 20) == ESP_OK) {
            return PANEL_ILI9881C;
        }
        if (i2c_master_probe(bus, 0x55, 20) == ESP_OK) {
            i2c_master_dev_handle_t dev = NULL;
            i2c_device_config_t cfg = {
                .dev_addr_length = I2C_ADDR_BIT_LEN_7,
                .device_address = 0x55,
                .scl_speed_hz = 100000,
            };
            uint8_t fw = 0;
            if (i2c_master_bus_add_device(bus, &cfg, &dev) == ESP_OK) {
                uint8_t reg[2] = {0x00, 0x00};
                i2c_master_transmit_receive(dev, reg, 2, &fw, 1, 50);
                i2c_master_bus_rm_device(dev);
            }
            return fw == 1 ? PANEL_ST7121 : PANEL_ST7123;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return PANEL_UNKNOWN;
}

static bool ili9881c_id_ok(esp_lcd_panel_io_handle_t io) {
    uint8_t id[2] = {0};
    esp_lcd_panel_io_tx_param(io, 0xff, (uint8_t[]) {0x98, 0x81, 0x01}, 3);
    esp_lcd_panel_io_rx_param(io, 0x00, &id[0], 1);
    esp_lcd_panel_io_rx_param(io, 0x01, &id[1], 1);
    esp_lcd_panel_io_tx_param(io, 0xff, (uint8_t[]) {0x98, 0x81, 0x00}, 3);
    return id[0] == 0x98 && id[1] == 0x81;
}

static esp_err_t send_init_cmds(esp_lcd_panel_io_handle_t io, const lcd_init_cmd_t *cmds, size_t n,
    uint16_t extra_delay_ms) {
    for (size_t i = 0; i < n; i++) {
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, cmds[i].cmd, cmds[i].len ? cmds[i].data : NULL,
            cmds[i].len), TAG, "cmd 0x%02x failed", cmds[i].cmd);
        uint16_t d = cmds[i].delay_ms + extra_delay_ms;
        if (d) {
            vTaskDelay(pdMS_TO_TICKS(d));
        }
    }
    return ESP_OK;
}

static esp_err_t open_dsi(panel_kind_t kind, esp_lcd_dsi_bus_handle_t *bus, esp_lcd_panel_io_handle_t *io) {
    esp_lcd_dsi_bus_config_t bus_cfg = {
        .bus_id = 0,
        .num_data_lanes = DSI_LANES,
        #if CONFIG_ESP32P4_SELECTS_REV_LESS_V3
        // Pre-v3 silicon cannot use XTAL as the PHY PLL reference.
        .phy_clk_src = MIPI_DSI_PHY_PLLREF_CLK_SRC_DEFAULT_LEGACY,
        #else
        .phy_clk_src = MIPI_DSI_PHY_PLLREF_CLK_SRC_DEFAULT,
        #endif
        .lane_bit_rate_mbps = kind == PANEL_ST7121 ? 900 : 1040,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_dsi_bus(&bus_cfg, bus), TAG, "DSI bus failed");
    esp_lcd_dbi_io_config_t dbi_cfg = {
        .virtual_channel = 0,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    esp_err_t err = esp_lcd_new_panel_io_dbi(*bus, &dbi_cfg, io);
    if (err != ESP_OK) {
        esp_lcd_del_dsi_bus(*bus);
        *bus = NULL;
    }
    return err;
}

static esp_err_t start_panel(uint16_t **fb) {
    // 1. Power the MIPI D-PHY.
    static esp_ldo_channel_handle_t ldo = NULL;
    if (ldo == NULL) {
        esp_ldo_channel_config_t ldo_cfg = {
            .chan_id = MIPI_DPHY_LDO_CHAN,
            .voltage_mv = MIPI_DPHY_LDO_MV,
        };
        ESP_RETURN_ON_ERROR(esp_ldo_acquire_channel(&ldo_cfg, &ldo), TAG, "LDO failed");
    }

    // 2. DSI bus and DBI command interface (the lane rate depends on the panel).
    bool guessed = panel_kind == PANEL_UNKNOWN;
    if (guessed) {
        panel_kind = PANEL_ILI9881C;
    }
    esp_lcd_dsi_bus_handle_t dsi_bus = NULL;
    esp_lcd_panel_io_handle_t io = NULL;
    ESP_RETURN_ON_ERROR(open_dsi(panel_kind, &dsi_bus, &io), TAG, "DSI");
    if (guessed && !ili9881c_id_ok(io)) {
        panel_kind = PANEL_ST7123;
        esp_lcd_panel_io_del(io);
        esp_lcd_del_dsi_bus(dsi_bus);
        ESP_RETURN_ON_ERROR(open_dsi(panel_kind, &dsi_bus, &io), TAG, "DSI");
    }

    // 3. Per-panel video timing (M5GFX specs for the Tab5).
    esp_lcd_dpi_panel_config_t dpi_cfg = {
        .virtual_channel = 0,
        .dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT,
        .in_color_format = LCD_COLOR_FMT_RGB565,
        .out_color_format = LCD_COLOR_FMT_RGB565,
        .num_fbs = 1,
        .video_timing = {
            .h_size = TAB5_LCD_H_RES,
            .v_size = TAB5_LCD_V_RES,
        },
    };
    esp_lcd_video_timing_t *t = &dpi_cfg.video_timing;
    switch (panel_kind) {
        case PANEL_ST7123:
            dpi_cfg.dpi_clock_freq_mhz = 80;
            t->hsync_pulse_width = 2;
            t->hsync_back_porch = 40;
            t->hsync_front_porch = 40;
            t->vsync_pulse_width = 2;   // back porch + pulse must stay 10
            t->vsync_back_porch = 8;
            t->vsync_front_porch = 220; // shorter stops the touch controller
            break;
        case PANEL_ST7121:
            dpi_cfg.dpi_clock_freq_mhz = 70;
            t->hsync_pulse_width = 2;
            t->hsync_back_porch = 40;
            t->hsync_front_porch = 40;
            t->vsync_pulse_width = 20;
            t->vsync_back_porch = 24;
            t->vsync_front_porch = 200;
            break;
        default: // ILI9881C
            dpi_cfg.dpi_clock_freq_mhz = 80;
            t->hsync_pulse_width = 40;
            t->hsync_back_porch = 140;
            t->hsync_front_porch = 40;
            t->vsync_pulse_width = 4;
            t->vsync_back_porch = 20;
            t->vsync_front_porch = 20;
            break;
    }

    esp_lcd_panel_handle_t panel = NULL;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_dpi(dsi_bus, &dpi_cfg, &panel), TAG, "DPI panel failed");

    // 4. Vendor init over DBI (LP mode), then start the video stream.
    switch (panel_kind) {
        case PANEL_ST7123:
            vTaskDelay(pdMS_TO_TICKS(20));
            ESP_RETURN_ON_ERROR(send_init_cmds(io, st7123_init_cmds, N(st7123_init_cmds), 0), TAG, "ST7123 init");
            break;
        case PANEL_ST7121:
            esp_lcd_panel_io_tx_param(io, LCD_CMD_SWRESET, NULL, 0);
            vTaskDelay(pdMS_TO_TICKS(120));
            ESP_RETURN_ON_ERROR(send_init_cmds(io, st7121_init_cmds, N(st7121_init_cmds), 5), TAG, "ST7121 init");
            break;
        default:
            esp_lcd_panel_io_tx_param(io, LCD_CMD_SWRESET, NULL, 0);
            vTaskDelay(pdMS_TO_TICKS(20));
            // 2-lane pad control on page 1, sleep out, MADCTL/COLMOD on page 0.
            esp_lcd_panel_io_tx_param(io, 0xff, (uint8_t[]) {0x98, 0x81, 0x01}, 3);
            esp_lcd_panel_io_tx_param(io, 0xb7, (uint8_t[]) {0x03}, 1);
            esp_lcd_panel_io_tx_param(io, 0xff, (uint8_t[]) {0x98, 0x81, 0x00}, 3);
            esp_lcd_panel_io_tx_param(io, LCD_CMD_SLPOUT, NULL, 0);
            vTaskDelay(pdMS_TO_TICKS(120));
            esp_lcd_panel_io_tx_param(io, LCD_CMD_MADCTL, (uint8_t[]) {0x00}, 1);
            esp_lcd_panel_io_tx_param(io, LCD_CMD_COLMOD, (uint8_t[]) {0x55}, 1); // 16 bpp
            ESP_RETURN_ON_ERROR(send_init_cmds(io, ili9881c_init_cmds, N(ili9881c_init_cmds), 0), TAG, "ILI9881C init");
            break;
    }
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(panel), TAG, "DPI start failed");
    esp_lcd_panel_io_tx_param(io, LCD_CMD_DISPON, NULL, 0);

    void *buf = NULL;
    ESP_RETURN_ON_ERROR(esp_lcd_dpi_panel_get_frame_buffer(panel, 1, &buf), TAG, "no frame buffer");
    *fb = buf;
    return ESP_OK;
}

static void backlight_init(void);

esp_err_t tab5_display_init(uint16_t **fb) {
    // The system I2C bus is only needed during bring-up.
    i2c_master_bus_handle_t bus = NULL;
    i2c_master_bus_config_t cfg = {
        .i2c_port = TAB5_SYS_I2C_PORT,
        .sda_io_num = TAB5_SYS_I2C_SDA,
        .scl_io_num = TAB5_SYS_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&cfg, &bus), TAG, "system I2C bus failed");
    esp_err_t err = tab5_power_init(bus);
    if (err == ESP_OK) {
        panel_kind = probe_by_touch(bus);
    }
    i2c_del_master_bus(bus);
    ESP_RETURN_ON_ERROR(err, TAG, "power-up failed");

    ESP_RETURN_ON_ERROR(start_panel(fb), TAG, "panel start failed");
    ESP_LOGI(TAG, "%s panel running", tab5_display_panel_name());

    backlight_init();
    return ESP_OK;
}

// ---------------------------------------------------------------------------
// Backlight brightness: PWM on GPIO22 from MCPWM, which machine.PWM (LEDC)
// doesn't use, so the two can't take each other's channels.

#define BL_RESOLUTION_HZ    (10000000)
#define BL_FREQ_HZ          (5000)  // as M5Stack's Tab5 BSP
#define BL_PERIOD           (BL_RESOLUTION_HZ / BL_FREQ_HZ)

static mcpwm_cmpr_handle_t bl_cmpr;
static mcpwm_gen_handle_t bl_gen;
static int bl_percent = 100;
static bool bl_enabled = true;

static void backlight_apply(void) {
    int p = bl_enabled ? bl_percent : 0;
    if (bl_gen == NULL) {
        gpio_set_level(TAB5_LCD_BACKLIGHT_GPIO, p > 0);
        return;
    }
    // Squared, so that the steps look even to the eye.
    uint32_t duty = (uint32_t)BL_PERIOD * p * p / 10000;
    if (p == 0) {
        mcpwm_generator_set_force_level(bl_gen, 0, true);
    } else if (duty >= BL_PERIOD) {
        mcpwm_generator_set_force_level(bl_gen, 1, true);
    } else {
        mcpwm_comparator_set_compare_value(bl_cmpr, duty < 1 ? 1 : duty);
        mcpwm_generator_set_force_level(bl_gen, -1, true);
    }
}

static esp_err_t backlight_pwm_init(void) {
    mcpwm_timer_handle_t timer;
    mcpwm_timer_config_t tcfg = {
        .group_id = 0,
        .clk_src = MCPWM_TIMER_CLK_SRC_DEFAULT,
        .resolution_hz = BL_RESOLUTION_HZ,
        .count_mode = MCPWM_TIMER_COUNT_MODE_UP,
        .period_ticks = BL_PERIOD,
    };
    ESP_RETURN_ON_ERROR(mcpwm_new_timer(&tcfg, &timer), TAG, "timer");
    mcpwm_oper_handle_t oper;
    mcpwm_operator_config_t ocfg = { .group_id = 0 };
    ESP_RETURN_ON_ERROR(mcpwm_new_operator(&ocfg, &oper), TAG, "operator");
    ESP_RETURN_ON_ERROR(mcpwm_operator_connect_timer(oper, timer), TAG, "connect");
    mcpwm_comparator_config_t ccfg = { .flags.update_cmp_on_tez = true };
    ESP_RETURN_ON_ERROR(mcpwm_new_comparator(oper, &ccfg, &bl_cmpr), TAG, "comparator");
    mcpwm_generator_config_t gcfg = { .gen_gpio_num = TAB5_LCD_BACKLIGHT_GPIO };
    ESP_RETURN_ON_ERROR(mcpwm_new_generator(oper, &gcfg, &bl_gen), TAG, "generator");
    // High from the start of each period until the compare value.
    ESP_RETURN_ON_ERROR(mcpwm_generator_set_action_on_timer_event(bl_gen,
        MCPWM_GEN_TIMER_EVENT_ACTION(MCPWM_TIMER_DIRECTION_UP, MCPWM_TIMER_EVENT_EMPTY, MCPWM_GEN_ACTION_HIGH)), TAG, "action");
    ESP_RETURN_ON_ERROR(mcpwm_generator_set_action_on_compare_event(bl_gen,
        MCPWM_GEN_COMPARE_EVENT_ACTION(MCPWM_TIMER_DIRECTION_UP, bl_cmpr, MCPWM_GEN_ACTION_LOW)), TAG, "action");
    ESP_RETURN_ON_ERROR(mcpwm_timer_enable(timer), TAG, "enable");
    ESP_RETURN_ON_ERROR(mcpwm_timer_start_stop(timer, MCPWM_TIMER_START_NO_STOP), TAG, "start");
    return ESP_OK;
}

#define BL_SETTING          "brightness"
#define BL_RESTORE_MIN      (10)    // never come back to a dark screen

static void backlight_init(void) {
    // The brightness last set (tab5_backlight_set saves it).
    int p = tab5_setting_get(BL_SETTING, 100);
    bl_percent = p < BL_RESTORE_MIN ? BL_RESTORE_MIN : p > 100 ? 100 : p;
    if (backlight_pwm_init() != ESP_OK) {
        // Just on and off, then.
        bl_gen = NULL;
        gpio_config_t bl = {
            .pin_bit_mask = 1ULL << TAB5_LCD_BACKLIGHT_GPIO,
            .mode = GPIO_MODE_OUTPUT,
        };
        gpio_config(&bl);
    }
    backlight_apply();
}

void tab5_backlight_set(int percent) {
    percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
    if (percent != bl_percent) {
        tab5_setting_set(BL_SETTING, percent);
    }
    bl_percent = percent;
    backlight_apply();
}

int tab5_backlight_get(void) {
    return bl_percent;
}

void tab5_backlight_enable(bool on) {
    bl_enabled = on;
    backlight_apply();
}
