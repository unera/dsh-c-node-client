#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef _WIN32
#include <unistd.h>
#endif

#include <uv.h>

#include "app.h"
#include "http.h"
#include "rpc.h"
#include "config.h"
#include "log.h"
#include "proto.h"
#include "connect.h"
#include "backing.h"
#include "optparse.h"
#include "mem.h"
#include "port.h"

static uv_loop_t *g_loop;
static proto_t *g_proto;
static app_t *g_app;
static char **g_argv;
static int g_draining = 0;

static void control_file_path(const config_t *cfg, char *out, size_t sz) {
#ifdef _WIN32
  snprintf(out, sz, "%s\\c-dshnc.control", cfg->home);
#else
  snprintf(out, sz, "%s/c-dshnc.control", cfg->home);
#endif
}

/* The GUI finds the daemon through this file, especially when the listener is
   tcp:127.0.0.1:0 (Windows default: the actual port is chosen by the OS). */
static void write_control_file(const app_t *app) {
  char path[1200];
  control_file_path(&app->cfg, path, sizeof(path));
  port_mkdirs(app->cfg.home);
  FILE *fp = fopen(path, "wb");
  if (!fp) return;
  fprintf(fp, "%s\n", app->listen_address);
  fclose(fp);
}

static void after_drain_exit(void *ud) {
  (void)ud;
  uv_stop(g_loop);
}

#ifndef _WIN32
static void after_drain_exec(void *ud) {
  (void)ud;
  log_info("restart: draining done, executing %s again", g_argv[0]);
  execvp(g_argv[0], g_argv);
  log_error("restart: exec %s failed: %s", g_argv[0], strerror(errno));
  uv_stop(g_loop);
}
#else
static uv_process_t g_child;
static void after_drain_exec(void *ud) {
  (void)ud;
  log_info("restart: draining done, spawning %s again", g_argv[0]);
  uv_process_options_t opts;
  memset(&opts, 0, sizeof(opts));
  opts.file = g_argv[0];
  opts.args = g_argv;
  opts.flags = UV_PROCESS_DETACHED;
  int r = uv_spawn(g_loop, &g_child, &opts);
  if (r != 0) log_error("restart: cannot spawn %s: %s", g_argv[0], uv_strerror(r));
  uv_stop(g_loop);
}
#endif

static uv_timer_t g_restart_timer;
static int g_restart_timer_started = 0;
static int g_restart_wanted = 0;

static void on_restart_later(uv_timer_t *timer) {
  (void)timer;
  g_restart_timer_started = 0;
  if (!g_restart_wanted) return; /* a signal took the drain over: it is a stop now */
  log_info("restart: no new commands, waiting for the running ones, then restart");
  proto_drain(g_proto, 0, after_drain_exec, NULL);
}

/* Drain and restart: one path for SIGHUP and for the control API "restart". */
static int request_restart(app_t *app) {
  (void)app;
  if (g_draining) return 0;
  g_draining = 1;
  g_restart_wanted = 1;
  /* a short delay: an RPC call gets its answer out before anything happens */
  if (!g_restart_timer_started) {
    uv_timer_init(g_loop, &g_restart_timer);
    g_restart_timer_started = 1;
  }
  uv_timer_start(&g_restart_timer, on_restart_later, 25, 0);
  return 1;
}

static void on_sigint(uv_signal_t *handle, int signum) {
  (void)handle;
  g_draining = 1;
  g_restart_wanted = 0;
  log_info("SIGINT: no new commands, draining up to %.2f s", g_app->cfg.sigint_timeout);
  proto_drain(g_proto, g_app->cfg.sigint_timeout, after_drain_exit, NULL);
}

static void on_sigterm(uv_signal_t *handle, int signum) {
  (void)handle;
  g_draining = 1;
  g_restart_wanted = 0;
  log_info("SIGTERM: no new commands, draining up to %.2f s", g_app->cfg.sigterm_timeout);
  proto_drain(g_proto, g_app->cfg.sigterm_timeout, after_drain_exit, NULL);
}

static void on_sighup(uv_signal_t *handle, int signum) {
  (void)handle;
  if (!request_restart(g_app)) log_warn("signal %d ignored: already draining", signum);
}

static void usage(FILE *out) {
  fprintf(out,
          "c-dshnc %s — the dsh-nodes client, in C\n"
          "\n"
          "usage:\n"
          "  c-dshnc [options]\n"
          "  c-dshnc gui [opts]      settings and approve dialog (c-dshnc-gui)\n"
          "\n"
          "options:\n"
          "  -c, --config <file>    config file (default: $DSHNC_HOME/config.yaml)\n"
          "  -l, --listen <spec>    control API address: unix:/path or tcp:127.0.0.1:PORT\n"
          "  -t, --token <token>    bearer token for the control API (or CDSHNC_CTL_TOKEN)\n"
          "      --log-file <path>  also write the log to this file (default on Windows: <home>/c-dshnc.log)\n"
          "      --log-level <l>    debug|info|warn|error (overrides logLevel / CDSHNC_LOG)\n"
          "      --log-max-bytes <n> rotate the log file above this size (0 — never)\n"
          "      --log-keep <n>     rotated files to keep (default 3)\n"
          "      --test-api         also enable the test.* methods (or CDSHNC_TEST_API=1)\n"
          "      --version          print the version\n"
          "  -h, --help             this text\n"
          "\n"
          "The local control API speaks HTTP on the address from --listen, the `control`\n"
          "key of the config or the default one:\n"
          "  GET  /api/status   the process and protocol state\n"
          "  POST /rpc          {\"id\":1,\"method\":\"status.get\",\"params\":{}}\n",
          CDSHNC_VERSION);
}

static int gui_dispatch(int argc, char **argv) {
  /* c-dshnc gui [opts] -> c-dshnc-gui next to this binary (or on PATH) */
  char exe[2048] = "";
  size_t n = sizeof(exe);
  int have = 0;
#ifdef _WIN32
  if (GetModuleFileNameA(NULL, exe, sizeof(exe)) > 0) { have = 1; }
#else
  if (uv_exepath(exe, &n) == 0) { have = 1; exe[n < sizeof(exe) ? n : sizeof(exe) - 1] = '\0'; }
#endif
  char path[2200] = "c-dshnc-gui";
  if (have) {
    char *slash = strrchr(exe, '/');
#ifdef _WIN32
    char *bslash = strrchr(exe, '\\');
    if (bslash && (!slash || bslash > slash)) slash = bslash;
#endif
    if (slash) {
      *slash = '\0';
      snprintf(path, sizeof(path), "%s%sc-dshnc-gui%s", exe,
#ifdef _WIN32
               "\\",
#else
               "/",
#endif
#ifdef _WIN32
               ".exe"
#else
               ""
#endif
      );
    }
  }
  char **gargv = (char **)malloc(sizeof(char *) * (size_t)(argc + 1));
  if (!gargv) return 1;
  int k = 0;
  gargv[k++] = path;
  for (int i = 2; i < argc; i++) gargv[k++] = argv[i];
  gargv[k] = NULL;
#ifdef _WIN32
  intptr_t rc = _spawnv(_P_WAIT, path, (const char *const *)gargv);
  if (rc == -1) {
    rc = _spawnvp(_P_WAIT, "c-dshnc-gui", (const char *const *)gargv);
  }
  if (rc == -1) fprintf(stderr, "c-dshnc: cannot run c-dshnc-gui: is it installed next to c-dshnc?\n");
  free(gargv);
  return rc == -1 ? 1 : (int)rc;
#else
  execv(path, gargv);
  execvp("c-dshnc-gui", gargv);
  fprintf(stderr, "c-dshnc: cannot run c-dshnc-gui: %s\n", strerror(errno));
  free(gargv);
  return 1;
#endif
}

int main(int argc, char **argv) {
  /* `c-dshnc gui [opts]` — the optional FLTK settings/approve panel */
  if (argc >= 2 && strcmp(argv[1], "gui") == 0) {
    return gui_dispatch(argc, argv);
  }
  /* `c-dshnc connect <link|url> [--name <name>]` — pairing/enrollment, then exit */
  if (argc >= 2 && strcmp(argv[1], "connect") == 0) {
    const char *target = NULL;
    const char *name = NULL;
    for (int i = 2; i < argc; i++) {
      if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) {
        name = argv[++i];
      } else if (!target) {
        target = argv[i];
      } else {
        fprintf(stderr, "c-dshnc: unexpected argument %s\n", argv[i]);
        return 2;
      }
    }
    if (!target) {
      fprintf(stderr, "usage: c-dshnc connect <pair-link|server-url> [--name <name>]\n");
      return 2;
    }
    log_init(LOG_INFO);
  log_info("c-dshnc %s starting (pid %d)", CDSHNC_VERSION, port_getpid());
    char err[512] = "";
    if (connect_cmd(target, name, err, sizeof(err)) != 0) {
      fprintf(stderr, "c-dshnc: %s\n", err);
      return 1;
    }
    return 0;
  }

  char listen_spec[512] = "";
  char config_file[1024] = "";
  char token[512] = "";
  char log_file_arg[1024] = "";
  char log_level_arg[32] = "";
  int log_max_arg = -1;
  int log_keep_arg = -1;
  int test_api = 0;

  const char *env_test = getenv("CDSHNC_TEST_API");
  if (env_test && (strcmp(env_test, "1") == 0 || strcmp(env_test, "true") == 0)) test_api = 1;

  enum {
    OPT_TEST_API = 1,
    OPT_VERSION,
    OPT_HELP,
    OPT_LOG_FILE,
    OPT_LOG_LEVEL,
    OPT_LOG_MAX,
    OPT_LOG_KEEP,
  };
  struct optparse_long longopts[] = {
    { "config", 'c', OPTPARSE_REQUIRED },
    { "listen", 'l', OPTPARSE_REQUIRED },
    { "token", 't', OPTPARSE_REQUIRED },
    { "log-file", OPT_LOG_FILE, OPTPARSE_REQUIRED },
    { "log-level", OPT_LOG_LEVEL, OPTPARSE_REQUIRED },
    { "log-max-bytes", OPT_LOG_MAX, OPTPARSE_REQUIRED },
    { "log-keep", OPT_LOG_KEEP, OPTPARSE_REQUIRED },
    { "test-api", OPT_TEST_API, OPTPARSE_NONE },
    { "version", OPT_VERSION, OPTPARSE_NONE },
    { "help", OPT_HELP, OPTPARSE_NONE },
    { NULL, 0, OPTPARSE_NONE },
  };
  struct optparse options;
  int option;
  optparse_init(&options, argv);
  while ((option = optparse_long(&options, longopts, NULL)) != -1) {
    switch (option) {
      case 'c':
        snprintf(config_file, sizeof(config_file), "%s", options.optarg);
        break;
      case 'l':
        snprintf(listen_spec, sizeof(listen_spec), "%s", options.optarg);
        break;
      case 't':
        snprintf(token, sizeof(token), "%s", options.optarg);
        break;
      case OPT_LOG_FILE:
        snprintf(log_file_arg, sizeof(log_file_arg), "%s", options.optarg);
        break;
      case OPT_LOG_LEVEL:
        snprintf(log_level_arg, sizeof(log_level_arg), "%s", options.optarg);
        break;
      case OPT_LOG_MAX:
        log_max_arg = atoi(options.optarg);
        break;
      case OPT_LOG_KEEP:
        log_keep_arg = atoi(options.optarg);
        break;
      case OPT_TEST_API:
        test_api = 1;
        break;
      case OPT_VERSION:
        printf("%s\n", CDSHNC_VERSION);
        return 0;
      case OPT_HELP:
        usage(stdout);
        return 0;
      case '?':
      default:
        fprintf(stderr, "c-dshnc: %s\n", options.errmsg);
        usage(stderr);
        return 2;
    }
  }
  char *extra = optparse_arg(&options);
  if (extra != NULL) {
    fprintf(stderr, "c-dshnc: unexpected argument %s\n", extra);
    usage(stderr);
    return 2;
  }

  log_init(LOG_INFO);

  app_t app;
  memset(&app, 0, sizeof(app));
  app.started = time(NULL);

  char err[512] = "";
  if (config_load(&app.cfg, getenv("DSHNC_HOME"), config_file[0] ? config_file : NULL, err, sizeof(err)) != 0) {
    fprintf(stderr, "c-dshnc: %s\n", err);
    return 1;
  }
  if (listen_spec[0]) snprintf(app.cfg.control, sizeof(app.cfg.control), "%s", listen_spec);
  if (token[0]) snprintf(app.cfg.control_token, sizeof(app.cfg.control_token), "%s", token);
  if (log_file_arg[0]) snprintf(app.cfg.log_file, sizeof(app.cfg.log_file), "%s", log_file_arg);
  if (log_max_arg >= 0) app.cfg.log_max_bytes = log_max_arg;
  if (log_keep_arg >= 0) app.cfg.log_keep = log_keep_arg;
  {
    log_level_t lvl = LOG_INFO;
    const char *envlog = getenv("CDSHNC_LOG");
    log_level_t env_lvl;
    int have_env = envlog && log_level_parse(envlog, &env_lvl) == 0;
    if (have_env) lvl = env_lvl;
    else if (app.cfg.log_level[0] && log_level_parse(app.cfg.log_level, &lvl) != 0) lvl = LOG_INFO;
    if (log_level_arg[0]) {
      log_level_t cli_lvl;
      if (log_level_parse(log_level_arg, &cli_lvl) == 0) lvl = cli_lvl;
      else fprintf(stderr, "c-dshnc: unknown log level: %s\n", log_level_arg);
    }
    log_init(LOG_INFO);
    log_set_level(lvl);
  }
  if (app.cfg.log_file[0]) {
    char lerr[256] = "";
    if (log_file_open(app.cfg.log_file, app.cfg.log_max_bytes, app.cfg.log_keep, lerr, sizeof(lerr)) != 0) {
      log_warn("%s", lerr);
    }
  }
  log_info("c-dshnc %s starting (pid %d)", CDSHNC_VERSION, port_getpid());
  app.test_api = test_api;
  app.client_epoch = 0;
  app.max_commandno = 0;

  if (app.cfg.arena_file[0]) {
    size_t total = http_pool_bytes(&app) + proto_pool_bytes(&app) + 64 * 1024;
    char berr[256] = "";
    if (backing_init(app.cfg.arena_file, total, berr, sizeof(berr)) == 0) {
      log_info("backing: %s mapped (%zu bytes, file-backed)", app.cfg.arena_file, total);
    } else {
      log_warn("backing: %s — falling back to memory", berr);
    }
  }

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
  if (http_server_start(&loop, app.cfg.control, &app, &handler, app.cfg.control_slots, &srv, err, sizeof(err)) != 0) {
    fprintf(stderr, "c-dshnc: %s\n", err);
    uv_loop_close(&loop);
    return 1;
  }
  snprintf(app.listen_spec, sizeof(app.listen_spec), "%s", app.cfg.control);
  snprintf(app.listen_address, sizeof(app.listen_address), "%s", http_server_address(srv));

  proto_t *proto = NULL;
  if (proto_start(&app, &loop, &proto, err, sizeof(err)) != 0) {
    fprintf(stderr, "c-dshnc: %s\n", err);
    http_server_close(srv);
    uv_run(&loop, UV_RUN_NOWAIT);
    return 1;
  }

  write_control_file(&app);
  g_loop = &loop;
  g_proto = proto;
  g_app = &app;
  g_argv = argv;
  app.request_restart = request_restart;

  uv_signal_t sigint, sigterm, sighup;
  uv_signal_init(&loop, &sigint);
  uv_signal_start(&sigint, on_sigint, SIGINT);
#ifndef _WIN32
  uv_signal_init(&loop, &sigterm);
  uv_signal_start(&sigterm, on_sigterm, SIGTERM);
#ifdef SIGHUP
  uv_signal_init(&loop, &sighup);
  uv_signal_start(&sighup, on_sighup, SIGHUP);
#endif
#endif

  printf("listening %s\n", app.listen_address);
  fflush(stdout);

  uv_run(&loop, UV_RUN_DEFAULT);

  /* The loop is over: stop taking new work, kill what is still running, let
     the loop finish closing its handles and leave. */
  proto_stop(proto);
  http_server_close(srv);
  uv_signal_stop(&sigint);
  uv_close((uv_handle_t *)&sigint, NULL);
#ifndef _WIN32
  uv_signal_stop(&sigterm);
  uv_close((uv_handle_t *)&sigterm, NULL);
#ifdef SIGHUP
  uv_signal_stop(&sighup);
  uv_close((uv_handle_t *)&sighup, NULL);
#endif
#endif
  uv_run(&loop, UV_RUN_DEFAULT);
  proto_final_free(proto);
  uv_run(&loop, UV_RUN_DEFAULT);
  free(srv);
  uv_loop_close(&loop);
  return 0;
}
