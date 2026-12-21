#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <uv.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include <yaml.h>
#include "mem.h"

static void copy_str(char *dst, size_t sz, const char *src) {
  if (!sz) return;
  if (!src) src = "";
  snprintf(dst, sz, "%s", src);
}

static int atoi_default(const char *s, int fallback) {
  if (!s || !*s) return fallback;
  char *end = NULL;
  long v = strtol(s, &end, 10);
  if (end == s) return fallback;
  return (int)v;
}

/* ── the little YAML walk the config needs ───────────────────────────── */

static const yaml_node_t *map_get(yaml_document_t *doc, const yaml_node_t *map, const char *key) {
  if (!map || map->type != YAML_MAPPING_NODE) return NULL;
  for (yaml_node_pair_t *p = map->data.mapping.pairs.start; p < map->data.mapping.pairs.top; p++) {
    const yaml_node_t *k = yaml_document_get_node(doc, p->key);
    const yaml_node_t *v = yaml_document_get_node(doc, p->value);
    if (!k || !v || k->type != YAML_SCALAR_NODE) continue;
    if (strcmp((const char *)k->data.scalar.value, key) == 0) return v;
  }
  return NULL;
}

static const char *scalar_of(const yaml_node_t *node) {
  if (!node || node->type != YAML_SCALAR_NODE) return NULL;
  return (const char *)node->data.scalar.value;
}

static void take_scalar(yaml_document_t *doc, const yaml_node_t *map, const char *key, char *dst, size_t sz) {
  const char *v = scalar_of(map_get(doc, map, key));
  if (v) copy_str(dst, sz, v);
}

static int take_int(yaml_document_t *doc, const yaml_node_t *map, const char *key, int current) {
  const char *v = scalar_of(map_get(doc, map, key));
  return v ? atoi_default(v, current) : current;
}

static void take_roots(yaml_document_t *doc, const yaml_node_t *map, config_t *cfg) {
  const yaml_node_t *seq = map_get(doc, map, "roots");
  if (!seq) return;
  if (seq->type == YAML_SCALAR_NODE) {
    if (cfg->root_count < CDSHNC_MAX_ROOTS) {
      copy_str(cfg->roots[cfg->root_count++], sizeof(cfg->roots[0]), scalar_of(seq));
    }
    return;
  }
  if (seq->type != YAML_SEQUENCE_NODE) return;
  for (yaml_node_item_t *it = seq->data.sequence.items.start; it < seq->data.sequence.items.top; it++) {
    const yaml_node_t *node = yaml_document_get_node(doc, *it);
    const char *v = scalar_of(node);
    if (v && cfg->root_count < CDSHNC_MAX_ROOTS) {
      copy_str(cfg->roots[cfg->root_count++], sizeof(cfg->roots[0]), v);
    }
  }
}

static void take_aliases(yaml_document_t *doc, const yaml_node_t *map, config_t *cfg) {
  const yaml_node_t *seq = map_get(doc, map, "aliases");
  if (!seq) return;
  if (seq->type == YAML_SCALAR_NODE) {
    if (cfg->alias_count < CDSHNC_MAX_ALIASES) {
      copy_str(cfg->aliases[cfg->alias_count++], sizeof(cfg->aliases[0]), scalar_of(seq));
    }
    return;
  }
  if (seq->type != YAML_SEQUENCE_NODE) return;
  for (yaml_node_item_t *it = seq->data.sequence.items.start; it < seq->data.sequence.items.top; it++) {
    const yaml_node_t *node = yaml_document_get_node(doc, *it);
    const char *v = scalar_of(node);
    if (v && *v && cfg->alias_count < CDSHNC_MAX_ALIASES) {
      copy_str(cfg->aliases[cfg->alias_count++], sizeof(cfg->aliases[0]), v);
    }
  }
}

static void take_ask(yaml_document_t *doc, const yaml_node_t *root, config_t *cfg) {
  const yaml_node_t *ask = map_get(doc, root, "ask");
  if (!ask || ask->type != YAML_MAPPING_NODE) return;
  const yaml_node_t *local = map_get(doc, ask, "local");
  if (!local || local->type != YAML_MAPPING_NODE) return;
  const char *en = scalar_of(map_get(doc, local, "enabled"));
  if (en) cfg->approval_enabled = (strcmp(en, "true") == 0 || strcmp(en, "1") == 0);
  const char *cmd = scalar_of(map_get(doc, map_get(doc, local, "tool"), "command"));
  if (cmd) copy_str(cfg->approval_command, sizeof(cfg->approval_command), cmd);
}

static double take_double(yaml_document_t *doc, const yaml_node_t *map, const char *key, double current) {
  const char *v = scalar_of(map_get(doc, map, key));
  if (!v) return current;
  char *end = NULL;
  double d = strtod(v, &end);
  if (end == v || *end != '\0' || d != d || d < 0 || d > 1e9) return current;
  return d;
}

static void take_signals(yaml_document_t *doc, const yaml_node_t *root, config_t *cfg) {
  const yaml_node_t *sig = map_get(doc, root, "signals");
  if (!sig || sig->type != YAML_MAPPING_NODE) return;
  cfg->sigint_timeout = take_double(doc, map_get(doc, sig, "int"), "timeout", cfg->sigint_timeout);
  cfg->sigterm_timeout = take_double(doc, map_get(doc, sig, "term"), "timeout", cfg->sigterm_timeout);
}

static void take_policy_rules(yaml_document_t *doc, const yaml_node_t *rules, config_t *cfg) {
  if (!rules || rules->type != YAML_MAPPING_NODE) return;
  take_scalar(doc, rules, "max", cfg->max, sizeof(cfg->max));
  take_scalar(doc, rules, "base", cfg->base, sizeof(cfg->base));
  take_scalar(doc, rules, "approver", cfg->approver, sizeof(cfg->approver));
  take_scalar(doc, rules, "workdir", cfg->workdir, sizeof(cfg->workdir));
  cfg->max_concurrent = take_int(doc, rules, "maxConcurrent", cfg->max_concurrent);
  cfg->arena_bytes = take_int(doc, rules, "arenaBytes", cfg->arena_bytes);
  cfg->control_slots = take_int(doc, rules, "controlSlots", cfg->control_slots);
  cfg->ping_interval = take_int(doc, rules, "pingInterval", cfg->ping_interval);
  cfg->max_ping_interval_factor = take_int(doc, rules, "maxPingIntervalFactor", cfg->max_ping_interval_factor);
  if (!cfg->root_count) take_roots(doc, rules, cfg);
}

static void read_config_file(config_t *cfg, char *err, size_t errsz) {
  FILE *fp = fopen(cfg->config_path, "rb");
  if (!fp) return; /* no config yet is not an error: the defaults are the config */

  yaml_parser_t parser;
  yaml_document_t doc;
  if (!yaml_parser_initialize(&parser)) {
    fclose(fp);
    snprintf(err, errsz, "cannot initialize YAML parser");
    return;
  }
  yaml_parser_set_input_file(&parser, fp);
  if (!yaml_parser_load(&parser, &doc)) {
    snprintf(err, errsz, "config %s: %s (line %zu)", cfg->config_path,
             parser.problem ? parser.problem : "malformed YAML", parser.problem_mark.line + 1);
    yaml_parser_delete(&parser);
    fclose(fp);
    return;
  }
  const yaml_node_t *root = yaml_document_get_root_node(&doc);
  if (root && root->type == YAML_MAPPING_NODE) {
    take_scalar(&doc, root, "server", cfg->server, sizeof(cfg->server));
    take_scalar(&doc, root, "name", cfg->name, sizeof(cfg->name));
    take_scalar(&doc, root, "id", cfg->id, sizeof(cfg->id));
    take_scalar(&doc, root, "workdir", cfg->workdir, sizeof(cfg->workdir));
    take_scalar(&doc, root, "max", cfg->max, sizeof(cfg->max));
    take_scalar(&doc, root, "base", cfg->base, sizeof(cfg->base));
    take_scalar(&doc, root, "approver", cfg->approver, sizeof(cfg->approver));
    take_scalar(&doc, root, "control", cfg->control, sizeof(cfg->control));
    take_scalar(&doc, root, "arenaFile", cfg->arena_file, sizeof(cfg->arena_file));
    take_scalar(&doc, root, "controlToken", cfg->control_token, sizeof(cfg->control_token));
    take_scalar(&doc, root, "logFile", cfg->log_file, sizeof(cfg->log_file));
    take_scalar(&doc, root, "logLevel", cfg->log_level, sizeof(cfg->log_level));
    cfg->log_max_bytes = take_int(&doc, root, "logMaxBytes", cfg->log_max_bytes);
    cfg->log_keep = take_int(&doc, root, "logKeep", cfg->log_keep);
    cfg->max_concurrent = take_int(&doc, root, "maxConcurrent", cfg->max_concurrent);
    cfg->arena_bytes = take_int(&doc, root, "arenaBytes", cfg->arena_bytes);
    cfg->control_slots = take_int(&doc, root, "controlSlots", cfg->control_slots);
    cfg->ping_interval = take_int(&doc, root, "pingInterval", cfg->ping_interval);
    cfg->max_ping_interval_factor = take_int(&doc, root, "maxPingIntervalFactor", cfg->max_ping_interval_factor);
    take_roots(&doc, root, cfg);
    take_aliases(&doc, root, cfg);
    take_signals(&doc, root, cfg);
    take_ask(&doc, root, cfg);
    cfg->approval_ttl_seconds = take_int(&doc, root, "approvalTtlSeconds", cfg->approval_ttl_seconds);
    cfg->approver_node_id = take_int(&doc, root, "approverNodeId", 0);
    if (!cfg->approver_node_id) cfg->approver_node_id = take_int(&doc, root, "approver_node_id", 0);

    /* the old shape: `policy: {url: {rules}}` — flatten it, like the JS client */
    const yaml_node_t *policy = map_get(&doc, root, "policy");
    if (policy && policy->type == YAML_MAPPING_NODE && policy->data.mapping.pairs.start < policy->data.mapping.pairs.top) {
      yaml_node_pair_t *first = policy->data.mapping.pairs.start;
      const yaml_node_t *k = yaml_document_get_node(&doc, first->key);
      const yaml_node_t *v = yaml_document_get_node(&doc, first->value);
      if (!cfg->server[0] && k && k->type == YAML_SCALAR_NODE) {
        copy_str(cfg->server, sizeof(cfg->server), (const char *)k->data.scalar.value);
      }
      take_policy_rules(&doc, v, cfg);
    }
  }
  yaml_document_delete(&doc);
  yaml_parser_delete(&parser);
  fclose(fp);
}

/* ── credentials.yaml ────────────────────────────────────────────────── */

static void read_credentials(config_t *cfg, char *err, size_t errsz) {
  FILE *fp = fopen(cfg->credentials_path, "rb");
  if (!fp) return;

  yaml_parser_t parser;
  yaml_document_t doc;
  if (!yaml_parser_initialize(&parser)) {
    fclose(fp);
    return;
  }
  yaml_parser_set_input_file(&parser, fp);
  if (!yaml_parser_load(&parser, &doc)) {
    snprintf(err, errsz, "credentials %s: %s", cfg->credentials_path,
             parser.problem ? parser.problem : "malformed YAML");
    yaml_parser_delete(&parser);
    fclose(fp);
    return;
  }
  const yaml_node_t *root = yaml_document_get_root_node(&doc);
  if (root && root->type == YAML_MAPPING_NODE) {
    const char *nonce = scalar_of(map_get(&doc, root, "client_nonce"));
    if (nonce && *nonce) copy_str(cfg->client_nonce, sizeof(cfg->client_nonce), nonce);
    /* the new shape: a list under `servers`, each {url, token} */
    const yaml_node_t *servers = map_get(&doc, root, "servers");
    if (servers && servers->type == YAML_SEQUENCE_NODE) {
      for (yaml_node_item_t *it = servers->data.sequence.items.start; it < servers->data.sequence.items.top; it++) {
        const yaml_node_t *item = yaml_document_get_node(&doc, *it);
        const char *url = scalar_of(map_get(&doc, item, "url"));
        const char *token = scalar_of(map_get(&doc, item, "token"));
        if (!url || !token) continue;
        if (!cfg->server[0]) copy_str(cfg->server, sizeof(cfg->server), url);
        if (strcmp(url, cfg->server) == 0) {
          copy_str(cfg->token, sizeof(cfg->token), token);
          break;
        }
      }
    }
    if (!cfg->token[0]) {
      /* the old shape: url → token, plus `client_nonce` to ignore */
      for (yaml_node_pair_t *p = root->data.mapping.pairs.start; p < root->data.mapping.pairs.top; p++) {
        const yaml_node_t *k = yaml_document_get_node(&doc, p->key);
        const yaml_node_t *v = yaml_document_get_node(&doc, p->value);
        if (!k || !v || k->type != YAML_SCALAR_NODE || v->type != YAML_SCALAR_NODE) continue;
        const char *url = (const char *)k->data.scalar.value;
        if (strcmp(url, "servers") == 0 || strcmp(url, "client_nonce") == 0) continue;
        if (cfg->server[0] && strcmp(url, cfg->server) != 0) continue;
        if (!cfg->server[0]) copy_str(cfg->server, sizeof(cfg->server), url);
        copy_str(cfg->token, sizeof(cfg->token), (const char *)v->data.scalar.value);
        break;
      }
    }
  }
  yaml_document_delete(&doc);
  yaml_parser_delete(&parser);
  fclose(fp);
}

/* ── the entry point ─────────────────────────────────────────────────── */

static void default_home(char *out, size_t sz) {
  const char *home = getenv("DSHNC_HOME");
  if (home && *home) {
    copy_str(out, sz, home);
    return;
  }
  const char *hp = getenv("HOME");
#ifdef _WIN32
  if (!hp || !*hp) hp = getenv("USERPROFILE");
#endif
  if (!hp || !*hp) hp = ".";
#ifdef _WIN32
  snprintf(out, sz, "%s\\.dshnc", hp);
#else
  snprintf(out, sz, "%s/.dshnc", hp);
#endif
}

int config_load(config_t *cfg, const char *home_override, const char *config_file, char *err, size_t errsz) {
  memset(cfg, 0, sizeof(*cfg));
  if (err && errsz) err[0] = '\0';
  if (home_override && *home_override) {
    copy_str(cfg->home, sizeof(cfg->home), home_override);
  } else {
    default_home(cfg->home, sizeof(cfg->home));
  }
  if (config_file && *config_file) {
    copy_str(cfg->config_path, sizeof(cfg->config_path), config_file);
  } else {
#ifdef _WIN32
    snprintf(cfg->config_path, sizeof(cfg->config_path), "%s\\config.yaml", cfg->home);
#else
    snprintf(cfg->config_path, sizeof(cfg->config_path), "%s/config.yaml", cfg->home);
#endif
  }
#ifdef _WIN32
  snprintf(cfg->credentials_path, sizeof(cfg->credentials_path), "%s\\credentials.yaml", cfg->home);
#else
  snprintf(cfg->credentials_path, sizeof(cfg->credentials_path), "%s/credentials.yaml", cfg->home);
#endif

  /* defaults, the same as the JS client's `loadConfig` + `policyFor` */
  copy_str(cfg->max, sizeof(cfg->max), "rw");
  copy_str(cfg->base, sizeof(cfg->base), "rw");
  copy_str(cfg->approver, sizeof(cfg->approver), "none");
  cfg->max_concurrent = 5;
  cfg->approval_enabled = 0;
  cfg->approval_ttl_seconds = 86400;
  cfg->sigint_timeout = 5.0;
  cfg->sigterm_timeout = 0.2;
  cfg->arena_bytes = 2 * 1024 * 1024;
  cfg->control_slots = 5;
  cfg->ping_interval = 0;
  cfg->max_ping_interval_factor = 0;
  cfg->log_max_bytes = 1024 * 1024;
  cfg->log_keep = 3;

  read_config_file(cfg, err, errsz);
  if (err && err[0]) return -1;
  read_credentials(cfg, err, errsz);
  if (err && err[0]) return -1;

  const char *ctl_token = getenv("CDSHNC_CTL_TOKEN");
  if (ctl_token && *ctl_token) copy_str(cfg->control_token, sizeof(cfg->control_token), ctl_token);

  if (cfg->max_concurrent < 1) cfg->max_concurrent = 1;
  if (cfg->max_concurrent > 64) cfg->max_concurrent = 64;
  if (cfg->arena_bytes < 64 * 1024) cfg->arena_bytes = 64 * 1024;
  if (cfg->arena_bytes > 64 * 1024 * 1024) cfg->arena_bytes = 64 * 1024 * 1024;
  if (cfg->control_slots < 1) cfg->control_slots = 1;
  if (cfg->control_slots > 64) cfg->control_slots = 64;
  if (cfg->log_max_bytes < 0) cfg->log_max_bytes = 0;
  if (cfg->log_max_bytes > 1024 * 1024 * 1024) cfg->log_max_bytes = 1024 * 1024 * 1024;
  if (cfg->log_keep < 0) cfg->log_keep = 0;
  if (cfg->log_keep > 64) cfg->log_keep = 64;
#ifdef _WIN32
  if (!cfg->log_file[0]) snprintf(cfg->log_file, sizeof(cfg->log_file), "%s\\c-dshnc.log", cfg->home);
#endif
  config_default_control(cfg);
  return 0;
}

void config_default_control(config_t *cfg) {
  if (cfg->control[0]) return;
#ifdef _WIN32
  copy_str(cfg->control, sizeof(cfg->control), "tcp:127.0.0.1:0");
#else
  const char *runtime = getenv("XDG_RUNTIME_DIR");
  if (runtime && *runtime) {
    snprintf(cfg->control, sizeof(cfg->control), "unix:%s/c-dshnc.sock", runtime);
  } else {
    snprintf(cfg->control, sizeof(cfg->control), "unix:/tmp/c-dshnc.%u.sock", (unsigned)getuid());
  }
#endif
}
