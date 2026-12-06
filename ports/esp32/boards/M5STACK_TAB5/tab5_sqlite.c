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

// SQLite for MicroPython on the Tab5: the OS layer SQLite is built for
// (SQLITE_OS_OTHER, see tab5_sqlite_lib.c) and the _sqlite3 module that the
// frozen sqlite3.py builds the DB-API on.
//
// Files: the microSD card is mounted by MicroPython (VfsFat, its own copy of
// FatFs), so ESP-IDF's POSIX open() can't see it. The VFS here finds the
// mounted FAT filesystem a path is on and uses FatFs on it directly. A
// database must therefore be on a FAT filesystem (or be ":memory:").
//
// Single connection use from the MicroPython task (SQLITE_THREADSAFE=0), and
// no file locking, so nothing else may open the file meanwhile.
//
// Memory: all of SQLite's allocations are in PSRAM, outside the GC heap.

#include <string.h>
#include <sys/time.h>
#include "py/runtime.h"
#include "py/objstr.h"
#include "py/mpstate.h"
#include "py/mphal.h"
#include "extmod/vfs.h"
#include "extmod/vfs_fat.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "sqlite/sqlite3.h"

#if MICROPY_HW_TAB5_TERM

// ---------------------------------------------------------------------------
// Memory: PSRAM, with the size kept in front of each block.

static void *mem_malloc(int n) {
    int64_t *p = heap_caps_malloc(n + 8, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        return NULL;
    }
    p[0] = n;
    return p + 1;
}

static void mem_free(void *p) {
    if (p != NULL) {
        heap_caps_free((int64_t *)p - 1);
    }
}

static void *mem_realloc(void *p, int n) {
    int64_t *q = heap_caps_realloc((int64_t *)p - 1, n + 8, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (q == NULL) {
        return NULL;
    }
    q[0] = n;
    return q + 1;
}

static int mem_size(void *p) {
    return p == NULL ? 0 : (int)((int64_t *)p)[-1];
}

static int mem_roundup(int n) {
    return (n + 7) & ~7;
}

static int mem_init(void *arg) {
    return SQLITE_OK;
}

static void mem_shutdown(void *arg) {
}

static const sqlite3_mem_methods mem_methods = {
    mem_malloc, mem_free, mem_realloc, mem_size, mem_roundup, mem_init, mem_shutdown, NULL,
};

// ---------------------------------------------------------------------------
// Files, on MicroPython's mounted FAT filesystems.

typedef struct {
    sqlite3_file base;  // must be first
    FATFS *fs;          // the filesystem the file is on
    FIL fp;
    bool open;
    char *delete_path;  // deleted on close (temporary files)
} vfs_file_t;

// The filesystem a path is on, and the path within it; NULL if it isn't a
// mounted FAT filesystem.
static FATFS *lookup_fs(const char *path, const char **rel) {
    mp_vfs_mount_t *m = mp_vfs_lookup_path(path, rel);
    if (m == MP_VFS_NONE || m == MP_VFS_ROOT || !mp_obj_is_type(m->obj, &mp_fat_vfs_type)) {
        return NULL;
    }
    return &((fs_user_mount_t *)MP_OBJ_TO_PTR(m->obj))->fatfs;
}

// Whether fs is still mounted: if Python unmounted it, its memory may be gone.
static bool fs_mounted(FATFS *fs) {
    for (mp_vfs_mount_t *m = MP_STATE_VM(vfs_mount_table); m != NULL; m = m->next) {
        if (mp_obj_is_type(m->obj, &mp_fat_vfs_type) && &((fs_user_mount_t *)MP_OBJ_TO_PTR(m->obj))->fatfs == fs) {
            return true;
        }
    }
    return false;
}

static int vfs_close(sqlite3_file *f) {
    vfs_file_t *p = (vfs_file_t *)f;
    if (p->open && fs_mounted(p->fs)) {
        f_close(&p->fp);
        if (p->delete_path != NULL) {
            f_unlink(p->fs, p->delete_path);
        }
    }
    p->open = false;
    sqlite3_free(p->delete_path);
    p->delete_path = NULL;
    return SQLITE_OK;
}

static int vfs_read(sqlite3_file *f, void *buf, int amt, sqlite3_int64 ofst) {
    vfs_file_t *p = (vfs_file_t *)f;
    if (!fs_mounted(p->fs)) {
        return SQLITE_IOERR_READ;
    }
    // Never seek past the end to read: on a file open for writing, FatFs
    // grows the file when seeking beyond it.
    FSIZE_t size = f_size(&p->fp);
    if ((FSIZE_t)ofst >= size) {
        memset(buf, 0, amt);
        return SQLITE_IOERR_SHORT_READ;
    }
    UINT got = 0;
    if (f_lseek(&p->fp, ofst) != FR_OK || f_read(&p->fp, buf, amt, &got) != FR_OK) {
        return SQLITE_IOERR_READ;
    }
    if ((int)got < amt) {
        memset((char *)buf + got, 0, amt - got);
        return SQLITE_IOERR_SHORT_READ;
    }
    return SQLITE_OK;
}

static int vfs_write(sqlite3_file *f, const void *buf, int amt, sqlite3_int64 ofst) {
    vfs_file_t *p = (vfs_file_t *)f;
    if (!fs_mounted(p->fs)) {
        return SQLITE_IOERR_WRITE;
    }
    UINT put = 0;
    if (f_lseek(&p->fp, ofst) != FR_OK) {
        return SQLITE_IOERR_WRITE;
    }
    FRESULT r = f_write(&p->fp, buf, amt, &put);
    if (r != FR_OK) {
        return SQLITE_IOERR_WRITE;
    }
    return (int)put < amt ? SQLITE_FULL : SQLITE_OK;
}

static int vfs_truncate(sqlite3_file *f, sqlite3_int64 size) {
    vfs_file_t *p = (vfs_file_t *)f;
    if (!fs_mounted(p->fs)) {
        return SQLITE_IOERR_TRUNCATE;
    }
    if ((FSIZE_t)size >= f_size(&p->fp)) {
        return SQLITE_OK;
    }
    if (f_lseek(&p->fp, size) != FR_OK || f_truncate(&p->fp) != FR_OK) {
        return SQLITE_IOERR_TRUNCATE;
    }
    return SQLITE_OK;
}

static int vfs_sync(sqlite3_file *f, int flags) {
    vfs_file_t *p = (vfs_file_t *)f;
    if (!fs_mounted(p->fs) || f_sync(&p->fp) != FR_OK) {
        return SQLITE_IOERR_FSYNC;
    }
    return SQLITE_OK;
}

static int vfs_file_size(sqlite3_file *f, sqlite3_int64 *size) {
    vfs_file_t *p = (vfs_file_t *)f;
    if (!fs_mounted(p->fs)) {
        return SQLITE_IOERR_FSTAT;
    }
    *size = f_size(&p->fp);
    return SQLITE_OK;
}

// One process: nothing to lock against.
static int vfs_lock(sqlite3_file *f, int level) {
    return SQLITE_OK;
}

static int vfs_unlock(sqlite3_file *f, int level) {
    return SQLITE_OK;
}

static int vfs_check_reserved(sqlite3_file *f, int *out) {
    *out = 0;
    return SQLITE_OK;
}

static int vfs_file_control(sqlite3_file *f, int op, void *arg) {
    return SQLITE_NOTFOUND;
}

static int vfs_sector_size(sqlite3_file *f) {
    return 512;
}

static int vfs_device_chars(sqlite3_file *f) {
    return 0;
}

static const sqlite3_io_methods vfs_io = {
    1,
    vfs_close, vfs_read, vfs_write, vfs_truncate, vfs_sync, vfs_file_size,
    vfs_lock, vfs_unlock, vfs_check_reserved, vfs_file_control,
    vfs_sector_size, vfs_device_chars,
};

static int vfs_open(sqlite3_vfs *vfs, sqlite3_filename name, sqlite3_file *f, int flags, int *out_flags) {
    vfs_file_t *p = (vfs_file_t *)f;
    memset(p, 0, sizeof(*p));
    char tmp[32];
    if (name == NULL) {
        // A temporary file (rare: temporary storage is in RAM).
        static unsigned n;
        snprintf(tmp, sizeof(tmp), "/.sqlite_tmp%u", n++);
        name = tmp;
        flags |= SQLITE_OPEN_DELETEONCLOSE | SQLITE_OPEN_CREATE;
    }
    const char *rel;
    p->fs = lookup_fs(name, &rel);
    if (p->fs == NULL) {
        return SQLITE_CANTOPEN;
    }
    BYTE mode = FA_READ;
    if (flags & SQLITE_OPEN_READWRITE) {
        mode |= FA_WRITE;
    }
    if (flags & SQLITE_OPEN_EXCLUSIVE) {
        mode |= FA_CREATE_NEW;
    } else if (flags & SQLITE_OPEN_CREATE) {
        mode |= FA_OPEN_ALWAYS;
    }
    if (f_open(p->fs, &p->fp, rel, mode) != FR_OK) {
        return SQLITE_CANTOPEN;
    }
    p->open = true;
    if (flags & SQLITE_OPEN_DELETEONCLOSE) {
        p->delete_path = sqlite3_mprintf("%s", rel);
    }
    if (out_flags != NULL) {
        *out_flags = flags;
    }
    p->base.pMethods = &vfs_io;
    return SQLITE_OK;
}

static int vfs_delete(sqlite3_vfs *vfs, const char *name, int sync_dir) {
    const char *rel;
    FATFS *fs = lookup_fs(name, &rel);
    if (fs == NULL) {
        return SQLITE_IOERR_DELETE;
    }
    FRESULT r = f_unlink(fs, rel);
    return r == FR_OK ? SQLITE_OK : r == FR_NO_FILE ? SQLITE_IOERR_DELETE_NOENT : SQLITE_IOERR_DELETE;
}

static int vfs_access(sqlite3_vfs *vfs, const char *name, int flags, int *out) {
    const char *rel;
    FATFS *fs = lookup_fs(name, &rel);
    FILINFO fno;
    *out = fs != NULL && f_stat(fs, rel, &fno) == FR_OK;
    return SQLITE_OK;
}

static int vfs_full_pathname(sqlite3_vfs *vfs, const char *name, int n, char *out) {
    // Relative paths stay relative: FatFs resolves them from its own current
    // directory, as Python's open() does.
    sqlite3_snprintf(n, out, "%s", name);
    return SQLITE_OK;
}

static int vfs_randomness(sqlite3_vfs *vfs, int n, char *out) {
    esp_fill_random(out, n);
    return n;
}

static int vfs_sleep(sqlite3_vfs *vfs, int us) {
    mp_hal_delay_us(us);
    return us;
}

static int vfs_current_time_i64(sqlite3_vfs *vfs, sqlite3_int64 *out) {
    // Milliseconds since the Julian epoch.
    struct timeval tv;
    gettimeofday(&tv, NULL);
    *out = (sqlite3_int64)tv.tv_sec * 1000 + tv.tv_usec / 1000 + 210866760000000LL;
    return SQLITE_OK;
}

static int vfs_current_time(sqlite3_vfs *vfs, double *out) {
    sqlite3_int64 ms;
    vfs_current_time_i64(vfs, &ms);
    *out = ms / 86400000.0;
    return SQLITE_OK;
}

static int vfs_last_error(sqlite3_vfs *vfs, int n, char *out) {
    return 0;
}

static sqlite3_vfs mp_vfs = {
    2, sizeof(vfs_file_t), 256, NULL, "micropython", NULL,
    vfs_open, vfs_delete, vfs_access, vfs_full_pathname,
    NULL, NULL, NULL, NULL,
    vfs_randomness, vfs_sleep, vfs_current_time, vfs_last_error,
    vfs_current_time_i64,
};

int sqlite3_os_init(void) {
    return sqlite3_vfs_register(&mp_vfs, 1);
}

int sqlite3_os_end(void) {
    return SQLITE_OK;
}

static void sqlite_start(void) {
    static bool started;
    if (!started) {
        sqlite3_config(SQLITE_CONFIG_MALLOC, &mem_methods);
        if (sqlite3_initialize() != SQLITE_OK) {
            mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("SQLite failed to start"));
        }
        started = true;
    }
}

// ---------------------------------------------------------------------------
// Exceptions, as in CPython's sqlite3.

#define DEFINE_EXC(c_name, py_name, base) \
    MP_DEFINE_CONST_OBJ_TYPE(c_name, py_name, MP_TYPE_FLAG_NONE, \
    make_new, mp_obj_exception_make_new, print, mp_obj_exception_print, \
    attr, mp_obj_exception_attr, parent, base)

DEFINE_EXC(sqlite_Error, MP_QSTR_Error, &mp_type_Exception);
DEFINE_EXC(sqlite_Warning, MP_QSTR_Warning, &mp_type_Exception);
DEFINE_EXC(sqlite_InterfaceError, MP_QSTR_InterfaceError, &sqlite_Error);
DEFINE_EXC(sqlite_DatabaseError, MP_QSTR_DatabaseError, &sqlite_Error);
DEFINE_EXC(sqlite_DataError, MP_QSTR_DataError, &sqlite_DatabaseError);
DEFINE_EXC(sqlite_OperationalError, MP_QSTR_OperationalError, &sqlite_DatabaseError);
DEFINE_EXC(sqlite_IntegrityError, MP_QSTR_IntegrityError, &sqlite_DatabaseError);
DEFINE_EXC(sqlite_InternalError, MP_QSTR_InternalError, &sqlite_DatabaseError);
DEFINE_EXC(sqlite_ProgrammingError, MP_QSTR_ProgrammingError, &sqlite_DatabaseError);
DEFINE_EXC(sqlite_NotSupportedError, MP_QSTR_NotSupportedError, &sqlite_DatabaseError);

static MP_NORETURN void raise_rc(sqlite3 *db, int rc) {
    const mp_obj_type_t *type;
    switch (rc & 0xff) {
        case SQLITE_INTERRUPT:
            // Ctrl-C (see progress()): raise the KeyboardInterrupt.
            mp_handle_pending(true);
            type = &sqlite_OperationalError;
            break;
        case SQLITE_NOMEM:
            mp_raise_type(&mp_type_MemoryError);
        case SQLITE_CONSTRAINT:
        case SQLITE_MISMATCH:
            type = &sqlite_IntegrityError;
            break;
        case SQLITE_MISUSE:
        case SQLITE_RANGE:
            type = &sqlite_ProgrammingError;
            break;
        case SQLITE_INTERNAL:
        case SQLITE_NOTFOUND:
            type = &sqlite_InternalError;
            break;
        case SQLITE_TOOBIG:
            type = &sqlite_DataError;
            break;
        case SQLITE_CORRUPT:
        case SQLITE_NOTADB:
        case SQLITE_FORMAT:
            type = &sqlite_DatabaseError;
            break;
        default:
            type = &sqlite_OperationalError;
            break;
    }
    const char *msg = db != NULL ? sqlite3_errmsg(db) : sqlite3_errstr(rc);
    mp_raise_msg_varg(type, MP_ERROR_TEXT("%s"), msg);
}

// ---------------------------------------------------------------------------
// _sqlite3.Db: a connection.

typedef struct {
    mp_obj_base_t base;
    sqlite3 *db;
} db_obj_t;

typedef struct {
    mp_obj_base_t base;
    sqlite3_stmt *stmt;
    db_obj_t *db;   // keeps the connection alive
} stmt_obj_t;

static const mp_obj_type_t db_type;
static const mp_obj_type_t stmt_type;

static sqlite3 *db_get(mp_obj_t self_in) {
    db_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (self->db == NULL) {
        mp_raise_msg(&sqlite_ProgrammingError, MP_ERROR_TEXT("Cannot operate on a closed database."));
    }
    return self->db;
}

// Called by SQLite every so often while it works: stops it (SQLITE_INTERRUPT)
// when Ctrl-C has been pressed, so the KeyboardInterrupt can be raised once
// SQLite is out of the way.
static int progress(void *arg) {
    return MP_STATE_MAIN_THREAD(mp_pending_exception) != MP_OBJ_NULL;
}

// _sqlite3.open(path) -> Db
static mp_obj_t mod_open(mp_obj_t path_in) {
    sqlite_start();
    const char *path = mp_obj_str_get_str(path_in);
    db_obj_t *self = mp_obj_malloc_with_finaliser(db_obj_t, &db_type);
    self->db = NULL;
    int rc = sqlite3_open_v2(path, &self->db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_URI, NULL);
    if (rc != SQLITE_OK) {
        if (self->db == NULL) {
            raise_rc(NULL, rc);
        }
        // Keep the message, then close.
        vstr_t msg;
        vstr_init(&msg, 64);
        vstr_add_str(&msg, sqlite3_errmsg(self->db));
        sqlite3_close_v2(self->db);
        self->db = NULL;
        mp_raise_msg_varg(&sqlite_OperationalError, MP_ERROR_TEXT("%s: %s"), vstr_null_terminated_str(&msg), path);
    }
    sqlite3_extended_result_codes(self->db, 0);
    sqlite3_progress_handler(self->db, 1000, progress, NULL);
    return MP_OBJ_FROM_PTR(self);
}
static MP_DEFINE_CONST_FUN_OBJ_1(mod_open_obj, mod_open);

static mp_obj_t db_close(mp_obj_t self_in) {
    db_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (self->db != NULL) {
        // _v2: the statements still open are finalised later, by their
        // own finalisers, after which SQLite frees the connection.
        sqlite3_close_v2(self->db);
        self->db = NULL;
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(db_close_obj, db_close);

// Db.prepare(sql) -> (Stmt or None, rest of sql)
static mp_obj_t db_prepare(mp_obj_t self_in, mp_obj_t sql_in) {
    sqlite3 *db = db_get(self_in);
    size_t len;
    const char *sql = mp_obj_str_get_data(sql_in, &len);
    sqlite3_stmt *stmt = NULL;
    const char *tail = NULL;
    int rc = sqlite3_prepare_v2(db, sql, (int)len, &stmt, &tail);
    if (rc != SQLITE_OK) {
        raise_rc(db, rc);
    }
    mp_obj_t res[2] = { mp_const_none, mp_obj_new_str(tail, sql + len - tail) };
    if (stmt != NULL) {
        stmt_obj_t *s = mp_obj_malloc_with_finaliser(stmt_obj_t, &stmt_type);
        s->stmt = stmt;
        s->db = MP_OBJ_TO_PTR(self_in);
        res[0] = MP_OBJ_FROM_PTR(s);
    }
    return mp_obj_new_tuple(2, res);
}
static MP_DEFINE_CONST_FUN_OBJ_2(db_prepare_obj, db_prepare);

// Db.exec(sql): run statements without results (sqlite3_exec).
static mp_obj_t db_exec(mp_obj_t self_in, mp_obj_t sql_in) {
    sqlite3 *db = db_get(self_in);
    int rc = sqlite3_exec(db, mp_obj_str_get_str(sql_in), NULL, NULL, NULL);
    if (rc != SQLITE_OK) {
        raise_rc(db, rc);
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(db_exec_obj, db_exec);

static mp_obj_t db_changes(mp_obj_t self_in) {
    return mp_obj_new_int_from_ll(sqlite3_changes64(db_get(self_in)));
}
static MP_DEFINE_CONST_FUN_OBJ_1(db_changes_obj, db_changes);

static mp_obj_t db_total_changes(mp_obj_t self_in) {
    return mp_obj_new_int_from_ll(sqlite3_total_changes64(db_get(self_in)));
}
static MP_DEFINE_CONST_FUN_OBJ_1(db_total_changes_obj, db_total_changes);

static mp_obj_t db_last_insert_rowid(mp_obj_t self_in) {
    return mp_obj_new_int_from_ll(sqlite3_last_insert_rowid(db_get(self_in)));
}
static MP_DEFINE_CONST_FUN_OBJ_1(db_last_insert_rowid_obj, db_last_insert_rowid);

static mp_obj_t db_autocommit(mp_obj_t self_in) {
    return mp_obj_new_bool(sqlite3_get_autocommit(db_get(self_in)));
}
static MP_DEFINE_CONST_FUN_OBJ_1(db_autocommit_obj, db_autocommit);

static const mp_rom_map_elem_t db_locals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___del__), MP_ROM_PTR(&db_close_obj) },
    { MP_ROM_QSTR(MP_QSTR_close), MP_ROM_PTR(&db_close_obj) },
    { MP_ROM_QSTR(MP_QSTR_prepare), MP_ROM_PTR(&db_prepare_obj) },
    { MP_ROM_QSTR(MP_QSTR_exec), MP_ROM_PTR(&db_exec_obj) },
    { MP_ROM_QSTR(MP_QSTR_changes), MP_ROM_PTR(&db_changes_obj) },
    { MP_ROM_QSTR(MP_QSTR_total_changes), MP_ROM_PTR(&db_total_changes_obj) },
    { MP_ROM_QSTR(MP_QSTR_last_insert_rowid), MP_ROM_PTR(&db_last_insert_rowid_obj) },
    { MP_ROM_QSTR(MP_QSTR_autocommit), MP_ROM_PTR(&db_autocommit_obj) },
};
static MP_DEFINE_CONST_DICT(db_locals, db_locals_table);

static MP_DEFINE_CONST_OBJ_TYPE(db_type, MP_QSTR_Db, MP_TYPE_FLAG_NONE, locals_dict, &db_locals);

// ---------------------------------------------------------------------------
// _sqlite3.Stmt: a prepared statement.

static sqlite3_stmt *stmt_get(mp_obj_t self_in) {
    stmt_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (self->stmt == NULL || self->db->db == NULL) {
        mp_raise_msg(&sqlite_ProgrammingError, MP_ERROR_TEXT("Cannot operate on a closed database."));
    }
    return self->stmt;
}

static void bind_one(sqlite3_stmt *stmt, int i, mp_obj_t v) {
    int rc;
    mp_buffer_info_t buf;
    if (v == mp_const_none) {
        rc = sqlite3_bind_null(stmt, i);
    } else if (mp_obj_is_bool(v)) {
        rc = sqlite3_bind_int(stmt, i, v == mp_const_true);
    } else if (mp_obj_is_int(v)) {
        rc = sqlite3_bind_int64(stmt, i, mp_obj_get_ll(v));
    } else if (mp_obj_is_float(v)) {
        rc = sqlite3_bind_double(stmt, i, mp_obj_get_float(v));
    } else if (mp_obj_is_str(v)) {
        size_t len;
        const char *s = mp_obj_str_get_data(v, &len);
        rc = sqlite3_bind_text(stmt, i, s, (int)len, SQLITE_TRANSIENT);
    } else if (mp_get_buffer(v, &buf, MP_BUFFER_READ)) {
        rc = sqlite3_bind_blob(stmt, i, buf.buf, (int)buf.len, SQLITE_TRANSIENT);
    } else {
        mp_raise_msg_varg(&sqlite_ProgrammingError,
            MP_ERROR_TEXT("Error binding parameter %d: type '%s' is not supported"),
            i, mp_obj_get_type_str(v));
    }
    if (rc != SQLITE_OK) {
        raise_rc(sqlite3_db_handle(stmt), rc);
    }
}

// Stmt.bind(params): a sequence for ?, or a dict for :name.
static mp_obj_t stmt_bind(mp_obj_t self_in, mp_obj_t params) {
    sqlite3_stmt *stmt = stmt_get(self_in);
    sqlite3_reset(stmt);
    sqlite3_clear_bindings(stmt);
    int n = sqlite3_bind_parameter_count(stmt);
    if (mp_obj_is_type(params, &mp_type_dict)) {
        mp_map_t *map = mp_obj_dict_get_map(params);
        for (int i = 1; i <= n; i++) {
            const char *name = sqlite3_bind_parameter_name(stmt, i);
            if (name == NULL) {
                mp_raise_msg(&sqlite_ProgrammingError, MP_ERROR_TEXT("Binding by name needs named parameters"));
            }
            mp_obj_t key = mp_obj_new_str(name + 1, strlen(name + 1));
            mp_map_elem_t *e = mp_map_lookup(map, key, MP_MAP_LOOKUP);
            if (e == NULL) {
                mp_raise_msg_varg(&sqlite_ProgrammingError,
                    MP_ERROR_TEXT("You did not supply a value for binding parameter %s."), name);
            }
            bind_one(stmt, i, e->value);
        }
    } else {
        size_t len;
        mp_obj_t *items;
        mp_obj_get_array(params, &len, &items);
        if ((int)len != n) {
            mp_raise_msg_varg(&sqlite_ProgrammingError,
                MP_ERROR_TEXT("Incorrect number of bindings supplied. The current statement uses %d, and there are %d supplied."),
                n, (int)len);
        }
        for (int i = 0; i < n; i++) {
            bind_one(stmt, i + 1, items[i]);
        }
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(stmt_bind_obj, stmt_bind);

static mp_obj_t column_value(sqlite3_stmt *stmt, int i) {
    switch (sqlite3_column_type(stmt, i)) {
        case SQLITE_INTEGER:
            return mp_obj_new_int_from_ll(sqlite3_column_int64(stmt, i));
        case SQLITE_FLOAT:
            return mp_obj_new_float(sqlite3_column_double(stmt, i));
        case SQLITE_TEXT: {
            const char *s = (const char *)sqlite3_column_text(stmt, i);
            return mp_obj_new_str(s, sqlite3_column_bytes(stmt, i));
        }
        case SQLITE_BLOB: {
            const void *b = sqlite3_column_blob(stmt, i);
            return mp_obj_new_bytes(b, sqlite3_column_bytes(stmt, i));
        }
        default:
            return mp_const_none;
    }
}

// Stmt.step() -> the next row as a tuple, or None when done.
static mp_obj_t stmt_step(mp_obj_t self_in) {
    sqlite3_stmt *stmt = stmt_get(self_in);
    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        int n = sqlite3_column_count(stmt);
        mp_obj_tuple_t *row = MP_OBJ_TO_PTR(mp_obj_new_tuple(n, NULL));
        for (int i = 0; i < n; i++) {
            row->items[i] = column_value(stmt, i);
        }
        return MP_OBJ_FROM_PTR(row);
    }
    if (rc == SQLITE_DONE) {
        return mp_const_none;
    }
    sqlite3 *db = sqlite3_db_handle(stmt);
    rc = sqlite3_reset(stmt);
    raise_rc(db, rc);
}
static MP_DEFINE_CONST_FUN_OBJ_1(stmt_step_obj, stmt_step);

// Stmt.columns() -> column names, () for a statement without results.
static mp_obj_t stmt_columns(mp_obj_t self_in) {
    sqlite3_stmt *stmt = stmt_get(self_in);
    int n = sqlite3_column_count(stmt);
    mp_obj_tuple_t *t = MP_OBJ_TO_PTR(mp_obj_new_tuple(n, NULL));
    for (int i = 0; i < n; i++) {
        const char *name = sqlite3_column_name(stmt, i);
        t->items[i] = mp_obj_new_str(name, strlen(name));
    }
    return MP_OBJ_FROM_PTR(t);
}
static MP_DEFINE_CONST_FUN_OBJ_1(stmt_columns_obj, stmt_columns);

static mp_obj_t stmt_reset(mp_obj_t self_in) {
    sqlite3_reset(stmt_get(self_in));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(stmt_reset_obj, stmt_reset);

static mp_obj_t stmt_readonly(mp_obj_t self_in) {
    return mp_obj_new_bool(sqlite3_stmt_readonly(stmt_get(self_in)));
}
static MP_DEFINE_CONST_FUN_OBJ_1(stmt_readonly_obj, stmt_readonly);

static mp_obj_t stmt_finalize(mp_obj_t self_in) {
    stmt_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (self->stmt != NULL) {
        // Safe after Db.close(): sqlite3_close_v2 keeps the connection
        // until its last statement is finalised.
        sqlite3_finalize(self->stmt);
        self->stmt = NULL;
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(stmt_finalize_obj, stmt_finalize);

static const mp_rom_map_elem_t stmt_locals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___del__), MP_ROM_PTR(&stmt_finalize_obj) },
    { MP_ROM_QSTR(MP_QSTR_finalize), MP_ROM_PTR(&stmt_finalize_obj) },
    { MP_ROM_QSTR(MP_QSTR_bind), MP_ROM_PTR(&stmt_bind_obj) },
    { MP_ROM_QSTR(MP_QSTR_step), MP_ROM_PTR(&stmt_step_obj) },
    { MP_ROM_QSTR(MP_QSTR_columns), MP_ROM_PTR(&stmt_columns_obj) },
    { MP_ROM_QSTR(MP_QSTR_reset), MP_ROM_PTR(&stmt_reset_obj) },
    { MP_ROM_QSTR(MP_QSTR_readonly), MP_ROM_PTR(&stmt_readonly_obj) },
};
static MP_DEFINE_CONST_DICT(stmt_locals, stmt_locals_table);

static MP_DEFINE_CONST_OBJ_TYPE(stmt_type, MP_QSTR_Stmt, MP_TYPE_FLAG_NONE, locals_dict, &stmt_locals);

// ---------------------------------------------------------------------------
// The module.

static MP_DEFINE_STR_OBJ(version_obj, SQLITE_VERSION);

static const mp_rom_map_elem_t mod_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR__sqlite3) },
    { MP_ROM_QSTR(MP_QSTR_open), MP_ROM_PTR(&mod_open_obj) },
    { MP_ROM_QSTR(MP_QSTR_sqlite_version), MP_ROM_PTR(&version_obj) },
    { MP_ROM_QSTR(MP_QSTR_Error), MP_ROM_PTR(&sqlite_Error) },
    { MP_ROM_QSTR(MP_QSTR_Warning), MP_ROM_PTR(&sqlite_Warning) },
    { MP_ROM_QSTR(MP_QSTR_InterfaceError), MP_ROM_PTR(&sqlite_InterfaceError) },
    { MP_ROM_QSTR(MP_QSTR_DatabaseError), MP_ROM_PTR(&sqlite_DatabaseError) },
    { MP_ROM_QSTR(MP_QSTR_DataError), MP_ROM_PTR(&sqlite_DataError) },
    { MP_ROM_QSTR(MP_QSTR_OperationalError), MP_ROM_PTR(&sqlite_OperationalError) },
    { MP_ROM_QSTR(MP_QSTR_IntegrityError), MP_ROM_PTR(&sqlite_IntegrityError) },
    { MP_ROM_QSTR(MP_QSTR_InternalError), MP_ROM_PTR(&sqlite_InternalError) },
    { MP_ROM_QSTR(MP_QSTR_ProgrammingError), MP_ROM_PTR(&sqlite_ProgrammingError) },
    { MP_ROM_QSTR(MP_QSTR_NotSupportedError), MP_ROM_PTR(&sqlite_NotSupportedError) },
};
static MP_DEFINE_CONST_DICT(mod_globals, mod_globals_table);

const mp_obj_module_t mp_module_sqlite3_c = {
    .base = { &mp_type_module },
    .globals = (mp_obj_dict_t *)&mod_globals,
};

MP_REGISTER_MODULE(MP_QSTR__sqlite3, mp_module_sqlite3_c);

#endif // MICROPY_HW_TAB5_TERM
