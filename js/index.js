'use strict';

/* sqlite-ngt: NGT vector search for SQLite as a loadable
 * extension.  Load the bundled extension into an open SQLite database
 * handle, then use plain SQL against `ngt` virtual tables:
 *
 *   const { load, version } = require('sqlite-ngt');
 *   const Database = require('better-sqlite3');
 *   const db = load(new Database('app.db'));
 *
 *   db.exec('CREATE VIRTUAL TABLE items USING ngt(dim=100, optimize=1)');
 *   db.prepare('INSERT INTO items(rowid, vec) VALUES (?, ?)').run(1, vec);
 *   const rows = db.prepare(
 *     "SELECT rowid FROM items(?, '{K: 10, epsilon: 0.3}')"
 *   ).all(vec);
 *
 * Works with any driver that exposes the SQLite extension API.  Tested
 * with better-sqlite3 and the built-in node:sqlite (both synchronous
 * .prepare()/.get()/.all()/.run()).
 */

const fs = require('fs');
const path = require('path');

// Keep in sync with SQLITE_NGT_VERSION in src/sqlite3_ngt.cpp (bump both in the
// same commit).  The loaded binary reports the same string through
// ngt_version(), also exposed here via version().
const VERSION = '0.0.0';

/* Path of the bundled extension binary for the running platform, or null
 * on unsupported platforms.  The file name is part of the ABI: with no
 * explicit entry point, SQLite derives sqlite3_ngt_init from the base
 * name ("ngt"), so this must stay "ngt.so" / "ngt.dylib". */
function binaryPath() {
  const file = process.platform === 'darwin' ? 'ngt.dylib' : 'ngt.so';
  const dir =
    process.platform === 'linux' ? `linux-${process.arch}` :
    process.platform === 'darwin' ? `darwin-${process.arch}` : null;
  return dir ? path.join(__dirname, 'bin', dir, file) : null;
}

function missingBinaryError() {
  let available = '';
  try {
    available = fs.readdirSync(path.join(__dirname, 'bin')).join(', ');
  } catch (_e) {
    /* bin/ not staged (source checkout without js/build_npm.sh) */
  }
  if (process.platform === 'win32') {
    return new Error(
      `sqlite-ngt ${VERSION}: Windows is not supported (the extension uses ` +
      'POSIX APIs).  Use Linux or macOS.'
    );
  }
  return new Error(
    `sqlite-ngt ${VERSION}: no extension binary for ` +
    `${process.platform}-${process.arch}` +
    (available ? ` (bundled: ${available})` : '') +
    '.  This package build may be incomplete, or you are on an ' +
    'unsupported platform.  Use the matching release package or build ' +
    'from source with js/build_npm.sh.'
  );
}

/* Load the bundled NGT extension into *db* and return it.
 *
 * Extension loading is switched back off afterwards (only this load is
 * permitted), mirroring the recommended sqlite3 usage.
 *
 * node:sqlite (since v22.13) only allows extensions on connections created
 * with `new DatabaseSync(path, { allowExtension: true })`; a clearer error
 * is raised when that option is missing. */
function load(db) {
  const p = binaryPath();
  if (!p || !fs.existsSync(p)) throw missingBinaryError();

  if (typeof db.enableLoadExtension === 'function') {  // node:sqlite
    try {
      db.enableLoadExtension(true);
    } catch (e) {
      throw new Error(
        'sqlite-ngt: extension loading is disabled for this connection ' +
        '(node:sqlite requires it to be allowed at creation time: ' +
        'new DatabaseSync(path, { allowExtension: true })): ' + e.message
      );
    }
  }
  if (typeof db.loadExtension !== 'function') {
    throw new TypeError(
      'sqlite-ngt: this database handle cannot load extensions.  Use ' +
      'better-sqlite3 or node:sqlite (Node >= 22.5):  ' +
      "require('sqlite-ngt').load(new (require('better-sqlite3'))(path))"
    );
  }
  try {
    db.loadExtension(p);
  } catch (e) {
    if (/extension loading/i.test(e.message)) {
      throw new Error(
        'sqlite-ngt: extension loading is disabled for this connection.  ' +
        'With node:sqlite, create it as new DatabaseSync(path, ' +
        '{ allowExtension: true }): ' + e.message
      );
    }
    throw e;
  } finally {
    if (typeof db.enableLoadExtension === 'function') {
      db.enableLoadExtension(false);
    }
  }
  return db;
}

/* The loaded extension's version string (ngt_version()). */
function version(db) {
  return db.prepare('SELECT ngt_version() AS v').get().v;
}

module.exports = { load, version, VERSION, binaryPath };
