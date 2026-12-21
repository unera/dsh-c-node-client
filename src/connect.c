#include "connect.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <uv.h>
#include <yaml.h>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "arena.h"
#include "config.h"
#include "app.h"
#include "curl_uv.h"
#include "json.h"
#include "log.h"
#include "mem.h"
#include "port.h"

#define RESPONSE_MAX (64 * 1024)

typedef struct resp {
  int done;
  long status;
  char body[RESPONSE_MAX];
  size_t len;
  char error[256];
} resp_t;

static void resp_cb(curlu_req_t *req, long status, const char *body, size_t len,
                    const char *error, void *ud) {
  resp_t *r = ud;
  (void)req;
  r->done = 1;
  r->status = status;
  if (error) snprintf(r->error, sizeof(r->error), "%s", error);
  if (len >= sizeof(r->body)) len = sizeof(r->body) - 1;
  memcpy(r->body, body, len);
  r->body[len] = '\0';
  r->len = len;
}

static int http_call(uv_loop_t *loop, curlu_t *net, const char *method, const char *url,
                     const char *body, resp_t *out) {
  memset(out, 0, sizeof(*out));
  if (!curlu_http(net, method, url, NULL, "application/json", body, body ? strlen(body) : 0,
                  resp_cb, out)) {
    snprintf(out->error, sizeof(out->error), "cannot start the request");
    out->done = 1;
    return -1;
  }
  while (!out->done) uv_run(loop, UV_RUN_DEFAULT);
  return out->error[0] ? -1 : 0;
}

/* ── URL ─────────────────────────────────────────────────────────────── */

static int hexint(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static void url_decode(const char *src, char *dst, size_t dz) {
  size_t i = 0;
  while (*src && i + 1 < dz) {
    if (*src == '%' && src[1] && src[2]) {
      int hi = hexint(src[1]);
      int lo = hexint(src[2]);
      if (hi >= 0 && lo >= 0) {
        dst[i++] = (char)((hi << 4) | lo);
        src += 3;
        continue;
      }
    }
    dst[i++] = *src++;
  }
  dst[i] = '\0';
}

/**
 * Split the link: `base` is the server address without the query and without
 * `/pair` or `/enroll` (the same normalisation the JS client does), `code` is
 * the `v`/`code` parameter when present.
 */
static int parse_connect_url(const char *input, char *base, size_t bsz, char *code, size_t csz,
                             char *err, size_t errsz) {
  code[0] = '\0';
  const char *scheme_end = strstr(input, "://");
  if (!scheme_end) {
    snprintf(err, errsz, "not a URL: %s", input);
    return -1;
  }
  const char *query = strchr(input, '?');
  const char *hash = strchr(input, '#');
  const char *end = input + strlen(input);
  if (query && (!hash || query < hash)) end = query;
  else if (hash) end = hash;
  size_t prefix_len = (size_t)(query ? query - input : end - input);

  /* query parameters: v= or code= */
  if (query) {
    const char *p = query + 1;
    while (*p) {
      const char *amp = strchr(p, '&');
      const char *stop = amp ? amp : query + strlen(query);
      const char *eq = memchr(p, '=', (size_t)(stop - p));
      if (eq) {
        size_t klen = (size_t)(eq - p);
        size_t vlen = (size_t)(stop - (eq + 1));
        if ((klen == 1 && p[0] == 'v') || (klen == 4 && strncmp(p, "code", 4) == 0)) {
          char raw[512];
          if (vlen >= sizeof(raw)) vlen = sizeof(raw) - 1;
          memcpy(raw, eq + 1, vlen);
          raw[vlen] = '\0';
          url_decode(raw, code, csz);
        }
      }
      if (!amp) break;
      p = amp + 1;
    }
  }

  /* path: after the host, strip /pair or /enroll, default to /dsh-nodes */
  const char *host_start = scheme_end + 3;
  if ((size_t)(input + prefix_len - host_start) < 0 || input + prefix_len < host_start) {
    snprintf(err, errsz, "bad URL: %s", input);
    return -1;
  }
  const char *path_start = memchr(host_start, '/', (size_t)(input + prefix_len - host_start));
  char path[1024];
  if (path_start && path_start < input + prefix_len) {
    size_t plen = (size_t)((input + prefix_len) - path_start);
    if (plen >= sizeof(path)) plen = sizeof(path) - 1;
    memcpy(path, path_start, plen);
    path[plen] = '\0';
  } else {
    path[0] = '\0';
  }
  size_t n = strlen(path);
  while (n > 0 && path[n - 1] == '/') path[--n] = '\0';
  if (n >= 5 && strcmp(path + n - 5, "/pair") == 0) path[n - 5] = '\0';
  else if (n >= 7 && strcmp(path + n - 7, "/enroll") == 0) path[n - 7] = '\0';
  n = strlen(path);
  if (n == 0) snprintf(path, sizeof(path), "/dsh-nodes");

  size_t host_len;
  if (path_start && path_start < input + prefix_len) host_len = (size_t)(path_start - input);
  else host_len = prefix_len;
  if (host_len >= 600) host_len = 599;
  snprintf(base, bsz, "%.*s%s", (int)host_len, input, path);
  return 0;
}

/* ── writing the settings ────────────────────────────────────────────── */

static void jb_append(jbuf_t *b, const char *data, size_t n) {
  if (b->len + n + 1 > b->cap) {
    size_t cap = b->cap ? b->cap : 256;
    while (cap < b->len + n + 1) cap *= 2;
    char *next = realloc(b->data, cap);
    if (!next) return;
    b->data = next;
    b->cap = cap;
  }
  memcpy(b->data + b->len, data, n);
  b->len += n;
  b->data[b->len] = '\0';
}

static void yaml_quote(const char *s, char *out, size_t sz) {
  size_t i = 0;
  if (sz < 3) return;
  out[i++] = '"';
  for (; *s && i + 5 < sz; s++) {
    if (*s == '"' || *s == '\\') {
      out[i++] = '\\';
      out[i++] = *s;
    } else if ((unsigned char)*s < 0x20) {
      i += (size_t)snprintf(out + i, sz - i, "\\x%02x", (unsigned char)*s);
    } else {
      out[i++] = *s;
    }
  }
  out[i++] = '"';
  out[i] = '\0';
}

/* Set `key: value` in a flat YAML file, keeping the rest of the text as is. */
int connect_config_set_key(const char *path, const char *key, const char *value, char *err, size_t errsz) {
  FILE *f = fopen(path, "rb");
  char *text = NULL;
  size_t len = 0;
  if (f) {
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) sz = 0;
    text = malloc((size_t)sz + 1);
    if (text) {
      len = fread(text, 1, (size_t)sz, f);
      text[len] = '\0';
    }
    fclose(f);
  }
  if (!text) {
    text = calloc(1, 1);
    if (!text) {
      snprintf(err, errsz, "out of memory");
      return -1;
    }
  }
  char line[2048];
  char quoted[1400];
  yaml_quote(value, quoted, sizeof(quoted));
  snprintf(line, sizeof(line), "%s: %s", key, quoted);
  size_t klen = strlen(key);

  jbuf_t out;
  jb_init(&out);
  int replaced = 0;
  /* jb_append/puts need a non-NULL buffer to start */
  jb_puts(&out, "");
  char *p = text;
  while (*p) {
    char *nl = strchr(p, '\n');
    size_t l = nl ? (size_t)(nl - p) : strlen(p);
    int match = l > klen && strncmp(p, key, klen) == 0 && p[klen] == ':';
    if (match && !replaced) {
      jb_puts(&out, line);
      replaced = 1;
    } else {
      jb_append(&out, p, l);
    }
    if (nl) {
      jb_putc(&out, '\n');
      p = nl + 1;
    } else {
      if (!nl && l > 0 && out.len && out.data[out.len - 1] != '\n') jb_putc(&out, '\n');
      break;
    }
  }
  if (!replaced) {
    jb_puts(&out, line);
    jb_puts(&out, "\n");
  }
  free(text);

  char tmp[1200];
  snprintf(tmp, sizeof(tmp), "%s.tmp", path);
  port_stat_t st_old;
  unsigned mode = (port_stat(path, &st_old) == 0) ? (st_old.mode & 0777) : 0600;
  port_unlink(tmp);
  FILE *w = port_fopen_new(tmp, mode);
  if (!w) {
    snprintf(err, errsz, "cannot write %s", tmp);
    jb_free(&out);
    return -1;
  }
  port_fchmod_fd(port_fd(w), mode);
  if (out.data) fwrite(out.data, 1, out.len, w);
  fclose(w);
  jb_free(&out);
  if (port_rename(tmp, path) != 0) {
    snprintf(err, errsz, "cannot replace %s", path);
    return -1;
  }
  return 0;
}

/* ── credentials.yaml: keep every server, update ours ────────────────── */

typedef struct cred_entry {
  char url[600];
  char token[600];
} cred_entry_t;

int connect_credentials_save(const char *path, const char *url, const char *token,
                             const char *nonce, char *err, size_t errsz) {
  cred_entry_t entries[64];
  int count = 0;
  char existing_nonce[256] = "";
  FILE *f = fopen(path, "rb");
  if (f) {
    yaml_parser_t parser;
    yaml_document_t doc;
    if (yaml_parser_initialize(&parser)) {
      yaml_parser_set_input_file(&parser, f);
      if (yaml_parser_load(&parser, &doc)) {
        yaml_node_t *root = yaml_document_get_root_node(&doc);
        if (root && root->type == YAML_MAPPING_NODE) {
          yaml_node_pair_t *pair;
          for (pair = root->data.mapping.pairs.start; pair < root->data.mapping.pairs.top; pair++) {
            yaml_node_t *k = yaml_document_get_node(&doc, pair->key);
            yaml_node_t *v = yaml_document_get_node(&doc, pair->value);
            if (!k || !v || k->type != YAML_SCALAR_NODE) continue;
            const char *key = (const char *)k->data.scalar.value;
            if (strcmp(key, "client_nonce") == 0 && v->type == YAML_SCALAR_NODE) {
              snprintf(existing_nonce, sizeof(existing_nonce), "%s", (const char *)v->data.scalar.value);
            } else if (strcmp(key, "servers") == 0 && v->type == YAML_SEQUENCE_NODE) {
              yaml_node_item_t *it;
              for (it = v->data.sequence.items.start; it < v->data.sequence.items.top; it++) {
                yaml_node_t *item = yaml_document_get_node(&doc, *it);
                if (!item || item->type != YAML_MAPPING_NODE) continue;
                const char *u = NULL, *t = NULL;
                yaml_node_pair_t *ip;
                for (ip = item->data.mapping.pairs.start; ip < item->data.mapping.pairs.top; ip++) {
                  yaml_node_t *ik = yaml_document_get_node(&doc, ip->key);
                  yaml_node_t *iv = yaml_document_get_node(&doc, ip->value);
                  if (!ik || !iv || ik->type != YAML_SCALAR_NODE || iv->type != YAML_SCALAR_NODE) continue;
                  if (strcmp((const char *)ik->data.scalar.value, "url") == 0) u = (const char *)iv->data.scalar.value;
                  if (strcmp((const char *)ik->data.scalar.value, "token") == 0) t = (const char *)iv->data.scalar.value;
                }
                if (u && t && count < 64) {
                  snprintf(entries[count].url, sizeof(entries[count].url), "%s", u);
                  snprintf(entries[count].token, sizeof(entries[count].token), "%s", t);
                  count++;
                }
              }
            } else if (v->type == YAML_SCALAR_NODE && strcmp(key, "client_nonce") != 0 && count < 64) {
              /* the old shape: url → token */
              snprintf(entries[count].url, sizeof(entries[count].url), "%s", key);
              snprintf(entries[count].token, sizeof(entries[count].token), "%s",
                       (const char *)v->data.scalar.value);
              count++;
            }
          }
        }
        yaml_document_delete(&doc);
      }
      yaml_parser_delete(&parser);
    }
    fclose(f);
  }
  int found = 0;
  for (int i = 0; i < count; i++) {
    if (strcmp(entries[i].url, url) != 0) continue;
    found = 1;
    if (token && *token) snprintf(entries[i].token, sizeof(entries[i].token), "%s", token);
    else {
      /* drop the token entry: keep the order of the others */
      for (int k = i; k + 1 < count; k++) entries[k] = entries[k + 1];
      count--;
      i--;
    }
  }
  if (!found && token && *token && count < 64) {
    snprintf(entries[count].url, sizeof(entries[count].url), "%s", url);
    snprintf(entries[count].token, sizeof(entries[count].token), "%s", token);
    count++;
  }
  const char *use_nonce = (nonce && *nonce) ? nonce : (existing_nonce[0] ? existing_nonce : NULL);

  jbuf_t out;
  jb_init(&out);
  if (use_nonce) {
    char qn[600];
    yaml_quote(use_nonce, qn, sizeof(qn));
    jb_printf(&out, "client_nonce: %s\n", qn);
  }
  jb_puts(&out, "servers:\n");
  for (int i = 0; i < count; i++) {
    char q1[1200], q2[1200];
    yaml_quote(entries[i].url, q1, sizeof(q1));
    yaml_quote(entries[i].token, q2, sizeof(q2));
    jb_printf(&out, "  - url: %s\n    token: %s\n", q1, q2);
  }
  char tmp[1200];
  snprintf(tmp, sizeof(tmp), "%s.tmp", path);
  port_unlink(tmp);
  FILE *w = port_fopen_new(tmp, 0600);
  if (!w) {
    snprintf(err, errsz, "cannot write %s", tmp);
    jb_free(&out);
    return -1;
  }
  if (out.data) fwrite(out.data, 1, out.len, w);
  fclose(w);
  jb_free(&out);
  if (port_rename(tmp, path) != 0) {
    snprintf(err, errsz, "cannot replace %s", path);
    return -1;
  }
  return 0;
}

/* ── the command ─────────────────────────────────────────────────────── */

void connect_random_hex(char *out, size_t bytes) {
  unsigned char buf[64];
  if (bytes > sizeof(buf)) bytes = sizeof(buf);
  if (uv_random(NULL, NULL, buf, bytes, 0, NULL) != 0) {
    memset(buf, 0x42, bytes);
  }
  static const char hex[] = "0123456789abcdef";
  for (size_t i = 0; i < bytes; i++) {
    out[i * 2] = hex[buf[i] >> 4];
    out[i * 2 + 1] = hex[buf[i] & 0xf];
  }
  out[bytes * 2] = '\0';
}

static void save_all(const config_t *cfg, const char *base, const char *token, const char *uuid,
                     const char *name, const char *nonce, char *err, size_t errsz) {
  connect_config_set_key(cfg->config_path, "server", base, err, errsz);
  if (uuid && *uuid) connect_config_set_key(cfg->config_path, "id", uuid, err, errsz);
  if (name && *name) connect_config_set_key(cfg->config_path, "name", name, err, errsz);
  connect_credentials_save(cfg->credentials_path, base, token, nonce, err, errsz);
}

int connect_cmd(const char *target, const char *name, char *err, size_t errsz) {
  config_t cfg;
  if (config_load(&cfg, getenv("DSHNC_HOME"), NULL, err, errsz) != 0) return 1;

  char base[1024];
  char code[512];
  if (parse_connect_url(target, base, sizeof(base), code, sizeof(code), err, errsz) != 0) return 1;

  char uuid[130];
  if (cfg.id[0]) snprintf(uuid, sizeof(uuid), "%s", cfg.id);
  else connect_random_hex(uuid, 16);
  char nonce[256];
  if (cfg.client_nonce[0]) snprintf(nonce, sizeof(nonce), "%s", cfg.client_nonce);
  else connect_random_hex(nonce, 24);

  uv_loop_t loop;
  uv_loop_init(&loop);
  curlu_t *net = NULL;
  if (curlu_init(&net, &loop, 4, RESPONSE_MAX, err, errsz) != 0) {
    uv_loop_close(&loop);
    return 1;
  }

  const char *node_name = (name && *name) ? name : (cfg.name[0] ? cfg.name : NULL);
  char url[1400];
  int rc = 1;

  if (code[0]) {
    /* pairing link: exchange the code for a token */
    jbuf_t body;
    jb_init(&body);
    jb_puts(&body, "{\"uuid\":");
    jb_json_str(&body, uuid);
    jb_puts(&body, ",\"code\":");
    jb_json_str(&body, code);
    if (node_name) {
      jb_puts(&body, ",\"name\":");
      jb_json_str(&body, node_name);
    }
    if (cfg.alias_count > 0) {
      jb_puts(&body, ",\"aliases\":[");
      for (int i = 0; i < cfg.alias_count; i++) {
        if (i) jb_puts(&body, ",");
        jb_json_str(&body, cfg.aliases[i]);
      }
      jb_puts(&body, "]");
    }
    jb_puts(&body, ",\"clientVersion\":\"c-dshnc-" CDSHNC_VERSION "\",\"platform\":\"c-dshnc\"}");
    snprintf(url, sizeof(url), "%s/v1/pair", base);
    resp_t r;
    http_call(&loop, net, "POST", url, body.data, &r);
    jb_free(&body);
    if (r.error[0]) {
      snprintf(err, errsz, "pair: %s", r.error);
    } else {
      const char *perr = NULL;
      arena_t a;
      arena_init(&a, 64 * 1024);
      jval_t *root = json_parse(&a, r.body, &perr);
      if (r.status == 200 && root) {
        const char *token = json_str(json_obj_get(root, "token"), NULL);
        if (token) {
          save_all(&cfg, base, token, uuid, node_name, nonce, err, errsz);
          if (!err[0]) {
            printf("paired: node=%ld alias=%s\n",
                   (long)(json_obj_get(root, "node") && json_obj_get(root, "node")->type == J_NUM
                          ? json_obj_get(root, "node")->num : 0),
                   json_str(json_obj_get(root, "alias"), json_str(json_obj_get(root, "name"), "?")));
            printf("server: %s\n", base);
            rc = 0;
          }
        } else {
          snprintf(err, errsz, "pair: no token in the answer");
        }
      } else {
        const char *msg = root ? json_str(json_obj_get(root, "message"), perr) : perr;
        snprintf(err, errsz, "pair: HTTP %ld: %s", r.status, msg ? msg : "error");
      }
      arena_destroy(&a);
    }
  } else {
    /* enrollment: request, then wait for a human to approve it in the admin panel */
    jbuf_t body;
    jb_init(&body);
    jb_puts(&body, "{\"uuid\":");
    jb_json_str(&body, uuid);
    jb_puts(&body, ",\"nonce\":");
    jb_json_str(&body, nonce);
    if (node_name) {
      jb_puts(&body, ",\"name\":");
      jb_json_str(&body, node_name);
    }
    if (cfg.alias_count > 0) {
      jb_puts(&body, ",\"aliases\":[");
      for (int i = 0; i < cfg.alias_count; i++) {
        if (i) jb_puts(&body, ",");
        jb_json_str(&body, cfg.aliases[i]);
      }
      jb_puts(&body, "]");
    }
    jb_puts(&body, ",\"clientVersion\":\"c-dshnc-" CDSHNC_VERSION "\",\"platform\":\"c-dshnc\"}");
    snprintf(url, sizeof(url), "%s/v1/enroll", base);
    resp_t r;
    http_call(&loop, net, "POST", url, body.data, &r);
    jb_free(&body);
    if (r.error[0]) {
      snprintf(err, errsz, "enroll: %s", r.error);
    } else if (r.status != 202) {
      snprintf(err, errsz, "enroll: HTTP %ld", r.status);
    } else {
      printf("enrollment requested; waiting for approval in the admin panel\n");
      printf("server: %s  uuid: %s\n", base, uuid);
      fflush(stdout);
      for (int attempt = 0; attempt < 360; attempt++) {
        snprintf(url, sizeof(url), "%s/v1/enroll/%s?nonce=%s", base, uuid, nonce);
        http_call(&loop, net, "GET", url, NULL, &r);
        if (!r.error[0] && r.status == 200) {
          arena_t a;
          arena_init(&a, 64 * 1024);
          const char *perr = NULL;
          jval_t *root = json_parse(&a, r.body, &perr);
          const char *token = root ? json_str(json_obj_get(root, "token"), NULL) : NULL;
          if (token) {
            save_all(&cfg, base, token, uuid, node_name, nonce, err, errsz);
            if (!err[0]) {
              printf("approved: server=%s\n", base);
              rc = 0;
            }
            arena_destroy(&a);
            break;
          }
          arena_destroy(&a);
        } else if (!r.error[0] && (r.status == 403 || r.status == 404 || r.status == 409 || r.status == 429)) {
          snprintf(err, errsz, "enroll: HTTP %ld", r.status);
          break;
        }
        fflush(stdout);
        uv_sleep(2000);
      }
      if (rc != 0 && !err[0]) snprintf(err, errsz, "enroll: timed out waiting for approval");
    }
  }

  curlu_close(net); /* frees the transport itself when its handles are closed */
  uv_run(&loop, UV_RUN_DEFAULT);
  uv_loop_close(&loop);
  return rc;
}
