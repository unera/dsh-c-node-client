/**
 * The control surface: an HTTP route that calls internal methods by name.
 *
 * The same method table serves the local GUI and the integration tests: a method
 * is a function `int fn(app, params, out, error)` registered under a name, and
 * `POST /rpc` runs one by name. Test-only methods are registered under the
 * `test.` prefix and exist only when the binary is built with
 * `-DCDSHNC_TEST_API`.
 */
#ifndef CDSHNC_RPC_H
#define CDSHNC_RPC_H

#include "app.h"
#include "http.h"

typedef int (*rpc_fn_t)(app_t *app, const jval_t *params, arena_t *arena, jbuf_t *out, char *err, size_t errsz);

void rpc_register(const char *name, const char *description, rpc_fn_t fn);
/** Register the built-in methods (status, ping, rpc.list, ...). Call once. */
void rpc_register_builtins(void);
/** Register the test-only methods (test.*); they answer only when app->test_api is on. */
void rpc_register_test_methods(void);

/** The HTTP route: `/api/status` and `/rpc`. */
/** Fill `out` (bound to `arena`) with the answer; returns the HTTP status. */
int rpc_route(app_t *app, const char *method, const char *target,
              const char *body, size_t body_len, arena_t *arena,
              jbuf_t *out, const char **content_type);

#endif
