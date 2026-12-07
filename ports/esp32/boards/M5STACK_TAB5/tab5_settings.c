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

// Settings kept over restarts (the screen brightness, the volume), as
// integers in NVS, namespace "tab5". Strings (the Wi-Fi network and
// password) are there too, written straight away (_setting_str).
//
// A change is written SAVE_DELAY_MS after the last one, so holding down a
// brightness key doesn't write the flash at every step. The writing is done
// by the keyboard task (tab5_settings_poll), and by tab5.poweroff() for
// anything still waiting (tab5_settings_flush).

#include <string.h>
#include "py/runtime.h"
#include "py/mperrno.h"
#include "tab5_board.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#if MICROPY_HW_TAB5_TERM

#define NAMESPACE       "tab5"
#define SAVE_DELAY_MS   (1000)
#define PENDING_MAX     (8)
#define KEY_MAX         (15)    // NVS's limit

static const char *TAG = "tab5_settings";

static struct {
    char key[KEY_MAX + 1];
    int32_t value;
} pending[PENDING_MAX];
static int pending_count;
static TickType_t save_at;
static portMUX_TYPE pending_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t write_lock;

int tab5_setting_get(const char *key, int dflt) {
    // A change not written yet is the value.
    int value = dflt;
    bool found = false;
    portENTER_CRITICAL(&pending_mux);
    for (int i = 0; i < pending_count; i++) {
        if (!strcmp(pending[i].key, key)) {
            value = pending[i].value;
            found = true;
        }
    }
    portEXIT_CRITICAL(&pending_mux);
    if (found) {
        return value;
    }
    nvs_handle_t h;
    if (nvs_open(NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        int32_t v;
        if (nvs_get_i32(h, key, &v) == ESP_OK) {
            value = v;
        }
        nvs_close(h);
    }
    return value;
}

void tab5_setting_set(const char *key, int value) {
    if (strlen(key) > KEY_MAX) {
        return;
    }
    portENTER_CRITICAL(&pending_mux);
    int i = 0;
    while (i < pending_count && strcmp(pending[i].key, key)) {
        i++;
    }
    if (i < PENDING_MAX) {
        if (i == pending_count) {
            strcpy(pending[i].key, key);
            pending_count++;
        }
        pending[i].value = value;
    }
    save_at = (xTaskGetTickCount() + pdMS_TO_TICKS(SAVE_DELAY_MS)) | 1;
    portEXIT_CRITICAL(&pending_mux);
}

// Write everything waiting to NVS.
void tab5_settings_flush(void) {
    if (write_lock == NULL) {
        // Created here the first time: the keyboard task or the MicroPython
        // task, both after startup.
        SemaphoreHandle_t lock = xSemaphoreCreateMutex();
        portENTER_CRITICAL(&pending_mux);
        if (write_lock == NULL) {
            write_lock = lock;
            lock = NULL;
        }
        portEXIT_CRITICAL(&pending_mux);
        if (lock != NULL) {
            vSemaphoreDelete(lock);
        }
    }
    xSemaphoreTake(write_lock, portMAX_DELAY);
    int n;
    typeof(pending) items;
    portENTER_CRITICAL(&pending_mux);
    n = pending_count;
    memcpy(items, pending, sizeof(items));
    pending_count = 0;
    save_at = 0;
    portEXIT_CRITICAL(&pending_mux);
    if (n > 0) {
        nvs_handle_t h;
        esp_err_t err = nvs_open(NAMESPACE, NVS_READWRITE, &h);
        if (err == ESP_OK) {
            for (int i = 0; i < n && err == ESP_OK; i++) {
                err = nvs_set_i32(h, items[i].key, items[i].value);
            }
            if (err == ESP_OK) {
                err = nvs_commit(h);
            }
            nvs_close(h);
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "saving settings failed: %s", esp_err_to_name(err));
        }
    }
    xSemaphoreGive(write_lock);
}

// Called by the keyboard task every few milliseconds.
void tab5_settings_poll(void) {
    TickType_t at = save_at;
    if (at != 0 && (int32_t)(xTaskGetTickCount() - at) >= 0) {
        tab5_settings_flush();
    }
}

// _tab5._setting(key[, value]): get (None if never set), or set and save.
// For frozen Python (tab5.audio keeps its volume with it).
static mp_obj_t tab5_setting(size_t n_args, const mp_obj_t *args) {
    const char *key = mp_obj_str_get_str(args[0]);
    if (n_args == 1) {
        const int none = INT32_MIN;
        int v = tab5_setting_get(key, none);
        return v == none ? mp_const_none : mp_obj_new_int(v);
    }
    if (strlen(key) > KEY_MAX) {
        mp_raise_ValueError(MP_ERROR_TEXT("key too long"));
    }
    tab5_setting_set(key, mp_obj_get_int(args[1]));
    return mp_const_none;
}
MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(tab5_setting_obj, 1, 2, tab5_setting);

// _tab5._setting_str(key[, value]): a string setting (the Wi-Fi network and
// password). Get returns None if never set; set writes NVS straight away;
// set to None erases it. For frozen Python (tab5.config).
static mp_obj_t tab5_setting_str(size_t n_args, const mp_obj_t *args) {
    const char *key = mp_obj_str_get_str(args[0]);
    if (strlen(key) > KEY_MAX) {
        mp_raise_ValueError(MP_ERROR_TEXT("key too long"));
    }
    nvs_handle_t h;
    if (n_args == 1) {
        mp_obj_t result = mp_const_none;
        if (nvs_open(NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
            size_t len = 0;
            if (nvs_get_str(h, key, NULL, &len) == ESP_OK && len > 0) {
                vstr_t vstr;
                vstr_init_len(&vstr, len);
                if (nvs_get_str(h, key, vstr.buf, &len) == ESP_OK) {
                    vstr.len = len - 1; // without the terminating 0
                    result = mp_obj_new_str_from_vstr(&vstr);
                } else {
                    vstr_clear(&vstr);
                }
            }
            nvs_close(h);
        }
        return result;
    }
    const char *value = NULL;
    if (args[1] != mp_const_none) {
        size_t len;
        value = mp_obj_str_get_data(args[1], &len);
        if (len != strlen(value) || len > 255) {
            mp_raise_ValueError(MP_ERROR_TEXT("bad value"));
        }
    }
    esp_err_t err = nvs_open(NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        if (value != NULL) {
            err = nvs_set_str(h, key, value);
        } else {
            err = nvs_erase_key(h, key);
            if (err == ESP_ERR_NVS_NOT_FOUND) {
                err = ESP_OK;
            }
        }
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        mp_raise_OSError(err == ESP_ERR_NVS_NOT_ENOUGH_SPACE ? MP_ENOSPC : MP_EIO);
    }
    return mp_const_none;
}
MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(tab5_setting_str_obj, 1, 2, tab5_setting_str);

#endif // MICROPY_HW_TAB5_TERM
