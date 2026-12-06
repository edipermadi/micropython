# sqlite3 for MicroPython: the commonly used part of CPython's sqlite3 module
# (DB-API 2.0), on SQLite built into the firmware (the _sqlite3 module).
#
# connect(), Connection (execute, executemany, executescript, commit,
# rollback, close, as a context manager), Cursor (execute, executemany,
# fetchone, fetchmany, fetchall, iteration, description, rowcount,
# lastrowid) and Row. Transactions work as in CPython's default (legacy)
# mode: INSERT, UPDATE, DELETE and REPLACE open one, commit() ends it.
#
# Not supported: user-defined functions and aggregates, adapters and
# converters (detect_types), backup(), iterdump(), blobopen().

import _sqlite3
from _sqlite3 import (
    Error,
    Warning,
    InterfaceError,
    DatabaseError,
    DataError,
    OperationalError,
    IntegrityError,
    InternalError,
    ProgrammingError,
    NotSupportedError,
)

apilevel = "2.0"
threadsafety = 0
paramstyle = "qmark"
sqlite_version = _sqlite3.sqlite_version
sqlite_version_info = tuple(int(x) for x in sqlite_version.split("."))
version = "2.6.0"
version_info = (2, 6, 0)
PARSE_DECLTYPES = 1
PARSE_COLNAMES = 2

_DML = ("INSERT", "UPDATE", "DELETE", "REPLACE")


def _first_word(sql):
    # The statement's first keyword, skipping blanks and comments.
    i, n = 0, len(sql)
    while i < n:
        c = sql[i]
        if c in " \t\r\n":
            i += 1
        elif sql.startswith("--", i):
            j = sql.find("\n", i)
            i = n if j < 0 else j + 1
        elif sql.startswith("/*", i):
            j = sql.find("*/", i + 2)
            i = n if j < 0 else j + 2
        else:
            break
    j = i
    while j < n and sql[j].isalpha():
        j += 1
    return sql[i:j].upper()


class Row:
    """A row whose columns can also be read by name (row["name"])."""

    def __init__(self, cursor, values):
        self._names = [d[0] for d in cursor.description]
        self._values = values

    def keys(self):
        return list(self._names)

    def __getitem__(self, key):
        if isinstance(key, str):
            k = key.lower()
            for i, name in enumerate(self._names):
                if name.lower() == k:
                    return self._values[i]
            raise IndexError("No item with that key")
        return self._values[key]

    def __len__(self):
        return len(self._values)

    def __iter__(self):
        return iter(self._values)

    def __eq__(self, other):
        return isinstance(other, Row) and self._names == other._names and self._values == other._values

    def __repr__(self):
        return "<sqlite3.Row %r>" % (self._values,)


class Cursor:
    def __init__(self, connection):
        self.connection = connection
        self.arraysize = 1
        self.description = None
        self.rowcount = -1
        self.lastrowid = None
        self.row_factory = connection.row_factory
        self._stmt = None
        self._next = None
        self._closed = False

    def _check(self):
        if self._closed:
            raise ProgrammingError("Cannot operate on a closed cursor.")
        self.connection._check()

    def _finish(self):
        if self._stmt is not None:
            self._stmt.finalize()
            self._stmt = None
        self._next = None

    def _prepare(self, sql):
        if not isinstance(sql, str):
            raise TypeError("SQL must be a str")
        stmt, rest = self.connection._db.prepare(sql)
        if _first_word(rest):
            if stmt is not None:
                stmt.finalize()
            raise ProgrammingError("You can only execute one statement at a time.")
        return stmt

    def execute(self, sql, parameters=()):
        self._check()
        self._finish()
        self.description = None
        self.rowcount = -1
        stmt = self._prepare(sql)
        if stmt is None:
            return self
        conn = self.connection
        word = _first_word(sql)
        conn._begin(word)
        try:
            stmt.bind(parameters)
            row = stmt.step()
        except BaseException:
            stmt.finalize()
            raise
        cols = stmt.columns()
        if cols:
            self.description = tuple((c, None, None, None, None, None, None) for c in cols)
        if word in _DML:
            self.rowcount = conn._db.changes()
        if row is None:
            stmt.finalize()
        else:
            self._stmt, self._next = stmt, row
        self.lastrowid = conn._db.last_insert_rowid()
        return self

    def executemany(self, sql, seq_of_parameters):
        self._check()
        self._finish()
        self.description = None
        self.rowcount = -1
        stmt = self._prepare(sql)
        if stmt is None:
            return self
        conn = self.connection
        word = _first_word(sql)
        conn._begin(word)
        total = 0
        try:
            if stmt.columns():
                raise ProgrammingError("executemany() can only execute DML statements.")
            for params in seq_of_parameters:
                stmt.bind(params)
                stmt.step()
                total += conn._db.changes()
        finally:
            stmt.finalize()
        if word in _DML:
            self.rowcount = total
        self.lastrowid = conn._db.last_insert_rowid()
        return self

    def executescript(self, sql_script):
        self._check()
        self._finish()
        conn = self.connection
        if not conn._db.autocommit():
            conn._db.exec("COMMIT")
        conn._db.exec(sql_script)
        return self

    def fetchone(self):
        self._check()
        row = self._next
        if row is None:
            return None
        self._next = self._stmt.step()
        if self._next is None:
            self._finish()
        if self.row_factory is not None:
            return self.row_factory(self, row)
        return row

    def fetchmany(self, size=None):
        n = self.arraysize if size is None else size
        rows = []
        while len(rows) < n:
            row = self.fetchone()
            if row is None:
                break
            rows.append(row)
        return rows

    def fetchall(self):
        rows = []
        while True:
            row = self.fetchone()
            if row is None:
                return rows
            rows.append(row)

    def __iter__(self):
        return self

    def __next__(self):
        row = self.fetchone()
        if row is None:
            raise StopIteration
        return row

    def close(self):
        self._finish()
        self._closed = True

    def setinputsizes(self, sizes):
        pass

    def setoutputsize(self, size, column=None):
        pass


class Connection:
    Error = Error
    Warning = Warning
    InterfaceError = InterfaceError
    DatabaseError = DatabaseError
    DataError = DataError
    OperationalError = OperationalError
    IntegrityError = IntegrityError
    InternalError = InternalError
    ProgrammingError = ProgrammingError
    NotSupportedError = NotSupportedError

    def __init__(self, database, isolation_level=""):
        if not isinstance(database, str):
            database = str(database)
        self._db = _sqlite3.open(database)
        self.isolation_level = isolation_level
        self.row_factory = None

    def _check(self):
        if self._db is None:
            raise ProgrammingError("Cannot operate on a closed database.")

    def _begin(self, word):
        # Legacy transaction control, as CPython's default.
        if self.isolation_level is not None and word in _DML and self._db.autocommit():
            self._db.exec("BEGIN " + self.isolation_level)

    @property
    def in_transaction(self):
        self._check()
        return not self._db.autocommit()

    @property
    def total_changes(self):
        self._check()
        return self._db.total_changes()

    def cursor(self, factory=Cursor):
        self._check()
        return factory(self)

    def execute(self, sql, parameters=()):
        return self.cursor().execute(sql, parameters)

    def executemany(self, sql, seq_of_parameters):
        return self.cursor().executemany(sql, seq_of_parameters)

    def executescript(self, sql_script):
        return self.cursor().executescript(sql_script)

    def commit(self):
        self._check()
        if not self._db.autocommit():
            self._db.exec("COMMIT")

    def rollback(self):
        self._check()
        if not self._db.autocommit():
            self._db.exec("ROLLBACK")

    def close(self):
        if self._db is not None:
            self._db.close()
            self._db = None

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc, tb):
        # As in CPython: commit or roll back, but don't close.
        if self._db is not None:
            if exc_type is None:
                self.commit()
            else:
                self.rollback()
        return False


def connect(database, timeout=5.0, detect_types=0, isolation_level="", check_same_thread=True, factory=Connection, cached_statements=128, uri=False):
    """Open the database file (on the microSD card), or ":memory:"."""
    return factory(database, isolation_level)


def complete_statement(statement):
    # Whether it ends with a ';' outside quotes and comments.
    q = None
    i, n = 0, len(statement)
    last = ""
    while i < n:
        c = statement[i]
        if q:
            if c == q:
                q = None
        elif c in "'\"`[":
            q = "]" if c == "[" else c
        elif statement.startswith("--", i):
            j = statement.find("\n", i)
            i = n if j < 0 else j
        elif statement.startswith("/*", i):
            j = statement.find("*/", i + 2)
            if j < 0:
                return False
            i = j + 1
        elif c not in " \t\r\n":
            last = c
        i += 1
    return q is None and last == ";"
