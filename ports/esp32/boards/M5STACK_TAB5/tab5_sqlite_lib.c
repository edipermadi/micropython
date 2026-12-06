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

// SQLite itself: the official amalgamation (sqlite/sqlite3.c, SQLite 3.54.1
// from sqlite.org, unmodified; public domain) built for MicroPython on the
// Tab5. It is its own translation unit, apart from MicroPython's headers
// (both define MIN and MAX). The OS layer (file access through MicroPython's
// FAT filesystems, memory in PSRAM) is in tab5_sqlite.c.

// Release build: SQLite's assert()s call helpers that only exist with
// SQLITE_DEBUG, so make assert() a true no-op whatever the IDF's assertion
// setting. assert.h is #pragma once, so including it first sticks.
#define NDEBUG 1
#include <assert.h>
#undef assert
#define assert(x) ((void)0)

#define SQLITE_OS_OTHER                 1   // no os_unix: tab5_sqlite.c's VFS
#define SQLITE_THREADSAFE               0   // used from the MicroPython task only
#define SQLITE_OMIT_WAL                 1   // needs shared memory
#define SQLITE_OMIT_LOAD_EXTENSION      1
#define SQLITE_OMIT_SHARED_CACHE        1
#define SQLITE_OMIT_DEPRECATED          1
#define SQLITE_DQS                      0   // "..." is an identifier, not a string
#define SQLITE_DEFAULT_MEMSTATUS        0
#define SQLITE_TEMP_STORE               3   // temporary tables and indices in RAM
#define SQLITE_DEFAULT_CACHE_SIZE       (-1024) // 1 MiB page cache (PSRAM)
#define SQLITE_MAX_MMAP_SIZE            0
#define SQLITE_LIKE_DOESNT_MATCH_BLOBS  1
#define SQLITE_ENABLE_MATH_FUNCTIONS    1
#define HAVE_LOCALTIME_R                1
#define HAVE_GMTIME_R                   1

// Third-party code: keep the build quiet (MicroPython builds with -Werror).
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wmisleading-indentation"
#pragma GCC diagnostic ignored "-Wcast-function-type"
#pragma GCC diagnostic ignored "-Wstringop-overflow"
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#pragma GCC diagnostic ignored "-Wdiscarded-qualifiers"
#pragma GCC diagnostic ignored "-Wold-style-declaration"
#pragma GCC diagnostic ignored "-Wtype-limits"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#include "sqlite/sqlite3.c"
#pragma GCC diagnostic pop
