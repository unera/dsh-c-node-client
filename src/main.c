#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <uv.h>

#include "app.h"
#include "http.h"
#include "rpc.h"

static void on_signal(uv_signal_t *handle, int signum) {
  (void)signum;
  uv_stop(handle->loop);
}

static void usage(FILE *out) {
  fprintf(out,
          "c-dshnc %s — the dsh-nodes client, in C\n"
          "\n"
          "usage:\n"
          "  c-dshnc --listen unix:/path/to/control.sock\n"
          "  c-dshnc --listen tcp:127.0.0.1:0\n"
          "  c-dshnc --version\n"
          "  c-dshnc --test-api   also enable the test.* methods (or CDSHNC_TEST_API=1)\n"
          "\n"
          "The local control API speaks HTTP on the address given by --listen:\n"
          "  GET  /api/status   the process and protocol state\n"
          "  POST /rpc          {\"id\":1,\"method\":\"status.get\",\"params\":{}}\n",
          CDSHNC_VERSION);
}

int main(int argc, char **argv) {
  char listen_spec[512] = "";
  int test_api = 0;
  const char *env_test = getenv("CDSHNC_TEST_API");
  if (env_test && (strcmp(env_test, "1") == 0 || strcmp(env_test, "true") == 0)) test_api = 1;

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
      usage(stdout);
      return 0;
    }
    if (strcmp(argv[i], "--version") == 0) {
      printf("%s\n", CDSHNC_VERSION);
      return 0;
    }
    if (strcmp(argv[i], "--listen") == 0 && i + 1 < argc) {
      snprintf(listen_spec, sizeof(listen_spec), "%s", argv[++i]);
      continue;
    }
    if (strcmp(argv[i], "--test-api") == 0) {
      test_api = 1;
      continue;
    }
    fprintf(stderr, "c-dshnc: unknown argument %s\n", argv[i]);
    usage(stderr);
    return 2;
  }

  if (!listen_spec[0]) {
#ifdef _WIN32
    snprintf(listen_spec, sizeof(listen_spec), "tcp:127.0.0.1:0");
#else
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (runtime && runtime[0]) {
      snprintf(listen_spec, sizeof(listen_spec), "unix:%s/c-dshnc.sock", runtime);
    } else {
      snprintf(listen_spec, sizeof(listen_spec), "unix:/tmp/c-dshnc.sock");
    }
#endif
  }

  app_t app;
  memset(&app, 0, sizeof(app));
  app.started = time(NULL);
  snprintf(app.listen_spec, sizeof(app.listen_spec), "%s", listen_spec);
  app.client_epoch = 0;
  app.max_commandno = 0;
  app.test_api = test_api;

  rpc_register_builtins();
  rpc_register_test_methods();

  uv_loop_t loop;
  if (uv_loop_init(&loop) != 0) {
    fprintf(stderr, "c-dshnc: cannot create the event loop\n");
    return 1;
  }

  http_handler_t handler;
  memset(&handler, 0, sizeof(handler));
  handler.route = rpc_route;

  http_server_t *srv = NULL;
  char err[256] = "";
  if (http_server_start(&loop, listen_spec, &app, &handler, &srv, err, sizeof(err)) != 0) {
    fprintf(stderr, "c-dshnc: %s\n", err);
    uv_loop_close(&loop);
    return 1;
  }
  snprintf(app.listen_address, sizeof(app.listen_address), "%s", http_server_address(srv));

  uv_signal_t sigint, sigterm;
  uv_signal_init(&loop, &sigint);
  uv_signal_start(&sigint, on_signal, SIGINT);
  uv_signal_init(&loop, &sigterm);
  uv_signal_start(&sigterm, on_signal, SIGTERM);

  printf("listening %s\n", app.listen_address);
  fflush(stdout);

  uv_run(&loop, UV_RUN_DEFAULT);

  http_server_close(srv);
  uv_signal_stop(&sigint);
  uv_signal_stop(&sigterm);
  uv_close((uv_handle_t *)&sigint, NULL);
  uv_close((uv_handle_t *)&sigterm, NULL);
  uv_run(&loop, UV_RUN_DEFAULT);
  uv_loop_close(&loop);
  free(srv);
  return 0;
}
