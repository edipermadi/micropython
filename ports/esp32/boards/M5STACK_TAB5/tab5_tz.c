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

// The time zone: tab5.timezone("Asia/Singapore"), kept in NVS. The clocks
// (the system's, as time.time() and time.localtime() give it, and the RTC
// chip's) stay in UTC; tab5.localtime() and the status bar show local time,
// daylight saving included, through newlib's TZ rules (see make_tz.py).

#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include "py/runtime.h"
#include "shared/timeutils/timeutils.h"
#include "tab5_board.h"
#include "nvs.h"
#include "tab5_tz.h"

#if MICROPY_HW_TAB5_TERM

#define NAMESPACE       "tab5"
#define KEY             "tz"
#define NAME_MAX_LEN    (48)

static char tz_name[NAME_MAX_LEN] = "UTC";
static bool tz_loaded;

static int tz_find(const char *name) {
    int lo = 0, hi = TZ_COUNT - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        int c = strcmp(tz_table[mid][0], name);
        if (c == 0) {
            return mid;
        } else if (c < 0) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return -1;
}

static void tz_apply(int i) {
    setenv("TZ", tz_table[i][1], 1);
    tzset();
}

// The saved time zone, the first time it is needed.
static void tz_load(void) {
    if (tz_loaded) {
        return;
    }
    tz_loaded = true;
    char name[NAME_MAX_LEN];
    size_t len = sizeof(name);
    nvs_handle_t h;
    if (nvs_open(NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_str(h, KEY, name, &len) == ESP_OK && tz_find(name) >= 0) {
            strcpy(tz_name, name);
        }
        nvs_close(h);
    }
    tz_apply(tz_find(tz_name));
}

// secs (MicroPython's epoch) in local time; returns the zone's abbreviation.
static const char *tz_local(mp_timestamp_t secs, struct tm *tm) {
    tz_load();
    #if MICROPY_EPOCH_IS_1970
    time_t t = secs;
    #else
    time_t t = (time_t)secs + TIMEUTILS_SECONDS_1970_TO_2000;
    #endif
    localtime_r(&t, tm);
    return tm->tm_isdst > 0 ? tzname[1] : tzname[0];
}

void tab5_local_time(timeutils_struct_time_t *out) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm tm;
    tz_local(tv.tv_sec, &tm);
    out->tm_year = tm.tm_year + 1900;
    out->tm_mon = tm.tm_mon + 1;
    out->tm_mday = tm.tm_mday;
    out->tm_hour = tm.tm_hour;
    out->tm_min = tm.tm_min;
    out->tm_sec = tm.tm_sec;
    out->tm_wday = (tm.tm_wday + 6) % 7;  // Monday 0, as time.localtime()
    out->tm_yday = tm.tm_yday + 1;
}

// tab5.timezone([name]): the time zone's name, or set it (and save it).
static mp_obj_t tab5_timezone(size_t n_args, const mp_obj_t *args) {
    tz_load();
    if (n_args == 0) {
        return mp_obj_new_str(tz_name, strlen(tz_name));
    }
    const char *name = mp_obj_str_get_str(args[0]);
    int i = tz_find(name);
    if (i < 0) {
        mp_raise_ValueError(MP_ERROR_TEXT("unknown time zone (see tab5.timezones())"));
    }
    strcpy(tz_name, tz_table[i][0]);
    tz_apply(i);
    nvs_handle_t h;
    esp_err_t err = nvs_open(NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_str(h, KEY, tz_name);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        mp_raise_OSError(err);
    }
    return mp_const_none;
}
MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(tab5_timezone_obj, 0, 1, tab5_timezone);

// tab5.timezones([prefix]): the names known, eg tab5.timezones("Asia/").
static mp_obj_t tab5_timezones(size_t n_args, const mp_obj_t *args) {
    size_t plen = 0;
    const char *prefix = n_args > 0 ? mp_obj_str_get_data(args[0], &plen) : "";
    mp_obj_t list = mp_obj_new_list(0, NULL);
    for (int i = 0; i < TZ_COUNT; i++) {
        const char *n = tz_table[i][0];
        if (strncmp(n, prefix, plen) == 0) {
            mp_obj_list_append(list, mp_obj_new_str(n, strlen(n)));
        }
    }
    return list;
}
MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(tab5_timezones_obj, 0, 1, tab5_timezones);

// tab5.localtime([secs]): as time.localtime(), in the time zone, plus its
// abbreviation and UTC offset in seconds:
// (year, month, mday, hour, minute, second, weekday, yearday, 'SGT', 28800).
static mp_obj_t tab5_localtime(size_t n_args, const mp_obj_t *args) {
    mp_timestamp_t secs;
    if (n_args == 0 || args[0] == mp_const_none) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        secs = tv.tv_sec;
    } else {
        secs = timeutils_obj_get_timestamp(args[0]);
    }
    struct tm tm;
    const char *abbr = tz_local(secs, &tm);
    // The offset: local time read as UTC, less the time itself.
    #if MICROPY_EPOCH_IS_1970
    mp_int_t offset = (mp_int_t)(timeutils_seconds_since_1970(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
        tm.tm_hour, tm.tm_min, tm.tm_sec) - secs);
    #else
    mp_int_t offset = (mp_int_t)(timeutils_seconds_since_1970(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
        tm.tm_hour, tm.tm_min, tm.tm_sec) - TIMEUTILS_SECONDS_1970_TO_2000 - secs);
    #endif
    mp_obj_t items[10] = {
        mp_obj_new_int(tm.tm_year + 1900),
        mp_obj_new_int(tm.tm_mon + 1),
        mp_obj_new_int(tm.tm_mday),
        mp_obj_new_int(tm.tm_hour),
        mp_obj_new_int(tm.tm_min),
        mp_obj_new_int(tm.tm_sec),
        mp_obj_new_int((tm.tm_wday + 6) % 7),
        mp_obj_new_int(tm.tm_yday + 1),
        mp_obj_new_str(abbr, strlen(abbr)),
        mp_obj_new_int(offset),
    };
    return mp_obj_new_tuple(10, items);
}
MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(tab5_localtime_obj, 0, 1, tab5_localtime);

#endif // MICROPY_HW_TAB5_TERM
