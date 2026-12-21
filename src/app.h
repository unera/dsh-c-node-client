/**
 * Process-wide state shared by the control server and the protocol loop.
 *
 * The local HTTP API (unix socket on Unix, loopback TCP on Windows) is the only
 * place the outside world talks to the client: the GUI reads it, the tests drive
 * it. Everything a test may need to see lives here, not in globals of a C file.
 */
#ifndef CDSHNC_APP_H
#define CDSHNC_APP_H

#include <time.h>

#include "json.h"
#include "config.h"

#ifndef CDSHNC_VERSION
#define CDSHNC_VERSION "0.1.25"
#endif

typedef struct app {
  config_t cfg;
  time_t started;
  /* the address the control API listens on, as it was asked for */
  char listen_spec[512];
  /* the address it actually got: for `tcp:127.0.0.1:0` the port is here */
  char listen_address[512];
  /* test-only methods (test.*) are always compiled in, enabled at runtime */
  int test_api;

  /* protocol state, filled by the remote loop */
  long node_id;
  int announced;
  int epoch_known;
  long epoch;
  long client_epoch;
  long max_commandno;
  int ws_connected;
  int commands_running;
  int commands_slots;
  /* set by main: drain and re-exec (SIGHUP and the control API "restart") */
  int (*request_restart)(struct app *app);
  /* the protocol object (opaque here), for the control API methods that need
     the transport: events and naming */
  void *proto;
} app_t;

#endif
