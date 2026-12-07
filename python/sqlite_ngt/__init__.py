"""sqlite-ngt: NGT vector search for SQLite as a loadable extension.

Load the bundled extension into an open SQLite connection, then use plain
SQL against ``ngt`` virtual tables:

    import apsw, sqlite_ngt          # or stdlib sqlite3 where supported

    conn = apsw.Connection("app.db")
    sqlite_ngt.load(conn)

    cur = conn.cursor()
    cur.execute("CREATE VIRTUAL TABLE items USING ngt(dim=100, optimize=1)")
    cur.execute("INSERT INTO items(rowid, vec) VALUES (?, ?)", (1, vec))
    rows = cur.execute(
        "SELECT rowid FROM items(?, '{K: 10, epsilon: 0.3}')", (vec,)
    ).fetchall()

``load()`` works with any connection object exposing the sqlite3 extension
API (``enable_load_extension`` / ``load_extension``) or the apsw spelling
(``enableloadextension`` / ``loadextension``).  Python builds without
extension-loading support raise a RuntimeError pointing at apsw.
"""

import os

# Keep in sync with SQLITE_NGT_VERSION in src/sqlite3_ngt.cpp (bump both in the
# same commit).  The loaded binary reports the same string through
# ngt_version(), also exposed here via version().
__version__ = "0.0.0"


def _library_path():
    here = os.path.dirname(os.path.abspath(__file__))
    # The file name is part of the ABI: with no explicit entry point, SQLite
    # derives sqlite3_ngt_init from the base name ("ngt"), so this must stay
    # "ngt.so".
    return os.path.join(here, "ngt.so")


def load(conn):
    """Load the bundled NGT extension into *conn* and return it.

    Extension loading is switched back off afterwards (only this load is
    permitted), mirroring the recommended sqlite3 usage.
    """
    path = _library_path()
    if not os.path.exists(path):
        raise RuntimeError(
            "sqlite-ngt %s: extension binary missing at %s.  Wheels ship one "
            "binary per platform (see the wheel tag); building from source, "
            "run `make wheel` in the repository first." % (__version__, path)
        )

    enable = getattr(conn, "enableloadextension", None)  # apsw
    if enable is not None:
        enable(True)
        try:
            conn.loadextension(path)
        finally:
            enable(False)
        return conn

    enable = getattr(conn, "enable_load_extension", None)  # sqlite3 / pysqlite3
    if enable is None:
        raise RuntimeError(
            "sqlite-ngt: this Python's sqlite3 module cannot load extensions "
            "(built without --enable-loadable-sqlite-extension; common for "
            "self-built interpreters).  pip install apsw and use an "
            "apsw.Connection instead:  import apsw, sqlite_ngt; "
            "conn = apsw.Connection(path); sqlite_ngt.load(conn)"
        )
    enable(True)
    try:
        conn.load_extension(path)
    finally:
        enable(False)
    return conn


def version(conn):
    """The loaded extension's version string (ngt_version())."""
    try:
        return conn.execute("SELECT ngt_version()").fetchone()[0]
    except AttributeError:  # apsw.Connection without the execute() shortcut
        return conn.cursor().execute("SELECT ngt_version()").fetchone()[0]
