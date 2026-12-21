// c-dshnc-gui — a small FLTK control panel for the dsh-nodes client.
//
// It is a separate binary: the daemon never links FLTK or any GUI library.
// `c-dshnc gui` execs this program, and the daemon runs it for a local
// approval request when ask.local.tool.command is "builtin".
//
// Tabs: settings (config.yaml + restart through the control API), autostart
// (systemd user unit / LaunchAgent / HKCU Run), approve (builtin dialog
// switch and a sample dialog).  `--approve` runs the modal approval dialog
// and exits 0 for allow, 1 for deny.

#include <FL/Fl.H>
#include <FL/fl_draw.H>
#include <FL/Fl_Window.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_File_Chooser.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Int_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Output.H>
#include <FL/Fl_Secret_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Spinner.H>
#include <FL/Fl_Text_Buffer.H>
#include <FL/Fl_Text_Display.H>
#include <FL/fl_ask.H>
#include <FL/Enumerations.H>

extern "C" {
#include "arena.h"
#include "config.h"
#include "connect.h"
#include "json.h"
}

#include <curl/curl.h>

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#define mkdir_one(p) _mkdir(p)
#define PATH_SEP '\\'
#else
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
#define mkdir_one(p) mkdir((p), 0700)
#define PATH_SEP '/'
#endif

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#include <algorithm>
#include <functional>
#include <string>
#include <vector>

using std::string;
using std::vector;

static string g_home;
static string g_config_file;
static config_t g_cfg;
static Fl_Output *g_status = NULL;

/* ── small helpers ───────────────────────────────────────────────────── */

static string sfmt(const char *fmt, ...) {
  char buf[2048];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  return string(buf);
}

static bool read_file(const string &path, string &out) {
  FILE *f = fopen(path.c_str(), "rb");
  if (!f) return false;
  char buf[8192];
  size_t n;
  out.clear();
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
  fclose(f);
  return true;
}

static bool write_file_mode(const string &path, const string &data, int mode) {
  string tmp = path + ".tmp";
  FILE *f = fopen(tmp.c_str(), "wb");
  if (!f) return false;
  bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
  if (ok) ok = fclose(f) == 0;
  else fclose(f);
  if (!ok) { remove(tmp.c_str()); return false; }
#ifndef _WIN32
  chmod(tmp.c_str(), (mode_t)mode);
#else
  (void)mode;
#endif
  remove(path.c_str());
  return rename(tmp.c_str(), path.c_str()) == 0;
}

static bool is_dir(const char *p) {
  struct stat st;
  if (!p || !*p) return false;
  if (stat(p, &st) != 0) return false;
  return (st.st_mode & S_IFMT) == S_IFDIR;
}

static void mkdirs(const string &dir) {
  string cur;
  for (size_t i = 0; i < dir.size(); i++) {
    cur.push_back(dir[i]);
    if ((dir[i] == '/' || dir[i] == '\\') && cur.size() > 1) {
      mkdir_one(cur.substr(0, cur.size() - 1).c_str());
    }
  }
  mkdir_one(dir.c_str());
}

static string exe_dir() {
  char buf[2048] = "";
#ifdef _WIN32
  GetModuleFileNameA(NULL, buf, sizeof(buf));
#elif defined(__APPLE__)
  uint32_t sz = sizeof(buf);
  if (_NSGetExecutablePath(buf, &sz) != 0) buf[0] = '\0';
#else
  ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n > 0) buf[n] = '\0';
#endif
  string p(buf);
  size_t pos = p.find_last_of("/\\");
  return pos == string::npos ? string(".") : p.substr(0, pos);
}

static string sibling_bin(const char *name) {
  string d = exe_dir();
  string p = d + PATH_SEP + name;
#ifdef _WIN32
  p += ".exe";
#endif
  return p;
}

static string yaml_quote(const string &s) {
  string out = "\"";
  for (char c : s) {
    if (c == '\\') out += "\\\\";
    else if (c == '"') out += "\\\"";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if (c == '\t') out += "\\t";
    else out.push_back(c);
  }
  out.push_back('"');
  return out;
}

static vector<string> split_lines(const string &text) {
  vector<string> lines;
  string cur;
  for (char c : text) {
    if (c == '\n') { lines.push_back(cur); cur.clear(); }
    else if (c != '\r') cur.push_back(c);
  }
  if (!cur.empty() || lines.empty()) lines.push_back(cur);
  return lines;
}

static string join_lines(const vector<string> &lines) {
  string out;
  for (size_t i = 0; i < lines.size(); i++) {
    out += lines[i];
    out.push_back('\n');
  }
  return out;
}

static bool key_line(const string &line, int indent, const string &key) {
  size_t i = 0;
  while (i < line.size() && i < (size_t)indent && line[i] == ' ') i++;
  if ((int)i != indent) return false;
  if (line.compare(i, key.size(), key) != 0) return false;
  size_t p = i + key.size();
  return p < line.size() && line[p] == ':';
}

/* Set a nested scalar (keys at 2-space indents).  The rest of the file —
   comments and keys this GUI does not know — is left as it was. */
static void yaml_set_path(vector<string> &lines, const vector<string> &path, const string &value,
                          size_t start, size_t end, int depth) {
  int indent = depth * 2;
  const string &key = path[(size_t)depth];
  size_t found = (size_t)-1;
  for (size_t i = start; i < end; i++) {
    if (key_line(lines[i], indent, key)) { found = i; break; }
  }
  if (found != (size_t)-1 && depth == (int)path.size() - 1) {
    lines[found] = string((size_t)indent, ' ') + key + ": " + value;
    return;
  }
  if (found != (size_t)-1) {
    size_t j = found + 1;
    while (j < end) {
      const string &l = lines[j];
      if (l.empty()) { j++; continue; }
      size_t lead = 0;
      while (lead < l.size() && l[lead] == ' ') lead++;
      if (l[lead] == '#' && (int)lead <= indent) break;
      if ((int)lead <= indent) break;
      j++;
    }
    yaml_set_path(lines, path, value, found + 1, j, depth + 1);
    return;
  }
  /* no such key: append the missing chain at the end of this block */
  vector<string> add;
  for (int d = depth; d < (int)path.size(); d++) {
    string l((size_t)(d * 2), ' ');
    l += path[(size_t)d];
    l += ":";
    if (d == (int)path.size() - 1) l += " " + value;
    add.push_back(l);
  }
  lines.insert(lines.begin() + (long)end, add.begin(), add.end());
}

static void yaml_set_scalar(vector<string> &lines, const string &key, const string &value) {
  vector<string> path;
  path.push_back(key);
  yaml_set_path(lines, path, value, 0, lines.size(), 0);
}

static void yaml_set_roots(vector<string> &lines, const vector<string> &roots) {
  size_t at = (size_t)-1;
  for (size_t i = 0; i < lines.size(); i++) {
    if (key_line(lines[i], 0, "roots")) { at = i; break; }
  }
  size_t end = at;
  if (at != (size_t)-1) {
    end = at + 1;
    while (end < lines.size()) {
      const string &l = lines[end];
      if (l.empty()) { end++; continue; }
      size_t lead = 0;
      while (lead < l.size() && l[lead] == ' ') lead++;
      if (lead > 0 && l[lead] == '-') { end++; continue; }
      break;
    }
  }
  vector<string> block;
  block.push_back("roots:");
  for (const string &r : roots) block.push_back("  - " + yaml_quote(r));
  if (at == (size_t)-1) lines.insert(lines.end(), block.begin(), block.end());
  else lines.erase(lines.begin() + (long)at, lines.begin() + (long)end),
       lines.insert(lines.begin() + (long)at, block.begin(), block.end());
}

static void yaml_set_aliases(vector<string> &lines, const vector<string> &aliases) {
  if (aliases.empty()) {
    yaml_set_scalar(lines, "aliases", "[]");
    return;
  }
  size_t at = (size_t)-1;
  for (size_t i = 0; i < lines.size(); i++) {
    if (key_line(lines[i], 0, "aliases")) { at = i; break; }
  }
  size_t end = at;
  if (at != (size_t)-1) {
    end = at + 1;
    while (end < lines.size()) {
      const string &l = lines[end];
      if (l.empty()) { end++; continue; }
      size_t lead = 0;
      while (lead < l.size() && l[lead] == ' ') lead++;
      if (lead > 0 && l[lead] == '-') { end++; continue; }
      break;
    }
  }
  vector<string> block;
  block.push_back("aliases:");
  for (const string &a : aliases) block.push_back("  - " + yaml_quote(a));
  if (at == (size_t)-1) lines.insert(lines.end(), block.begin(), block.end());
  else lines.erase(lines.begin() + (long)at, lines.begin() + (long)end),
       lines.insert(lines.begin() + (long)at, block.begin(), block.end());
}

static string percent_decode(const string &s);

static string trim_copy(const string &s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) b--;
  return s.substr(a, b - a);
}

/* A server field may carry a token inside the URL: ?token=..., #token=...,
   or userinfo (https://TOKEN@host/path).  Extract both and normalise the
   server address (no trailing slash, no /pair or /enroll suffix). */
static void extract_server_token(const string &raw, string &server, string &token) {
  server.clear();
  token.clear();
  string rest = trim_copy(raw);
  if (rest.empty()) return;
  size_t hash = rest.find('#');
  if (hash != string::npos) {
    string frag = rest.substr(hash + 1);
    rest = rest.substr(0, hash);
    if (frag.rfind("token=", 0) == 0) token = percent_decode(frag.substr(6));
  }
  size_t q = rest.find('?');
  if (q != string::npos) {
    string query = rest.substr(q + 1);
    rest = rest.substr(0, q);
    size_t pos = 0;
    while (pos <= query.size()) {
      size_t amp = query.find('&', pos);
      string kv = query.substr(pos, amp == string::npos ? string::npos : amp - pos);
      size_t eq = kv.find('=');
      string k = eq == string::npos ? kv : kv.substr(0, eq);
      string v = eq == string::npos ? "" : kv.substr(eq + 1);
      if (k == "token" || k == "access_token" || k == "t" || k == "node_token") {
        if (token.empty()) token = percent_decode(v);
      }
      if (amp == string::npos) break;
      pos = amp + 1;
    }
  }
  size_t sch = rest.find("://");
  size_t host_start = sch == string::npos ? 0 : sch + 3;
  size_t slash = rest.find('/', host_start);
  string authority = slash == string::npos ? rest.substr(host_start)
                                           : rest.substr(host_start, slash - host_start);
  size_t at = authority.rfind('@');
  if (at != string::npos) {
    string userinfo = authority.substr(0, at);
    string host = authority.substr(at + 1);
    if (token.empty() && !userinfo.empty()) {
      size_t colon = userinfo.find(':');
      token = percent_decode(colon == string::npos ? userinfo : userinfo.substr(colon + 1));
    }
    rest = rest.substr(0, host_start) + host + (slash == string::npos ? "" : rest.substr(slash));
  }
  while (rest.size() > 1 && rest.back() == '/') rest.pop_back();
  if (rest.size() > 5 && rest.compare(rest.size() - 5, 5, "/pair") == 0) {
    rest.resize(rest.size() - 5);
  } else if (rest.size() > 7 && rest.compare(rest.size() - 7, 7, "/enroll") == 0) {
    rest.resize(rest.size() - 7);
  }
  while (rest.size() > 1 && rest.back() == '/') rest.pop_back();
  server = rest;
}

/* ── control API through libcurl ─────────────────────────────────────── */

static size_t curl_write_cb(char *ptr, size_t size, size_t nmemb, void *ud) {
  string *s = (string *)ud;
  s->append(ptr, size * nmemb);
  return size * nmemb;
}

static bool ctl_request(const char *method, const char *path, const string &body,
                        long *status, string &answer, string &err) {
  CURL *h = curl_easy_init();
  if (!h) { err = "curl_easy_init failed"; return false; }
  char url[1400];
  string ctl = g_cfg.control[0] ? g_cfg.control : "";
  if (ctl.rfind("unix:", 0) == 0) {
    snprintf(url, sizeof(url), "http://localhost%s", path);
    curl_easy_setopt(h, CURLOPT_UNIX_SOCKET_PATH, ctl.c_str() + 5);
  } else if (ctl.rfind("tcp:", 0) == 0) {
    snprintf(url, sizeof(url), "http://%s%s", ctl.c_str() + 4, path);
  } else {
    snprintf(url, sizeof(url), "http://localhost%s", path);
  }
  struct curl_slist *hdrs = NULL;
  if (g_cfg.control_token[0]) {
    string a = string("Authorization: Bearer ") + g_cfg.control_token;
    hdrs = curl_slist_append(hdrs, a.c_str());
  }
  if (strcmp(method, "POST") == 0) hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
  curl_easy_setopt(h, CURLOPT_URL, url);
  curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, method);
  curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdrs);
  curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, curl_write_cb);
  curl_easy_setopt(h, CURLOPT_WRITEDATA, &answer);
  curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS, 400L);
  curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, 1500L);
  curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
  if (strcmp(method, "POST") == 0) {
    curl_easy_setopt(h, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, (long)body.size());
  }
  CURLcode rc = curl_easy_perform(h);
  *status = 0;
  if (rc == CURLE_OK) curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, status);
  else err = curl_easy_strerror(rc);
  curl_slist_free_all(hdrs);
  curl_easy_cleanup(h);
  return rc == CURLE_OK;
}

static string g_status_text;

static bool refresh_status_raw() {
  string answer, err;
  long st = 0;
  if (!ctl_request("GET", "/api/status", "", &st, answer, err) || st != 200) {
    g_status_text = "демон не запущен (control API недоступен)";
    if (g_status) g_status->value(g_status_text.c_str());
    return false;
  }
  arena_t a;
  if (!arena_init_plain(&a, 65536)) { g_status_text = "демон: ответ получен"; if (g_status) g_status->value(g_status_text.c_str()); return false; }
  const char *perr = NULL;
  jval_t *v = json_parse(&a, answer.c_str(), &perr);
  if (!v) { arena_destroy(&a); g_status_text = "демон: не разобран ответ"; if (g_status) g_status->value(g_status_text.c_str()); return false; }
  const char *ver = json_str(json_obj_get(v, "version"), "?");
  int pid = json_num(json_obj_get(v, "pid"), 0);
  const char *srv = json_str(json_obj_get(v, "server"), "-");
  bool online = json_bool(json_obj_get(v, "wsConnected"), 0) != 0;
  int announced = json_bool(json_obj_get(v, "announced"), 0);
  int node = json_num(json_obj_get(v, "nodeId"), 0);
  int epoch = json_num(json_obj_get(v, "epoch"), 0);
  string s = sfmt("демон: pid=%d, c-dshnc %s · %s · %s", pid, ver, srv,
                  online ? "online" : (announced ? "websocket offline" : "не подключён"));
  if (node) s += sfmt(" · node=%d", node);
  s += sfmt(" · epoch=%d", epoch);
  g_status_text = s;
  if (g_status) g_status->value(g_status_text.c_str());
  arena_destroy(&a);
  return true;
}

/* ── config save / credentials ───────────────────────────────────────── */

static bool write_credentials_token(const string &server, const string &token, string &err) {
  string path = string(g_cfg.credentials_path);
  string text;
  read_file(path, text);
  vector<string> lines = text.empty() ? vector<string>() : split_lines(text);
  bool replaced = false;
  for (size_t i = 0; i < lines.size(); i++) {
    if (lines[i].find("- url:") == string::npos) continue;
    if (lines[i].find(server) == string::npos) continue;
    for (size_t j = i + 1; j < lines.size(); j++) {
      if (lines[j].find("- url:") != string::npos) break;
      string t = lines[j];
      size_t k = t.find("token:");
      if (k != string::npos) {
        size_t lead = t.find_first_not_of(' ');
        lines[j] = string(lead == string::npos ? 0 : lead, ' ') + "token: " + yaml_quote(token);
        replaced = true;
        break;
      }
    }
    if (replaced) break;
  }
  if (!replaced) {
    while (!lines.empty() && lines.back().empty()) lines.pop_back();
    if (lines.empty()) lines.push_back("servers:");
    lines.push_back("  - url: " + yaml_quote(server));
    lines.push_back("    token: " + yaml_quote(token));
  }
  if (!write_file_mode(path, join_lines(lines), 0600)) {
    err = "cannot write credentials";
    return false;
  }
  return true;
}

static string g_root_edit_msg;

/* ── widgets ─────────────────────────────────────────────────────────── */

struct Ui {
  Fl_Window *win = NULL;
  Fl_Tabs *tabs = NULL;
  Fl_Input *name = NULL, *workdir = NULL, *arena_file = NULL;
  Fl_Input *server = NULL;
  Fl_Output *id = NULL;
  Fl_Multiline_Input *aliases = NULL;
  Fl_Secret_Input *token = NULL;
  Fl_Output *token_state = NULL;
  Fl_Hold_Browser *roots = NULL;
  Fl_Choice *maxc = NULL, *basec = NULL, *approver = NULL;
  Fl_Input *approver_node = NULL;
  Fl_Input *arena_bytes = NULL, *ping = NULL, *ping_factor = NULL;
  Fl_Spinner *max_conc = NULL;
  Fl_Input *sig_int = NULL, *sig_term = NULL;
  Fl_Hold_Browser *approvals = NULL;
  Fl_Output *approvals_path_out = NULL;
  Fl_Choice *approval_mode = NULL;
  Fl_Box *ext_lbl = NULL;
  Fl_Input *ext_cmd = NULL;
  Fl_Choice *ext_presets = NULL;
  Fl_Input *ttl = NULL;
  Fl_Check_Button *autostart = NULL;
  Fl_Choice *autostart_kind = NULL;
  Fl_Output *autostart_info = NULL;
  Fl_Button *save = NULL;
  Fl_Button *save_restart = NULL;
  Fl_Button *reload_btn = NULL;
  Fl_Button *exit_btn = NULL;
  Fl_Button *refresh_top = NULL;
  Fl_Box *busy = NULL;
  Fl_Text_Buffer *log_buf = NULL;
  Fl_Text_Display *log_view = NULL;
  bool busy_on = false;
  int busy_frames = 0;
  string busy_text;
  vector<string> roots_model;
} g_ui;

/* ── the GUI log: a four-line read-only text area outside the tabs ───── */

static void gui_log(const string &text) {
  if (!g_ui.log_buf) return;
  time_t t = time(NULL);
  struct tm tmv;
#ifdef _WIN32
  localtime_s(&tmv, &t);
#else
  localtime_r(&t, &tmv);
#endif
  char ts[16];
  strftime(ts, sizeof(ts), "%H:%M:%S", &tmv);
  string line = string("[") + ts + "] " + text + "\n";
  g_ui.log_buf->append(line.c_str());
  if (g_ui.log_view) {
    g_ui.log_view->insert_position(g_ui.log_buf->length());
    g_ui.log_view->show_insert_position();
  }
}

static void set_msg(const string &text) { gui_log(text); }

static int g_daemon_up = -1;

static bool refresh_status_label() {
  bool up = refresh_status_raw();
  if (up != (g_daemon_up == 1)) {
    gui_log(g_status_text.empty() ? string(up ? "демон запущен" : "демон не запущен") : g_status_text);
  }
  g_daemon_up = up ? 1 : 0;
  if (g_ui.save_restart) {
    if (up) g_ui.save_restart->activate();
    else g_ui.save_restart->deactivate();
  }
  return up;
}

/* ── busy indicator: disable the form and spin while something long runs ── */

static const char *kBusySpin = "|/-\\";

static void busy_tick(void *) {
  if (!g_ui.busy_on || !g_ui.busy) return;
  g_ui.busy_frames++;
  string s = sfmt("%s %c", g_ui.busy_text.c_str(), kBusySpin[g_ui.busy_frames % 4]);
  g_ui.busy->copy_label(s.c_str());
  Fl::repeat_timeout(0.12, busy_tick, NULL);
}

static void start_busy(const string &text) {
  if (g_ui.busy_on) return;
  g_ui.busy_on = true;
  g_ui.busy_text = text;
  g_ui.busy_frames = 0;
  if (g_ui.tabs) g_ui.tabs->deactivate();
  if (g_ui.save) g_ui.save->deactivate();
  if (g_ui.save_restart) g_ui.save_restart->deactivate();
  if (g_ui.reload_btn) g_ui.reload_btn->deactivate();
  if (g_ui.exit_btn) g_ui.exit_btn->deactivate();
  if (g_ui.refresh_top) g_ui.refresh_top->deactivate();
  if (g_ui.busy) {
    g_ui.busy->copy_label((text + " |").c_str());
    g_ui.busy->show();
  }
  Fl::add_timeout(0.12, busy_tick, NULL);
  Fl::check();
}

static void stop_busy() {
  if (!g_ui.busy_on) return;
  g_ui.busy_on = false;
  g_ui.busy_text.clear();
  if (g_ui.busy) g_ui.busy->hide();
  if (g_ui.tabs) g_ui.tabs->activate();
  if (g_ui.save) g_ui.save->activate();
  if (g_ui.reload_btn) g_ui.reload_btn->activate();
  if (g_ui.exit_btn) g_ui.exit_btn->activate();
  if (g_ui.refresh_top) g_ui.refresh_top->activate();
  if (g_ui.save_restart) {
    if (g_daemon_up == 1) g_ui.save_restart->activate();
    else g_ui.save_restart->deactivate();
  }
  Fl::flush();
  if (g_ui.win) g_ui.win->redraw();
}

/* ── roots browser with drag-and-drop ────────────────────────────────── */

static void add_root_path(const string &raw) {
  string p = raw;
  while (!p.empty() && (p.back() == '\r' || p.back() == '\n' || p.back() == ' ' || p.back() == '\t')) p.pop_back();
  while (!p.empty() && (p.front() == ' ' || p.front() == '\t')) p.erase(p.begin());
  if (p.empty()) return;
  if (g_ui.roots_model.size() >= CDSHNC_MAX_ROOTS) { set_msg("слишком много roots (максимум 16)"); return; }
  for (const string &r : g_ui.roots_model) if (r == p) return;
  g_ui.roots_model.push_back(p);
  g_ui.roots->add(p.c_str());
}

static string percent_decode(const string &s) {
  string out;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '%' && i + 2 < s.size() && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
      char hex[3] = { s[i + 1], s[i + 2], 0 };
      out.push_back((char)strtol(hex, NULL, 16));
      i += 2;
    } else out.push_back(s[i]);
  }
  return out;
}

static void dnd_add_text(const char *text) {
  if (!text) return;
  string t(text);
  size_t pos = 0;
  while (pos <= t.size()) {
    size_t nl = t.find('\n', pos);
    string line = t.substr(pos, nl == string::npos ? string::npos : nl - pos);
    pos = nl == string::npos ? t.size() + 1 : nl + 1;
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    if (line.rfind("file://", 0) == 0) line = percent_decode(line.substr(7));
    if (line.empty()) continue;
    if (is_dir(line.c_str())) add_root_path(line);
  }
}

struct RootsBrowser : Fl_Hold_Browser {
  RootsBrowser(int x, int y, int w, int h) : Fl_Hold_Browser(x, y, w, h) {}
  int handle(int e) override {
    if (e == FL_DND_ENTER || e == FL_DND_DRAG || e == FL_DND_RELEASE || e == FL_DND_LEAVE) return 1;
    if (e == FL_PASTE) {
      dnd_add_text(Fl::event_text());
      return 1;
    }
    return Fl_Hold_Browser::handle(e);
  }
};

static void roots_sync() {
  g_ui.roots->clear();
  for (const string &r : g_ui.roots_model) g_ui.roots->add(r.c_str());
}

/* ── autostart: per-OS methods, chosen in the select ─────────────────── */

static bool run_quiet(const string &cmd) {
  return system((cmd + " >/dev/null 2>&1").c_str()) == 0;
}

/* systemctl may hang on a dead bus: never let the GUI wait without a limit. */
static bool run_quiet_t(const string &cmd) {
  static int has_timeout = -1;
  if (has_timeout < 0) has_timeout = run_quiet("command -v timeout") ? 1 : 0;
  return run_quiet(has_timeout ? "timeout 2 " + cmd : cmd);
}

static bool file_exists(const string &p) {
  struct stat st;
  return stat(p.c_str(), &st) == 0;
}

static string home_dir() {
  const char *h = getenv("HOME");
#ifdef _WIN32
  if (!h || !*h) h = getenv("USERPROFILE");
#endif
  return string(h && *h ? h : ".");
}

static string node_bin_path() {
  return sibling_bin("c-dshnc");
}

#if !defined(_WIN32) && !defined(__APPLE__)
static string linux_user_unit_name() {
  string dir = home_dir() + "/.config/systemd/user/";
  if (file_exists(dir + "dshnc.service")) return "dshnc.service";
  if (file_exists(dir + "c-dshnc.service")) return "c-dshnc.service";
  return "c-dshnc.service";
}

static string systemd_unit_text() {
  return "[Unit]\n"
         "Description=c-dshnc node client\n"
         "After=network.target\n\n"
         "[Service]\n"
         "ExecStart=" + node_bin_path() + "\n"
         "Restart=always\n"
         "RestartSec=5\n\n"
         "[Install]\n"
         "WantedBy=default.target\n";
}

static string xdg_desktop_path() {
  return home_dir() + "/.config/autostart/c-dshnc.desktop";
}

static int autostart_count() { return 4; }
static const char *autostart_label(int i) {
  static const char *labels[] = { "systemd --user", "systemd (system)", "XDG (KDE)", "XDG (GNOME)" };
  return labels[i >= 0 && i < 4 ? i : 0];
}

static string autostart_kind_info(int i) {
  if (i == 1) return "systemd (system) · /etc/systemd/system/c-dshnc.service";
  if (i == 2) return "XDG autostart (KDE) · " + xdg_desktop_path();
  if (i == 3) return "XDG autostart (GNOME) · " + xdg_desktop_path();
  return "systemd --user · " + home_dir() + "/.config/systemd/user/" + linux_user_unit_name();
}

static bool autostart_kind_enabled(int i) {
  if (i == 0) return run_quiet_t("systemctl --user is-enabled " + linux_user_unit_name());
  if (i == 1) return run_quiet_t("systemctl is-enabled c-dshnc.service");
  if (i == 2 || i == 3) {
    string text;
    if (!read_file(xdg_desktop_path(), text)) return false;
    bool kde = text.find("OnlyShowIn=KDE;") != string::npos;
    bool gnome = text.find("OnlyShowIn=GNOME;") != string::npos;
    if (i == 2) return kde || (!kde && !gnome);
    return gnome;
  }
  return false;
}

static bool autostart_kind_apply(int i, bool enable, string &err) {
  if (i == 0) {
    string unit = linux_user_unit_name();
    string dir = home_dir() + "/.config/systemd/user";
    string path = dir + "/" + unit;
    if (enable) {
      if (!file_exists(path)) {
        mkdirs(dir);
        if (!write_file_mode(path, systemd_unit_text(), 0600)) {
          err = "не удалось записать " + path;
          return false;
        }
      }
      if (!run_quiet_t("systemctl --user daemon-reload")) { err = "systemctl --user daemon-reload не сработал"; return false; }
      if (!run_quiet_t("systemctl --user enable " + unit)) { err = "systemctl --user enable не сработал"; return false; }
    } else {
      if (!run_quiet_t("systemctl --user disable " + unit)) { err = "systemctl --user disable не сработал"; return false; }
    }
    return true;
  }
  if (i == 1) {
    if (!run_quiet("command -v pkexec")) {
      err = "нужен pkexec (PolicyKit) для системного автозапуска";
      return false;
    }
    if (enable) {
      string dir = home_dir() + "/.cache/c-dshnc-gui";
      mkdirs(dir);
      string tmp = dir + "/c-dshnc.service";
      if (!write_file_mode(tmp, systemd_unit_text(), 0600)) { err = "не удалось записать временный юнит"; return false; }
      string cmd = "pkexec sh -c 'install -m 0644 \"$1\" /etc/systemd/system/c-dshnc.service && "
                   "systemctl daemon-reload && systemctl enable c-dshnc.service' sh '" + tmp + "' >/dev/null 2>&1";
      if (system(cmd.c_str()) != 0) {
        err = "системный юнит не включён (нужен root/polkit)";
        return false;
      }
    } else {
      if (system("pkexec systemctl disable c-dshnc.service >/dev/null 2>&1") != 0) {
        err = "не удалось выключить системный юнит";
        return false;
      }
    }
    return true;
  }
  if (i == 2 || i == 3) {
    string path = xdg_desktop_path();
    if (enable) {
      string dir = path.substr(0, path.find_last_of('/'));
      mkdirs(dir);
      const char *desktop = (i == 2) ? "KDE" : "GNOME";
      string text = "[Desktop Entry]\n"
                    "Type=Application\n"
                    "Name=c-dshnc\n"
                    "Comment=dsh-nodes node client\n"
                    "Exec=" + node_bin_path() + "\n"
                    "Terminal=false\n"
                    "OnlyShowIn=" + desktop + ";\n";
      if (!write_file_mode(path, text, 0600)) { err = "не удалось записать " + path; return false; }
    } else {
      remove(path.c_str());
    }
    return true;
  }
  err = "неизвестный способ автозапуска";
  return false;
}
#elif defined(__APPLE__)
static const char *kMacLabel = "ru.uvw.c-dshnc";
static string mac_plist_path() {
  return home_dir() + "/Library/LaunchAgents/" + kMacLabel + ".plist";
}
static int autostart_count() { return 1; }
static const char *autostart_label(int) { return "LaunchAgent"; }
static string autostart_kind_info(int) { return "LaunchAgent · " + mac_plist_path(); }
static bool autostart_kind_enabled(int) {
  return system(("launchctl print gui/$(id -u)/" + string(kMacLabel) + " >/dev/null 2>&1").c_str()) == 0;
}
static bool autostart_kind_apply(int, bool enable, string &err) {
  string path = mac_plist_path();
  if (enable) {
    string dir = path.substr(0, path.find_last_of('/'));
    mkdirs(dir);
    string text = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
      "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
      "<plist version=\"1.0\"><dict>\n"
      "  <key>Label</key><string>" + string(kMacLabel) + "</string>\n"
      "  <key>ProgramArguments</key><array><string>" + node_bin_path() + "</string></array>\n"
      "  <key>RunAtLoad</key><true/>\n"
      "  <key>KeepAlive</key><true/>\n"
      "</dict></plist>\n";
    if (!write_file_mode(path, text, 0600)) { err = "не удалось записать " + path; return false; }
    if (system(("launchctl bootstrap gui/$(id -u) '" + path + "' >/dev/null 2>&1").c_str()) != 0) {
      err = "launchctl bootstrap не сработал";
      return false;
    }
  } else {
    system(("launchctl bootout gui/$(id -u)/" + string(kMacLabel) + " >/dev/null 2>&1").c_str());
  }
  return true;
}
#else
static const char *kWinRunKey = "Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const char *kWinValue = "c-dshnc";
static int autostart_count() { return 1; }
static const char *autostart_label(int) { return "HKCU Run"; }
static string autostart_kind_info(int) { return "HKCU\\...\\Run · " + string(kWinValue); }
static bool autostart_kind_enabled(int) {
  HKEY k;
  if (RegOpenKeyExA(HKEY_CURRENT_USER, kWinRunKey, 0, KEY_READ, &k) != ERROR_SUCCESS) return false;
  bool yes = RegQueryValueExA(k, kWinValue, NULL, NULL, NULL, NULL) == ERROR_SUCCESS;
  RegCloseKey(k);
  return yes;
}
static bool autostart_kind_apply(int, bool enable, string &err) {
  HKEY k;
  if (RegCreateKeyExA(HKEY_CURRENT_USER, kWinRunKey, 0, NULL, 0, KEY_SET_VALUE, NULL, &k, NULL) != ERROR_SUCCESS) {
    err = "не удалось открыть ключ автозапуска Windows";
    return false;
  }
  bool ok;
  if (enable) {
    string cmd = "\"" + node_bin_path() + "\"";
    ok = RegSetValueExA(k, kWinValue, 0, REG_SZ, (const BYTE *)cmd.c_str(), (DWORD)(cmd.size() + 1)) == ERROR_SUCCESS;
  } else {
    ok = RegDeleteValueA(k, kWinValue) == ERROR_SUCCESS;
  }
  RegCloseKey(k);
  if (!ok) err = "не удалось изменить ключ автозапуска";
  return ok;
}
#endif

static void update_autostart_label(bool initial) {
  int active = -1;
  for (int i = 0; i < autostart_count(); i++) {
    if (autostart_kind_enabled(i)) { active = i; break; }
  }
  if (g_ui.autostart_kind) {
    if (initial || active >= 0) g_ui.autostart_kind->value(active >= 0 ? active : 0);
  }
  if (g_ui.autostart) g_ui.autostart->value(active >= 0 ? 1 : 0);
  if (g_ui.autostart_info) {
    int sel = g_ui.autostart_kind ? g_ui.autostart_kind->value() : 0;
    string info = autostart_kind_info(sel) + " · " + (active >= 0 ? "включён" : "выключен");
    g_ui.autostart_info->value(info.c_str());
  }
}

/* Turn off all other methods and set the selected one; safe to run in a child
   process (no FLTK calls here). */
static bool apply_autostart_sync(bool want, int sel, string &err) {
  if (want) {
    for (int i = 0; i < autostart_count(); i++) {
      if (i == sel) continue;
      if (autostart_kind_enabled(i)) {
        string ignored;
        autostart_kind_apply(i, false, ignored);
      }
    }
    if (!autostart_kind_enabled(sel)) return autostart_kind_apply(sel, true, err);
    return true;
  }
  bool ok = true;
  for (int i = 0; i < autostart_count(); i++) {
    if (autostart_kind_enabled(i)) {
      string e;
      if (!autostart_kind_apply(i, false, e)) { ok = false; err = e; }
    }
  }
  return ok;
}

/* ── saved approvals: allow without a dialog for a session or a turn ──── */

static string approvals_file_path() {
  return string(g_cfg.home) + "/c-dshnc.approvals";
}

static vector<string> approvals_load() {
  vector<string> out;
  string text;
  if (!read_file(approvals_file_path(), text)) return out;
  size_t pos = 0;
  while (pos < text.size()) {
    size_t nl = text.find('\n', pos);
    string line = trim_copy(text.substr(pos, nl == string::npos ? string::npos : nl - pos));
    pos = nl == string::npos ? text.size() : nl + 1;
    if (line.empty() || line[0] == '#') continue;
    bool dup = false;
    for (const string &e : out) if (e == line) { dup = true; break; }
    if (!dup) out.push_back(line);
  }
  return out;
}

static bool approvals_write(const vector<string> &list) {
  string text;
  for (const string &e : list) { text += e; text += '\n'; }
  mkdirs(string(g_cfg.home));
  return write_file_mode(approvals_file_path(), text, 0600);
}

static bool approvals_has(const string &key) {
  if (key.empty()) return false;
  vector<string> list = approvals_load();
  for (const string &e : list) if (e == key) return true;
  return false;
}

static bool approvals_add(const string &raw) {
  string key = trim_copy(raw);
  if (key.empty() || key.find('\n') != string::npos || key.find('\r') != string::npos) return false;
  vector<string> list = approvals_load();
  for (const string &e : list) if (e == key) return true;
  list.push_back(key);
  return approvals_write(list);
}

static bool turn_number_parse(const string &raw, long long &out) {
  string t = trim_copy(raw);
  if (t.empty()) return false;
  errno = 0;
  char *end = NULL;
  long long v = strtoll(t.c_str(), &end, 10);
  if (errno != 0 || !end || *end != '\0') return false;
  out = v;
  return true;
}

/* Lazy garbage collector: at the start of a dialog we know the current turn
   number, so turn grants of this session that are older than it can go. */
static void approvals_prune_turns(const string &session, const string &current_turn) {
  if (session.empty() || current_turn.empty()) return;
  long long cur = 0;
  if (!turn_number_parse(current_turn, cur)) return;
  vector<string> list = approvals_load();
  vector<string> keep;
  bool changed = false;
  string prefix = session + "#";
  for (const string &e : list) {
    if (e.compare(0, prefix.size(), prefix) == 0) {
      long long v = 0;
      if (turn_number_parse(e.substr(prefix.size()), v) && v < cur) {
        changed = true;
        continue;
      }
    }
    keep.push_back(e);
  }
  if (changed) approvals_write(keep);
}

/* ── approval dialog ─────────────────────────────────────────────────── */

struct ApproveCtx {
  Fl_Window *win = NULL;
  int decision = 1; /* 1 = deny */
  int remaining = 0;
  Fl_Box *countdown = NULL;
  bool timed_out = false;
  string session_key;
  string turn_key;
  Fl_Check_Button *chk_session = NULL;
  Fl_Check_Button *chk_turn = NULL;
};

static void approve_done(ApproveCtx *c, int allow) {
  c->decision = allow ? 0 : 1;
  if (c->win) c->win->hide();
}

static void approve_timer(void *ud) {
  ApproveCtx *c = (ApproveCtx *)ud;
  if (!c->win || !c->win->shown()) return;
  if (c->remaining <= 0) {
    c->timed_out = true;
    approve_done(c, 0);
    return;
  }
  c->remaining--;
  char buf[64];
  if (c->countdown) {
    snprintf(buf, sizeof(buf), "осталось %d с", c->remaining);
    c->countdown->copy_label(buf);
  }
  Fl::repeat_timeout(1.0, approve_timer, ud);
}

static void approve_allow_cb(Fl_Widget *, void *ud) {
  ApproveCtx *c = (ApproveCtx *)ud;
  // Remembering is only about allowing: a denied answer never writes a grant.
  if (c->chk_session && c->chk_session->value() && !c->session_key.empty()) {
    approvals_add(c->session_key);
  } else if (c->chk_turn && c->chk_turn->value() && !c->turn_key.empty()) {
    approvals_add(c->turn_key);
  }
  approve_done(c, 1);
}
static void approve_deny_cb(Fl_Widget *, void *ud) { approve_done((ApproveCtx *)ud, 0); }
static void approve_close_cb(Fl_Widget *, void *ud) { approve_done((ApproveCtx *)ud, 0); }

static void cb_remember_session(Fl_Widget *w, void *) {
  Fl_Check_Button *chk = (Fl_Check_Button *)w;
  if (!chk->value()) return;
  string msg = "Вы уверены, что на все последующие запросы повышения уровня доступа\n"
               "будет автоматически проставлен утвердительный ответ?\n\n"
               "Отменить выбор можно будет, запустив c-dshnc-gui во вкладке «Подтверждения»,\n"
               "либо удалив файл " + approvals_file_path() + ".";
  // fl_choice lays out its buttons right-to-left: b0 is the rightmost one.
  int r = fl_choice(msg.c_str(), "Нет", "Да", NULL);
  if (r != 1) chk->value(0);
}

static void cb_session_suffix(Fl_Widget *, void *ud) {
  Fl_Check_Button *chk = (Fl_Check_Button *)ud;
  if (!chk) return;
  chk->value(chk->value() ? 0 : 1);
  if (chk->value()) cb_remember_session(chk, NULL);
}

static int run_approve_dialog(const string &payload, int ttl_override) {
  string prompt, details, title = "Запрос разрешения", mode, id, session, for_name, about;
  string hidden_session, hidden_turn, hidden_title;
  int for_node = 0;
  bool have_json = false;
  if (!payload.empty() && payload[0] == '{') {
    arena_t a;
    if (arena_init_plain(&a, 131072)) {
      const char *perr = NULL;
      jval_t *v = json_parse(&a, payload.c_str(), &perr);
      if (v) {
        have_json = true;
        prompt = json_str(json_obj_get(v, "text"), "");
        mode = json_str(json_obj_get(v, "mode"), "");
        id = json_str(json_obj_get(v, "id"), "");
        session = json_str(json_obj_get(v, "session"), "");
        about = json_str(json_obj_get(v, "about"), "");
        jval_t *f = json_obj_get(v, "for");
        if (f) {
          for_name = json_str(json_obj_get(f, "name"), "");
          for_node = json_num(json_obj_get(f, "node"), 0);
        }
        jval_t *q = json_obj_get(v, "question");
        if (q) {
          const char *rc = json_str(json_obj_get(q, "rootCallId"), "");
          const char *ci = json_str(json_obj_get(q, "callId"), "");
          if (*rc || *ci) details += sfmt("вопрос: %s / %s\n", rc, ci);
        }
        jval_t *h = json_obj_get(v, "hidden");
        if (h && h->type == J_OBJ) {
          hidden_session = json_str(json_obj_get(h, "session"), "");
          hidden_title = json_str(json_obj_get(h, "sessionTitle"), "");
          const jval_t *turnv = json_obj_get(h, "turn");
          if (turnv && turnv->type == J_STR) hidden_turn = turnv->str ? turnv->str : "";
          else if (turnv && turnv->type == J_NUM) hidden_turn = sfmt("%ld", (long)turnv->num);
        }
      }
      arena_destroy(&a);
    }
  }
  if (!have_json) prompt = payload;
  if (prompt.empty()) prompt = "(текст запроса не задан)";
  details += sfmt("режим: %s\n", mode.empty() ? "?" : mode.c_str());
  if (!id.empty()) details += sfmt("id: %s\n", id.c_str());
  string sess_key_src = hidden_session.empty() ? session : hidden_session;
  if (!sess_key_src.empty()) {
    if (!hidden_title.empty()) details += sfmt("сессия: %s (%s)\n", hidden_title.c_str(), sess_key_src.c_str());
    else details += sfmt("сессия: %s\n", sess_key_src.c_str());
  }
  if (!hidden_turn.empty()) details += sfmt("ход: %s\n", hidden_turn.c_str());
  if (!for_name.empty() && for_node) details += sfmt("для: %s (node %d)\n", for_name.c_str(), for_node);
  else if (!for_name.empty()) details += sfmt("для: %s\n", for_name.c_str());
  else if (for_node) details += sfmt("для: node %d\n", for_node);
  if (!about.empty()) details += sfmt("о: %s\n", about.c_str());
  if (details.empty()) details = "дополнительных данных нет";

  int ttl = ttl_override;
  if (ttl <= 0) {
    const char *e = getenv("DSHNC_APPROVAL_TIMEOUT");
    if (e && *e) ttl = atoi(e);
  }

  string session_key, turn_key;
  if (!sess_key_src.empty() && sess_key_src.find('\n') == string::npos && sess_key_src.find('\r') == string::npos) {
    session_key = trim_copy(sess_key_src);
  }
  if (!session_key.empty() && !hidden_turn.empty() && hidden_turn.find('\n') == string::npos &&
      hidden_turn.find('\r') == string::npos) {
    turn_key = session_key + "#" + trim_copy(hidden_turn);
  }
  // Drop older turn grants of this session before looking anything up.
  if (!session_key.empty()) approvals_prune_turns(session_key, trim_copy(hidden_turn));
  // A remembered grant answers allow at once, without opening the dialog.
  if (!session_key.empty() && approvals_has(session_key)) return 0;
  if (!turn_key.empty() && approvals_has(turn_key)) return 0;

  ApproveCtx ctx;
  ctx.remaining = ttl;
  ctx.session_key = session_key;
  ctx.turn_key = turn_key;
  int W = 620, H = 520;
  Fl_Window win(W, H, title.c_str());
  ctx.win = &win;
  win.callback(approve_close_cb, &ctx);

  Fl_Box head(20, 16, W - 40, 32, "Запрос разрешения");
  head.labelfont(FL_BOLD);
  head.labelsize(20);
  head.align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);

  Fl_Text_Buffer qbuf, dbuf;
  qbuf.text(prompt.c_str());
  dbuf.text(details.c_str());

  Fl_Text_Display qview(20, 56, W - 40, 150);
  qview.buffer(qbuf);
  qview.wrap_mode(Fl_Text_Display::WRAP_AT_BOUNDS, 0);

  Fl_Box dlbl(20, 212, W - 40, 20, "Детали");
  dlbl.labelsize(12);
  dlbl.align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);

  Fl_Text_Display dview(20, 234, W - 40, 130);
  dview.buffer(dbuf);
  dview.wrap_mode(Fl_Text_Display::WRAP_AT_BOUNDS, 0);

  Fl_Check_Button chk_session(20, 372, 170, 24, "Запомнить решение");
  fl_font(FL_HELVETICA, FL_NORMAL_SIZE);
  int prefix_w = (int)fl_width("Запомнить решение");
  Fl_Box sess_suffix(20 + 22 + prefix_w, 372, 240, 24, "для сессии");
  sess_suffix.labelfont(FL_BOLD);
  sess_suffix.align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
  sess_suffix.callback(cb_session_suffix, &chk_session);
  Fl_Check_Button chk_turn(20, 398, 460, 24, "Запомнить решение для текущего хода");
  ctx.chk_session = &chk_session;
  ctx.chk_turn = &chk_turn;
  chk_session.callback(cb_remember_session, NULL);
  if (session_key.empty()) chk_session.deactivate();
  if (turn_key.empty()) chk_turn.deactivate();

  Fl_Box countdown(20, 430, 220, 24, "");
  ctx.countdown = &countdown;
  if (ttl > 0) {
    char buf[64];
    snprintf(buf, sizeof(buf), "осталось %d с", ttl);
    countdown.copy_label(buf);
  }

  Fl_Button deny(20, 466, 130, 36, "Отклонить");
  Fl_Button allow(W - 170, 466, 150, 36, "Разрешить");
  allow.callback(approve_allow_cb, &ctx);
  deny.callback(approve_deny_cb, &ctx);
  allow.shortcut(FL_Enter);
  deny.shortcut(FL_Escape);
  win.end();
  win.set_modal();
  {
    int sx = 0, sy = 0, sw = 0, sh = 0;
    Fl::screen_work_area(sx, sy, sw, sh);
    int px = sx + (sw > W ? (sw - W) / 2 : 0);
    int py = sy + (sh > H ? (sh - H) / 2 : 0);
    win.position(px, py);
  }
  win.show();
  if (ttl > 0) Fl::add_timeout(1.0, approve_timer, &ctx);
  while (win.shown()) Fl::wait(0.2);
  Fl::remove_timeout(approve_timer, &ctx);
  return ctx.decision;
}

/* ── settings: read into widgets and save back ───────────────────────── */

static const char *kModeVals[] = { "ro", "rw", "full" };
static const char *kModeLabels[] = { "только чтение", "чтение и запись", "полный доступ" };
static const char *kApproverVals[] = { "none", "local", "server", "dsh-node" };
static const char *kApproverLabels[] = { "нет", "локально", "через DSH", "на другом узле" };

static void choice_set_values(Fl_Choice *c, const char **vals, int count, const char *current) {
  if (!c) return;
  int pick = 0;
  for (int i = 0; i < count; i++) {
    if (current && strcmp(vals[i], current) == 0) { pick = i; break; }
  }
  c->value(pick);
}

static const char *choice_value(Fl_Choice *c, const char **vals, int count) {
  if (!c) return vals[0];
  int v = c->value();
  if (v < 0 || v >= count) v = 0;
  return vals[v];
}

static void approvals_refresh_ui() {
  if (g_ui.approvals_path_out) g_ui.approvals_path_out->value(approvals_file_path().c_str());
  if (!g_ui.approvals) return;
  g_ui.approvals->clear();
  vector<string> list = approvals_load();
  for (const string &e : list) g_ui.approvals->add(e.c_str());
}

static void cb_approvals_refresh(Fl_Widget *, void *) {
  approvals_refresh_ui();
  gui_log("список сохранённых подтверждений обновлён");
}

static void cb_approvals_remove(Fl_Widget *, void *) {
  if (!g_ui.approvals) return;
  int v = g_ui.approvals->value();
  if (v < 1) { gui_log("выберите запись для удаления"); return; }
  vector<string> list = approvals_load();
  if ((size_t)v > list.size()) { approvals_refresh_ui(); return; }
  string key = list[(size_t)v - 1];
  list.erase(list.begin() + (v - 1));
  if (!approvals_write(list)) { gui_log("не удалось записать файл сохранённых подтверждений"); return; }
  approvals_refresh_ui();
  gui_log("подтверждение удалено: " + key);
}

static void cb_approvals_clear(Fl_Widget *, void *) {
  if (!approvals_write({})) { gui_log("не удалось очистить файл сохранённых подтверждений"); return; }
  approvals_refresh_ui();
  gui_log("все сохранённые подтверждения удалены");
}

static void update_token_state() {
  if (g_ui.token_state) g_ui.token_state->value(g_cfg.token[0] ? "сохранён" : "отсутствует");
}

static const char *kExtPresetCmds[] = {
  NULL,
  "zenity --question --width=500 --title=dsh-nodes --text=\"%s\"",
  "zenity --text-info --width=600 --height=300 --title=dsh-nodes",
  "kdialog --title dsh-nodes --yesno \"%s\"",
  "kdialog --title dsh-nodes --textbox /dev/stdin 600 300",
};

static void update_approval_visibility() {
  if (!g_ui.approval_mode) return;
  bool ext = g_ui.approval_mode->value() == 1;
  if (g_ui.ext_lbl) { if (ext) g_ui.ext_lbl->show(); else g_ui.ext_lbl->hide(); }
  if (g_ui.ext_cmd) { if (ext) g_ui.ext_cmd->show(); else g_ui.ext_cmd->hide(); }
  if (g_ui.ext_presets) { if (ext) g_ui.ext_presets->show(); else g_ui.ext_presets->hide(); }
  if (g_ui.win) g_ui.win->redraw();
}

static void cb_ext_preset(Fl_Widget *, void *) {
  int v = g_ui.ext_presets ? g_ui.ext_presets->value() : 0;
  if (!g_ui.ext_cmd) return;
  if (v >= 1 && v < (int)(sizeof(kExtPresetCmds) / sizeof(kExtPresetCmds[0])) && kExtPresetCmds[v]) {
    g_ui.ext_cmd->value(kExtPresetCmds[v]);
    gui_log(string("пример команды подставлен: ") + g_ui.ext_presets->text(v));
  }
  if (g_ui.ext_presets) g_ui.ext_presets->value(0);
}

static void fill_settings() {
  g_ui.name->value(g_cfg.name);
  g_ui.server->value(g_cfg.server);
  g_ui.id->value(g_cfg.id[0] ? g_cfg.id : "(не задан)");
  if (g_ui.aliases) {
    string joined;
    for (int i = 0; i < g_cfg.alias_count; i++) {
      if (i) joined += "\n";
      joined += g_cfg.aliases[i];
    }
    g_ui.aliases->value(joined.c_str());
  }
  if (g_ui.token) g_ui.token->value("");
  update_token_state();
  g_ui.workdir->value(g_cfg.workdir);
  g_ui.roots_model.clear();
  for (int i = 0; i < g_cfg.root_count; i++) g_ui.roots_model.push_back(g_cfg.roots[i]);
  roots_sync();
  choice_set_values(g_ui.maxc, kModeVals, 3, g_cfg.max[0] ? g_cfg.max : "rw");
  choice_set_values(g_ui.basec, kModeVals, 3, g_cfg.base[0] ? g_cfg.base : "rw");
  choice_set_values(g_ui.approver, kApproverVals, 4, g_cfg.approver[0] ? g_cfg.approver : "none");
  g_ui.approver_node->value(g_cfg.approver_node_id ? sfmt("%ld", g_cfg.approver_node_id).c_str() : "");
  g_ui.arena_bytes->value(sfmt("%d", g_cfg.arena_bytes).c_str());
  g_ui.arena_file->value(g_cfg.arena_file);
  g_ui.max_conc->value(g_cfg.max_concurrent);
  g_ui.ping->value(sfmt("%d", g_cfg.ping_interval).c_str());
  g_ui.ping_factor->value(sfmt("%d", g_cfg.max_ping_interval_factor).c_str());
  g_ui.sig_int->value(sfmt("%g", g_cfg.sigint_timeout).c_str());
  g_ui.sig_term->value(sfmt("%g", g_cfg.sigterm_timeout).c_str());

  int amode = 2; /* нет */
  bool is_builtin = strcmp(g_cfg.approval_command, "builtin") == 0;
  if (g_cfg.approval_enabled) {
    if (is_builtin) amode = 0;
    else if (g_cfg.approval_command[0]) amode = 1;
    else amode = 2;
  }
  g_ui.approval_mode->value(amode);
  g_ui.ext_cmd->value((!is_builtin && g_cfg.approval_command[0]) ? g_cfg.approval_command : "");
  if (g_ui.ext_presets) g_ui.ext_presets->value(0);
  update_approval_visibility();
  g_ui.ttl->value(sfmt("%d", g_cfg.approval_ttl_seconds).c_str());
  approvals_refresh_ui();
  update_autostart_label(true);
}

static bool save_settings() {
  string text;
  read_file(g_cfg.config_path, text);
  vector<string> lines = text.empty() ? vector<string>() : split_lines(text);
  while (!lines.empty() && lines.back().empty()) lines.pop_back();

  int amode = g_ui.approval_mode->value();
  if (amode == 1 && (!g_ui.ext_cmd->value() || !*g_ui.ext_cmd->value())) {
    gui_log("ошибка: выберите внешнюю команду для диалога подтверждения");
    return false;
  }

  string raw_srv = g_ui.server->value() ? g_ui.server->value() : "";
  string srv, embedded;
  extract_server_token(raw_srv, srv, embedded);
  string raw_tok = g_ui.token && g_ui.token->value() ? g_ui.token->value() : "";
  string tok = trim_copy(raw_tok);
  bool token_from_link = false;
  if (tok.find("://") != string::npos) {
    string srv2, tok2;
    extract_server_token(tok, srv2, tok2);
    if (!srv2.empty()) srv = srv2;
    tok = tok2;
    token_from_link = true;
  }
  if (tok.empty() && !embedded.empty()) { tok = embedded; token_from_link = true; }
  if (srv.empty()) {
    gui_log("ошибка: сервер не задан");
    return false;
  }
  bool server_changed = strcmp(srv.c_str(), g_cfg.server) != 0;

  vector<string> aliases;
  string al = g_ui.aliases && g_ui.aliases->value() ? g_ui.aliases->value() : "";
  size_t apos = 0;
  while (apos <= al.size()) {
    size_t nl = al.find('\n', apos);
    string line = al.substr(apos, nl == string::npos ? string::npos : nl - apos);
    apos = nl == string::npos ? al.size() + 1 : nl + 1;
    size_t cpos = 0;
    while (cpos <= line.size()) {
      size_t cm = line.find(',', cpos);
      string part = trim_copy(line.substr(cpos, cm == string::npos ? string::npos : cm - cpos));
      cpos = cm == string::npos ? line.size() + 1 : cm + 1;
      if (!part.empty() && aliases.size() < CDSHNC_MAX_ALIASES) aliases.push_back(part);
    }
  }

  yaml_set_scalar(lines, "server", yaml_quote(srv));
  yaml_set_scalar(lines, "name", yaml_quote(g_ui.name->value()));
  yaml_set_aliases(lines, aliases);
  yaml_set_scalar(lines, "workdir", yaml_quote(g_ui.workdir->value()));
  yaml_set_roots(lines, g_ui.roots_model);
  yaml_set_scalar(lines, "max", yaml_quote(choice_value(g_ui.maxc, kModeVals, 3)));
  yaml_set_scalar(lines, "base", yaml_quote(choice_value(g_ui.basec, kModeVals, 3)));
  yaml_set_scalar(lines, "approver", yaml_quote(choice_value(g_ui.approver, kApproverVals, 4)));
  const char *an = g_ui.approver_node->value();
  if (an && *an) yaml_set_scalar(lines, "approverNodeId", an);
  yaml_set_scalar(lines, "maxConcurrent", sfmt("%d", (int)g_ui.max_conc->value()));
  yaml_set_scalar(lines, "arenaBytes", g_ui.arena_bytes->value());
  if (g_ui.arena_file->value()[0]) yaml_set_scalar(lines, "arenaFile", yaml_quote(g_ui.arena_file->value()));
  yaml_set_scalar(lines, "pingInterval", g_ui.ping->value());
  yaml_set_scalar(lines, "maxPingIntervalFactor", g_ui.ping_factor->value());
  yaml_set_scalar(lines, "approvalTtlSeconds", g_ui.ttl->value());

  vector<string> sig;
  sig.push_back("signals"); sig.push_back("int"); sig.push_back("timeout");
  yaml_set_path(lines, sig, g_ui.sig_int->value(), 0, lines.size(), 0);
  sig.clear(); sig.push_back("signals"); sig.push_back("term"); sig.push_back("timeout");
  yaml_set_path(lines, sig, g_ui.sig_term->value(), 0, lines.size(), 0);

  vector<string> p;
  p.push_back("ask"); p.push_back("local"); p.push_back("enabled");
  yaml_set_path(lines, p, amode == 2 ? "false" : "true", 0, lines.size(), 0);
  if (amode == 0) {
    p.clear(); p.push_back("ask"); p.push_back("local"); p.push_back("tool"); p.push_back("command");
    yaml_set_path(lines, p, "builtin", 0, lines.size(), 0);
  } else if (amode == 1) {
    p.clear(); p.push_back("ask"); p.push_back("local"); p.push_back("tool"); p.push_back("command");
    yaml_set_path(lines, p, yaml_quote(g_ui.ext_cmd->value()), 0, lines.size(), 0);
  }

  string dir = g_cfg.config_path;
  size_t slash = dir.find_last_of("/\\");
  if (slash != string::npos) mkdirs(dir.substr(0, slash));
  if (!write_file_mode(g_cfg.config_path, join_lines(lines), 0600)) {
    gui_log("не удалось записать config.yaml");
    return false;
  }
  if (!tok.empty()) {
    string cerr;
    if (!write_credentials_token(srv, tok, cerr)) {
      gui_log("не удалось сохранить токен: " + cerr);
      return false;
    }
  }
  char err[512] = "";
  if (config_load(&g_cfg, g_home.empty() ? NULL : g_home.c_str(),
                  g_config_file.empty() ? NULL : g_config_file.c_str(), err, sizeof(err)) != 0) {
    gui_log(sfmt("конфиг сохранён, но не читается: %s", err));
    return false;
  }
  fill_settings();
  if (!tok.empty()) {
    gui_log(token_from_link ? "токен извлечён из ссылки и сохранён" : "токен сохранён");
  } else if (server_changed) {
    gui_log("сервер изменён, токен для него не задан — демон начнёт подключение/enrollment");
  }
  return true;
}

/* ── widgets setup ───────────────────────────────────────────────────── */

static void cb_save(Fl_Widget *, void *) {
  if (!save_settings()) return;
  gui_log("конфигурация сохранена");
}

static void cb_save_restart(Fl_Widget *, void *) {
  if (!save_settings()) return;
  long st = 0;
  string ans, err;
  string body = "{\"id\":1,\"method\":\"restart\",\"params\":{}}";
  if (ctl_request("POST", "/rpc", body, &st, ans, err) && st == 200) {
    gui_log("конфигурация сохранена, перезапуск запрошен");
  } else {
    gui_log("конфигурация сохранена, но демон не ответил на restart");
  }
}

static void cb_reload(Fl_Widget *, void *) {
  char err[512] = "";
  if (config_load(&g_cfg, g_home.empty() ? NULL : g_home.c_str(),
                  g_config_file.empty() ? NULL : g_config_file.c_str(), err, sizeof(err)) != 0) {
    set_msg(sfmt("ошибка конфига: %s", err));
    return;
  }
  fill_settings();
  gui_log("конфигурация перечитана");
}

static void cb_refresh(Fl_Widget *, void *) { refresh_status_label(); }

static void cb_add_root(Fl_Widget *, void *) {
  Fl_File_Chooser *fc = new Fl_File_Chooser(".", "*", Fl_File_Chooser::DIRECTORY, "Выберите каталог");
  fc->show();
  while (fc->shown()) Fl::wait();
  if (fc->value()) add_root_path(fc->value());
  delete fc;
}

static void cb_remove_root(Fl_Widget *, void *) {
  int v = g_ui.roots->value();
  if (v < 1 || (size_t)v > g_ui.roots_model.size()) return;
  g_ui.roots_model.erase(g_ui.roots_model.begin() + (v - 1));
  roots_sync();
}

static void cb_browse_workdir(Fl_Widget *, void *) {
  Fl_File_Chooser *fc = new Fl_File_Chooser(g_ui.workdir->value(), "*", Fl_File_Chooser::DIRECTORY, "workdir");
  fc->show();
  while (fc->shown()) Fl::wait();
  if (fc->value()) g_ui.workdir->value(fc->value());
  delete fc;
}

static void cb_browse_arena(Fl_Widget *, void *) {
  Fl_File_Chooser *fc = new Fl_File_Chooser(g_ui.arena_file->value(), "*", Fl_File_Chooser::CREATE, "arenaFile");
  fc->show();
  while (fc->shown()) Fl::wait();
  if (fc->value()) g_ui.arena_file->value(fc->value());
  delete fc;
}

static void cb_token(Fl_Widget *, void *) {
  Fl_Window w(420, 120, "Новый токен");
  Fl_Input *url = new Fl_Input(150, 14, 250, 26, "сервер");
  url->value(g_cfg.server);
  url->deactivate();
  Fl_Secret_Input *tok = new Fl_Secret_Input(150, 48, 250, 26, "токен");
  Fl_Button *ok = new Fl_Button(150, 82, 90, 26, "OK");
  Fl_Button *cancel = new Fl_Button(250, 82, 90, 26, "Отмена");
  w.end();
  w.set_modal();
  w.show();
  ok->callback([](Fl_Widget *, void *ud) {
    Fl_Window *ww = (Fl_Window *)ud;
    Fl_Secret_Input *ti = (Fl_Secret_Input *)(ww->child(1));
    const char *t = ti->value();
    if (t && *t) {
      string err;
      if (write_credentials_token(g_cfg.server, t, err)) {
        config_load(&g_cfg, g_home.empty() ? NULL : g_home.c_str(),
                    g_config_file.empty() ? NULL : g_config_file.c_str(), NULL, 0);
        set_msg("токен сохранён; перезапустите сервис");
      } else {
        set_msg("не удалось записать токен");
      }
    }
    ww->hide();
  }, &w);
  cancel->callback([](Fl_Widget *b, void *) { ((Fl_Window *)b->window())->hide(); }, NULL);
  while (w.shown()) Fl::wait();
}

static string make_uuid() {
  unsigned char b[16];
  for (int i = 0; i < 16; i++) {
#ifdef _WIN32
    b[i] = (unsigned char)(rand() & 0xff);
#else
    FILE *f = fopen("/dev/urandom", "rb");
    if (f) { if (fread(b + i, 1, 1, f) != 1) b[i] = (unsigned char)(rand() & 0xff); fclose(f); f = NULL; }
    else b[i] = (unsigned char)(rand() & 0xff);
#endif
  }
  static const char hex[] = "0123456789abcdef";
  string s;
  for (int i = 0; i < 16; i++) { s.push_back(hex[b[i] >> 4]); s.push_back(hex[b[i] & 15]); }
  return s;
}

static void cb_change_id(Fl_Widget *, void *) {
  int choice = fl_choice("Сменить ID узла?\n\nID — это идентификатор узла при первичном подключении.\n"
                         "После смены текущая привязка/токен перестанет действовать: нужно заново\n"
                         "выполнить c-dshnc connect (pair/enroll) и перезапустить сервис.\n"
                         "Старый узел на сервере останется.",
                         "Отмена", "Сменить ID", NULL);
  if (choice != 1) return;
  string uuid = make_uuid();
  string text;
  read_file(g_cfg.config_path, text);
  vector<string> lines = text.empty() ? vector<string>() : split_lines(text);
  while (!lines.empty() && lines.back().empty()) lines.pop_back();
  yaml_set_scalar(lines, "id", yaml_quote(uuid));
  if (!write_file_mode(g_cfg.config_path, join_lines(lines), 0600)) {
    set_msg("не удалось записать config.yaml");
    return;
  }
  g_cfg.id[0] = '\0';
  snprintf(g_cfg.id, sizeof(g_cfg.id), "%s", uuid.c_str());
  g_ui.id->value(g_cfg.id);
  set_msg("сгенерирован новый ID; выполните c-dshnc connect и перезапуск");
}

#ifndef _WIN32
static pid_t g_as_pid = 0;
static int g_as_fd = -1;
static bool g_as_want = false;
static int g_as_sel = 0;

static void autostart_wait(void *) {
  if (g_as_pid <= 0) return;
  int st = 0;
  pid_t r = waitpid(g_as_pid, &st, WNOHANG);
  if (r == 0) { Fl::repeat_timeout(0.15, autostart_wait, NULL); return; }
  char buf[1024];
  memset(buf, 0, sizeof(buf));
  if (g_as_fd >= 0) {
    ssize_t n = read(g_as_fd, buf, sizeof(buf) - 1);
    if (n > 0) buf[n] = '\0';
    close(g_as_fd);
    g_as_fd = -1;
  }
  g_as_pid = 0;
  stop_busy();
  if (r < 0) {
    gui_log("автозапуск: ошибка ожидания");
  } else if (WIFEXITED(st) && WEXITSTATUS(st) == 0 && buf[0] == 'O') {
    gui_log(g_as_want ? string("автозапуск включён: ") + autostart_label(g_as_sel)
                      : string("автозапуск выключен"));
  } else if (buf[0] == 'E' && buf[1] == ':') {
    gui_log(string("автозапуск: ") + (buf + 2));
  } else {
    gui_log("автозапуск: не удалось применить");
  }
  update_autostart_label(false);
}
#endif

static void cb_autostart(Fl_Widget *, void *) {
  if (g_ui.busy_on) return;
  bool want = g_ui.autostart && g_ui.autostart->value() != 0;
  int sel = g_ui.autostart_kind ? g_ui.autostart_kind->value() : 0;
#ifdef _WIN32
  start_busy("применяю автозапуск");
  string err;
  bool ok = apply_autostart_sync(want, sel, err);
  stop_busy();
  if (!ok) gui_log("автозапуск: " + err);
  else gui_log(want ? string("автозапуск включён: ") + autostart_label(sel) : "автозапуск выключен");
  update_autostart_label(false);
#else
  int fds[2];
  if (pipe(fds) != 0) { gui_log("автозапуск: не удалось создать pipe"); return; }
  pid_t pid = fork();
  if (pid == 0) {
    close(fds[0]);
    string err;
    bool ok = apply_autostart_sync(want, sel, err);
    string msg = ok ? string("O") : (string("E:") + (err.empty() ? "ошибка" : err));
    ssize_t w = write(fds[1], msg.data(), msg.size());
    (void)w;
    close(fds[1]);
    _exit(ok ? 0 : 1);
  }
  if (pid < 0) {
    close(fds[0]); close(fds[1]);
    gui_log("автозапуск: не удалось запустить операцию");
    return;
  }
  close(fds[1]);
  g_as_pid = pid;
  g_as_fd = fds[0];
  g_as_want = want;
  g_as_sel = sel;
  start_busy("применяю автозапуск");
  Fl::add_timeout(0.15, autostart_wait, NULL);
#endif
}

static void cb_autostart_kind(Fl_Widget *, void *) {
  if (g_ui.autostart && g_ui.autostart->value()) cb_autostart(NULL, NULL);
  else update_autostart_label(false);
}

/* Split like the daemon's split_args (quotes respected, no shell). */
static int split_cmd_args(const string &tmpl, vector<string> &out) {
  string cur;
  bool have = false;
  char quote = 0;
  for (char ch : tmpl) {
    if (quote) {
      if (ch == quote) quote = 0;
      else { cur.push_back(ch); have = true; }
    } else if (ch == '"' || ch == '\'') {
      quote = ch; have = true;
    } else if (ch == ' ' || ch == '\t' || ch == '\n') {
      if (have) { out.push_back(cur); cur.clear(); have = false; }
    } else { cur.push_back(ch); have = true; }
  }
  if (have) out.push_back(cur);
  return (int)out.size();
}

static const char *kSampleApprovePayload =
  "{\"text\":\"Узел просит разрешить команду:\\n  rm -rf /tmp/x\\n\\nМодель хочет изменить файлы вне разрешённых каталогов.\","
  "\"mode\":\"full\",\"id\":\"42\",\"session\":\"session-123\","
  "\"question\":{\"rootCallId\":\"r1\",\"callId\":\"c1\"},"
  "\"hidden\":{\"session\":\"session-123\",\"sessionTitle\":\"Демо\",\"turn\":\"1\","
  "\"callId\":\"c1\",\"node\":{\"id\":5,\"name\":\"nbw\"},\"mode\":\"full\"},"
  "\"for\":{\"node\":5,\"name\":\"nbw\"},\"about\":\"other\"}";

#ifndef _WIN32
static pid_t g_ext_pid = 0;

static void ext_timer(void *) {
  if (g_ext_pid <= 0) return;
  int st = 0;
  pid_t r = waitpid(g_ext_pid, &st, WNOHANG);
  if (r == 0) { Fl::repeat_timeout(0.2, ext_timer, NULL); return; }
  g_ext_pid = 0;
  if (r < 0) set_msg("внешняя команда: ошибка ожидания");
  else if (WIFEXITED(st)) set_msg(sfmt("внешняя команда: код выхода %d", WEXITSTATUS(st)));
  else if (WIFSIGNALED(st)) set_msg(sfmt("внешняя команда: сигнал %d", WTERMSIG(st)));
}
#endif

static void cb_test_external(Fl_Widget *, void *) {
  string tmpl = g_ui.ext_cmd->value() ? g_ui.ext_cmd->value() : "";
  if (tmpl.empty()) { set_msg("внешняя команда не задана"); return; }
  vector<string> args;
  if (split_cmd_args(tmpl, args) == 0) { set_msg("внешняя команда пустая"); return; }
  bool has_ph = tmpl.find("%s") != string::npos;
  string prompt = "Узел просит разрешить команду:\n  rm -rf /tmp/x\n\nМодель хочет изменить файлы вне разрешённых каталогов.\n";
  if (has_ph) {
    for (string &a : args) {
      size_t pos;
      while ((pos = a.find("%s")) != string::npos) a.replace(pos, 2, prompt);
    }
  }
  string input = has_ph ? string(kSampleApprovePayload) : prompt;
#ifdef _WIN32
  set_msg("проверка внешней команды пока не поддержана на Windows");
#else
  int fds[2];
  if (pipe(fds) != 0) { set_msg("не удалось создать pipe"); return; }
  vector<char *> cargv;
  cargv.reserve(args.size() + 1);
  for (string &a : args) cargv.push_back(const_cast<char *>(a.c_str()));
  cargv.push_back(NULL);
  pid_t pid = fork();
  if (pid < 0) {
    close(fds[0]); close(fds[1]);
    set_msg("не удалось запустить внешнюю команду");
    return;
  }
  if (pid == 0) {
    dup2(fds[0], 0);
    close(fds[0]); close(fds[1]);
    execvp(cargv[0], cargv.data());
    _exit(127);
  }
  close(fds[0]);
  signal(SIGPIPE, SIG_IGN);
  ssize_t wr = write(fds[1], input.data(), input.size());
  (void)wr;
  close(fds[1]);
  g_ext_pid = pid;
  set_msg("внешняя команда запущена…");
  Fl::add_timeout(0.2, ext_timer, NULL);
#endif
}

static void cb_demo_approve(Fl_Widget *, void *) {
  int ttl = atoi(g_ui.ttl->value());
  if (ttl <= 0) ttl = 30;
  gui_log("открываю встроенный диалог (проверка)");
  int d = run_approve_dialog(kSampleApprovePayload, ttl);
  approvals_refresh_ui();
  gui_log(d == 0 ? "проверка: разрешено" : "проверка: отклонено/таймаут");
}

static void cb_test_dialog(Fl_Widget *, void *) {
  int mode = g_ui.approval_mode ? g_ui.approval_mode->value() : 0;
  if (mode == 0) cb_demo_approve(NULL, NULL);
  else if (mode == 1) cb_test_external(NULL, NULL);
  else gui_log("диалог подтверждения отключён — проверять нечего");
}

static void cb_approval_mode(Fl_Widget *, void *) {
  update_approval_visibility();
}

static void cb_exit(Fl_Widget *, void *) {
  if (g_ui.win) g_ui.win->hide();
}

static void status_timer(void *) {
  refresh_status_label();
  if (g_ui.win && g_ui.win->shown()) Fl::repeat_timeout(2.0, status_timer, NULL);
}

static void cb_new_token_dummy(Fl_Widget *, void *) {}

static Fl_Button *g_token_btn = NULL;

static void build_ui() {
  int W = 900, H = 630;
  Fl_Window *win = new Fl_Window(W, H, "c-dshnc — настройки");
  g_ui.win = win;
  g_status = NULL;

  Fl_Tabs *tabs = new Fl_Tabs(10, 10, W - 20, 474);
  g_ui.tabs = tabs;

  auto label = [](int x, int y, int w, const char *t) {
    Fl_Box *b = new Fl_Box(x, y, w, 26, t);
    b->align(FL_ALIGN_RIGHT | FL_ALIGN_INSIDE);
    return b;
  };
  auto hint = [](int x, int y, int w, int h, const char *t) {
    Fl_Box *b = new Fl_Box(x, y, w, h, t);
    b->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
    return b;
  };
  const int LX = 10, LW = 270, FX = 285;
  int y;

  /* ── Идентификация ── */
  Fl_Group *t_id = new Fl_Group(10, 34, W - 20, 450, "Идентификация");
  y = 44;
  label(LX, y, LW, "Имя");
  g_ui.name = new Fl_Input(FX, y, 330, 26);
  y += 32;
  label(LX, y, LW, "Алиасы");
  g_ui.aliases = new Fl_Multiline_Input(FX, y, 330, 62);
  hint(FX, y + 64, 330, 18, "по одному в строке или через запятую");
  y += 84;
  label(LX, y, LW, "Сервер");
  g_ui.server = new Fl_Input(FX, y, 440, 26);
  y += 32;
  label(LX, y, LW, "Токен (пусто = не менять)");
  g_ui.token = new Fl_Secret_Input(FX, y, 330, 26);
  g_ui.token_state = new Fl_Output(FX + 340, y, 100, 26);
  g_ui.token_state->deactivate();
  y += 32;
  label(LX, y, LW, "Id");
  g_ui.id = new Fl_Output(FX, y, 330, 26);
  Fl_Button *ib = new Fl_Button(FX + 340, y, 150, 26, "Сменить ID…");
  ib->callback(cb_change_id);
  hint(FX, y + 36, 590, 98,
       "Сервер принимает ссылку с токеном:\n"
       "  ?token=…, #token=… или https://ТОКЕН@@host\n"
       "Токен переедет в поле «Токен», адрес очистится.\n"
       "Токен: пусто = не менять; справа его статус.\n"
       "Алиасы: по одному в строке или через запятую.");
  t_id->end();

  /* ── Доступы ── */
  Fl_Group *t_acc = new Fl_Group(10, 34, W - 20, 450, "Доступы");
  y = 48;
  label(LX, y, LW, "Обычный режим работы");
  g_ui.basec = new Fl_Choice(FX, y, 200, 26);
  for (const char *m : kModeLabels) g_ui.basec->add(m);
  y += 34;
  label(LX, y, LW, "Возможно повышать до");
  g_ui.maxc = new Fl_Choice(FX, y, 200, 26);
  for (const char *m : kModeLabels) g_ui.maxc->add(m);
  y += 34;
  label(LX, y, LW, "Диалог повышения уровня доступа");
  g_ui.approver = new Fl_Choice(FX, y, 220, 26);
  for (const char *m : kApproverLabels) g_ui.approver->add(m);
  y += 34;
  label(LX, y, LW, "Узел для диалога (id)");
  g_ui.approver_node = new Fl_Input(FX, y, 100, 26);
  hint(FX, y + 40, 590, 70,
       "«Обычный режим работы» — в каком режиме команды запускаются по умолчанию.\n"
       "«Возможно повышать до» — потолок, выше которого разрешения не выдаются.\n"
       "«Диалог повышения» — где спрашивать человека: локально, через DSH или на другом узле.");
  t_acc->end();

  /* ── Рабочие каталоги ── */
  Fl_Group *t_dirs = new Fl_Group(10, 34, W - 20, 450, "Рабочие каталоги");
  y = 48;
  label(LX, y, LW, "Рабочий каталог");
  g_ui.workdir = new Fl_Input(FX, y, 440, 26);
  Fl_Button *bw = new Fl_Button(FX + 450, y, 30, 26, "…");
  bw->callback(cb_browse_workdir);
  y += 38;
  label(LX, y, LW, "Доступные каталоги");
  g_ui.roots = new RootsBrowser(FX, y, 440, 180);
  Fl_Button *ra = new Fl_Button(FX + 450, y, 115, 28, "Добавить…");
  ra->callback(cb_add_root);
  Fl_Button *rr = new Fl_Button(FX + 450, y + 34, 115, 28, "Удалить");
  rr->callback(cb_remove_root);
  hint(FX, y + 192, 590, 44,
       "Каталоги можно перетаскивать мышью в список; в rw-режиме запись разрешена\n"
       "в эти каталоги и в рабочий каталог.");
  t_dirs->end();

  /* ── Автозапуск ── */
  Fl_Group *t_auto = new Fl_Group(10, 34, W - 20, 450, "Автозапуск");
  y = 48;
  g_ui.autostart = new Fl_Check_Button(FX, y, 380, 28, "Запускать c-dshnc при входе в систему");
  g_ui.autostart->callback(cb_autostart);
  y += 34;
  label(LX, y, LW, "Способ");
  g_ui.autostart_kind = new Fl_Choice(FX, y, 300, 26);
  for (int i = 0; i < autostart_count(); i++) g_ui.autostart_kind->add(autostart_label(i));
  g_ui.autostart_kind->callback(cb_autostart_kind);
  y += 34;
  label(LX, y, LW, "Сейчас");
  g_ui.autostart_info = new Fl_Output(FX, y, 560, 26);
  y += 34;
  hint(FX, y, 590, 56,
       "Linux: systemd --user, systemd (system) или XDG autostart для KDE/GNOME\n"
       "(один файл ~/.config/autostart/c-dshnc.desktop, отличие в OnlyShowIn).\n"
       "macOS: LaunchAgent. Windows: HKCU Run. Переключатель применяется сразу.");
  t_auto->end();

  /* ── Диалог подтверждения ── */
  Fl_Group *t_appr = new Fl_Group(10, 34, W - 20, 450, "Диалог подтверждения");
  y = 48;
  label(LX, y, LW, "Режим");
  g_ui.approval_mode = new Fl_Choice(FX, y, 330, 26);
  g_ui.approval_mode->add("встроенный (по умолчанию)");
  g_ui.approval_mode->add("внешняя команда");
  g_ui.approval_mode->add("нет (не спрашивать)");
  g_ui.approval_mode->callback(cb_approval_mode);
  y += 36;
  g_ui.ext_lbl = label(LX, y, LW, "Внешняя команда");
  g_ui.ext_cmd = new Fl_Input(FX, y, 400, 26);
  g_ui.ext_presets = new Fl_Choice(FX + 405, y, 175, 26);
  g_ui.ext_presets->add("примеры команд…");
  g_ui.ext_presets->add("zenity — вопрос (%s)");
  g_ui.ext_presets->add("zenity — текст (stdin)");
  g_ui.ext_presets->add("kdialog — вопрос (%s)");
  g_ui.ext_presets->add("kdialog — текст (stdin)");
  g_ui.ext_presets->callback(cb_ext_preset);
  y += 34;
  label(LX, y, LW, "TTL вопроса, сек");
  g_ui.ttl = new Fl_Input(FX, y, 100, 26);
  y += 40;
  Fl_Button *demo = new Fl_Button(FX, y, 180, 30, "Проверить диалог");
  demo->callback(cb_test_dialog);
  hint(FX, y + 40, 590, 80,
       "Встроенный: демон запускает c-dshnc gui --approve (ask.local.tool.command: builtin).\n"
       "Внешняя: команда запускается с примером запроса (справа — примеры для zenity/kdialog).\n"
       "Возврат: 0 — разрешено, 1 — отказ/таймаут. Кнопка проверяет выбранный режим.");
  t_appr->end();

  /* ── Сохранённые подтверждения ── */
  Fl_Group *t_saved = new Fl_Group(10, 34, W - 20, 450, "Подтверждения");
  y = 48;
  hint(FX, y, 590, 64,
       "Автоподтверждение без диалога — только для встроенного диалога.\n"
       "Строка «session» разрешает всю сессию; «session#turn» — только этот ход.\n"
       "При «Отклонить» галочки не сохраняются.");
  y += 70;
  label(LX, y, LW, "Файл");
  g_ui.approvals_path_out = new Fl_Output(FX, y, 560, 26);
  g_ui.approvals_path_out->deactivate();
  y += 34;
  label(LX, y, LW, "Записи");
  g_ui.approvals = new Fl_Hold_Browser(FX, y, 430, 200);
  Fl_Button *ap_rm = new Fl_Button(FX + 440, y, 130, 28, "Удалить");
  ap_rm->callback(cb_approvals_remove);
  Fl_Button *ap_ref = new Fl_Button(FX + 440, y + 34, 130, 28, "Обновить");
  ap_ref->callback(cb_approvals_refresh);
  Fl_Button *ap_clr = new Fl_Button(FX + 440, y + 68, 130, 28, "Очистить всё");
  ap_clr->callback(cb_approvals_clear);
  t_saved->end();

  /* ── Прочее ── */
  Fl_Group *t_misc = new Fl_Group(10, 34, W - 20, 450, "Прочее");
  y = 48;
  label(LX, y, LW, "Размер арены, байт");
  g_ui.arena_bytes = new Fl_Input(FX, y, 120, 26);
  y += 34;
  label(LX, y, LW, "Файл арены (arenaFile)");
  g_ui.arena_file = new Fl_Input(FX, y, 440, 26);
  Fl_Button *af = new Fl_Button(FX + 450, y, 30, 26, "…");
  af->callback(cb_browse_arena);
  y += 34;
  label(LX, y, LW, "Команд одновременно");
  g_ui.max_conc = new Fl_Spinner(FX, y, 100, 26);
  g_ui.max_conc->minimum(3);
  g_ui.max_conc->maximum(50);
  g_ui.max_conc->step(1);
  g_ui.max_conc->value(5);
  y += 34;
  label(LX, y, LW, "Интервал ping, сек");
  g_ui.ping = new Fl_Input(FX, y, 80, 26);
  y += 34;
  label(LX, y, LW, "Растяжение ping, раз");
  g_ui.ping_factor = new Fl_Input(FX, y, 80, 26);
  y += 34;
  label(LX, y, LW, "SIGINT / SIGTERM, сек");
  g_ui.sig_int = new Fl_Input(FX, y, 70, 26);
  g_ui.sig_term = new Fl_Input(FX + 78, y, 70, 26);
  t_misc->end();

  tabs->end();

  /* ── the GUI log: four lines, outside all tabs ── */
  g_ui.log_buf = new Fl_Text_Buffer();
  g_ui.log_view = new Fl_Text_Display(10, 492, W - 20, 84);
  g_ui.log_view->box(FL_DOWN_BOX);
  g_ui.log_view->buffer(g_ui.log_buf);
  g_ui.log_view->wrap_mode(Fl_Text_Display::WRAP_AT_BOUNDS, 0);

  g_ui.save = new Fl_Button(10, 588, 110, 30, "Сохранить");
  g_ui.save->callback(cb_save);
  g_ui.save_restart = new Fl_Button(125, 588, 220, 30, "Сохранить и перезапустить");
  g_ui.save_restart->callback(cb_save_restart);
  g_ui.reload_btn = new Fl_Button(350, 588, 110, 30, "Перечитать");
  g_ui.reload_btn->callback(cb_reload);
  g_ui.busy = new Fl_Box(470, 588, 290, 30, "");
  g_ui.busy->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
  g_ui.busy->hide();
  g_ui.exit_btn = new Fl_Button(W - 120, 588, 110, 30, "Выход");
  g_ui.exit_btn->callback(cb_exit);

  win->end();
  win->show();
}

/* ── main ────────────────────────────────────────────────────────────── */

static int approve_mode() {
  string payload;
  char buf[4096];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), stdin)) > 0) payload.append(buf, n);
  int ttl = 0;
  return run_approve_dialog(payload, ttl);
}

int main(int argc, char **argv) {
  curl_global_init(CURL_GLOBAL_DEFAULT);
  bool approve = false;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--approve") == 0) approve = true;
    else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) g_config_file = argv[++i];
    else if (strcmp(argv[i], "--home") == 0 && i + 1 < argc) g_home = argv[++i];
    else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
      printf("c-dshnc-gui — FLTK settings and approve dialog for c-dshnc\n"
             "usage: c-dshnc-gui [--config FILE] [--home DIR] [--approve]\n");
      return 0;
    }
  }
  char err[512] = "";
  if (config_load(&g_cfg, g_home.empty() ? NULL : g_home.c_str(),
                  g_config_file.empty() ? NULL : g_config_file.c_str(), err, sizeof(err)) != 0) {
    fprintf(stderr, "c-dshnc-gui: %s\n", err);
    return 2;
  }
  if (approve) {
    int rc = approve_mode();
    curl_global_cleanup();
    return rc;
  }
#ifndef _WIN32
  signal(SIGPIPE, SIG_IGN);
#endif
  build_ui();
  fill_settings();
  gui_log("c-dshnc-gui " CDSHNC_VERSION " запущен");
  refresh_status_label();
  Fl::add_timeout(2.0, status_timer, NULL);
  int rc = Fl::run();
  curl_global_cleanup();
  return rc;
}
