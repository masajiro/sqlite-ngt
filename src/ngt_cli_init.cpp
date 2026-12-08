/* Static-registration shim for the standalone CLI build (make cli).
**
** The CLI is a standard sqlite3 shell with this extension linked in.
** The amalgamation half of the CLI is compiled with
** -DSQLITE_EXTRA_INIT=sqlite3_ngt_static_init, so sqlite3_initialize()
** calls the function below exactly once, before any connection is
** opened: it registers the extension entry point through
** sqlite3_auto_extension(), and every connection the shell opens then
** gets the ngt virtual table and the scalar functions with no .load at
** all -- on any SQLite, including hosts that cannot load extensions.
**
** Only the CLI compiles the extension TUs with -DSQLITE_CORE, which
** turns the SQLITE_EXTENSION_INIT* macros into no-ops and binds the
** sqlite3_* calls directly (sqlite3ext.h switches itself off under
** SQLITE_CORE).  The loadable ngt.so keeps its normal dlopen entry path
** and does not contain this TU: it is filtered out of the ngt.so
** sources in the Makefile, because including sqlite3.h directly (as
** this shim does) would reintroduce the undefined sqlite3_* symbols the
** loadable build must not carry.  See docs/decisions.md (#32).
*/
#include "sqlite3.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Defined in src/sqlite3_ngt.cpp (its only declaration lives there). */
int sqlite3_ngt_init(sqlite3 *db, char **pzErrMsg, const sqlite3_api_routines *pApi);

/* The amalgamation declares and calls this as
**   int SQLITE_EXTRA_INIT(const char*);  rc = SQLITE_EXTRA_INIT(0);
** at the end of sqlite3Initialize(): a non-SQLITE_OK return aborts
** initialization. */
int sqlite3_ngt_static_init(const char *zArg) {
  (void)zArg;
  return sqlite3_auto_extension((void (*)(void))sqlite3_ngt_init);
}

#ifdef __cplusplus
}
#endif
