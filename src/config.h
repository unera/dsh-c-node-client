/**
 * The same config the JS client reads: `~/.dshnc/config.yaml` (or `-c <file>`)
 * plus tokens from `credentials.yaml` next to it. Only the keys the C client
 * knows are read; the rest is left untouched for the JS client.
 *
 * New here: `control` (where the local control API listens, `unix:/path` or
 * `tcp:127.0.0.1:PORT`) and `controlToken` (or CDSHNC_CTL_TOKEN) — a token for
 * the loopback-only case, where a unix socket's file permissions are not there
 * to keep other local users out.
 */
#ifndef CDSHNC_CONFIG_H
#define CDSHNC_CONFIG_H

#include <stddef.h>

#define CDSHNC_MAX_ROOTS 16
#define CDSHNC_MAX_ALIASES 16

typedef struct config {
  char home[512];
  char config_path[1024];
  char credentials_path[1024];

  /* remote dsh-nodes server: base URL and the node token */
  char server[512];
  char token[512];
  char client_nonce[256];  /* the enrollment secret from credentials.yaml */

  /* the node's own rules, the same names as in config.yaml */
  char name[128];
  char id[128];             /* the node uuid: survives pairing and re-pairing */
  char workdir[1024];
  char roots[CDSHNC_MAX_ROOTS][1024];
  int root_count;
  char aliases[CDSHNC_MAX_ALIASES][128];
  int alias_count;
  char max[16];
  char base[16];
  char approver[32];
  long approver_node_id;
  int approval_enabled;        /* ask.local.enabled */
  char approval_command[1024];  /* ask.local.tool.command */
  int approval_ttl_seconds;    /* approvalTtlSeconds, default 86400 */
  int max_concurrent;
  double sigint_timeout;       /* seconds to drain on SIGINT */
  double sigterm_timeout;      /* seconds to drain on SIGTERM */
  int arena_bytes;             /* arena per command slot, default 1 MiB */
  int control_slots;           /* control API connection slots, default 5 */
  int ping_interval;            /* seconds, 0 — off */
  int max_ping_interval_factor; /* stretch cap, 0 — no stretch */

  /* daemon log file: on Windows a default file is used; elsewhere only when
     logFile is given (stderr/journal otherwise) */
  char log_file[1024];
  char log_level[16];      /* debug|info|warn|error; empty — CDSHNC_LOG/info */
  int log_max_bytes;       /* rotate above this size; 0 — never */
  int log_keep;            /* rotated files to keep (path.1 .. path.N) */

  /* the local control API */
  char control[512];       /* unix:/path or tcp:host:port; empty — the default */
  char arena_file[1024];   /* file backing for all big pools; empty — memory */
  char control_token[512]; /* empty — no auth (a unix socket with 0600) */
} config_t;

/**
 * Fill `cfg` with the defaults, read the config file (when it exists) and the
 * token for `cfg.server` from credentials.yaml, then apply the environment.
 * `config_file` — the `-c` override, or NULL for `<home>/config.yaml`.
 * `home_override` — DSHNC_HOME, or NULL.
 * Returns 0 on success, -1 with a message in `err` when the file is present
 * but unreadable or malformed.
 */
int config_load(config_t *cfg, const char *home_override, const char *config_file, char *err, size_t errsz);

/** Set the default control address when the config names none. */
void config_default_control(config_t *cfg);

#endif
