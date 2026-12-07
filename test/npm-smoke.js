'use strict';

/* Smoke test for the npm package.  Run from a directory where the package
 * (and optionally better-sqlite3) is installed:
 *
 *   node test/npm-smoke.js better-sqlite3
 *   node test/npm-smoke.js node:sqlite
 *
 * createRequire is anchored at the current working directory so the test
 * file can live in the repository while the dependencies live in a
 * scratch install directory. */

const { createRequire } = require('module');

const driver = process.argv[2] || 'better-sqlite3';
const req = createRequire(process.cwd() + '/package.json');

let db;
if (driver === 'node:sqlite') {
  const { DatabaseSync } = require('node:sqlite');
  // Extension loading can only be allowed at creation time.
  db = new DatabaseSync(':memory:', { allowExtension: true });
} else {
  const Database = req('better-sqlite3');
  db = new Database(':memory:');
}

const pkg = req('sqlite-ngt/package.json');
const sqliteNgT = req('sqlite-ngt');
sqliteNgT.load(db);

const v = sqliteNgT.version(db);
console.log(driver, '| pkg', pkg.version, '| ext:', v);
if (!v.includes(pkg.version)) throw new Error(`version mismatch: ${v} vs ${pkg.version}`);

db.exec('CREATE VIRTUAL TABLE items USING ngt(dim=2, optimize=1)');
const ins = db.prepare('INSERT INTO items(rowid, vec) VALUES (?, ?)');
for (let i = 1; i <= 10; i++) ins.run(i, `[${i}, ${i + 1}]`);

// JSON-text binding
const q1 = db.prepare("SELECT rowid FROM items(?, '{K: 1, epsilon: 0.3}')").get('[5, 6]');
if (q1.rowid !== 5) throw new Error(`text search wrong: ${JSON.stringify(q1)}`);

// float32 blob binding
const blob = Buffer.from(new Float32Array([5.0, 6.0]).buffer);
const q2 = db.prepare("SELECT rowid FROM items(?, '{K: 1, epsilon: 0.3}')").get(blob);
if (q2.rowid !== 5) throw new Error(`blob search wrong: ${JSON.stringify(q2)}`);

// scalar functions
const d = db.prepare("SELECT ngt_distance('[3,4]','[0,0]') AS d").get().d;
if (d !== 5) throw new Error(`ngt_distance wrong: ${d}`);
const n = db.prepare("SELECT ngt_normalize('[3,4]') AS n").get().n;
if (n !== '[0.6,0.8]') throw new Error(`ngt_normalize wrong: ${n}`);
const t = db.prepare('SELECT ngt_to_text(ngt_to_blob(?)) AS t').get('[0.1,0.2]').t;
if (t !== '[0.1,0.2]') throw new Error(`blob round trip wrong: ${t}`);

console.log(driver, 'npm smoke test OK');
